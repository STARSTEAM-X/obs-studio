#include "CloudSyncClient.hpp"

#include <OBSApp.hpp>
#include <oauth/AuthListener.hpp>

#include <QDesktopServices>
#include <QFile>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>

#include <ctime>
#include <memory>

#include "moc_CloudSyncClient.cpp"

namespace SsxCloud {

namespace {

constexpr const char *kSection = "SSXCloud";
constexpr int kApiTimeoutMs = 30 * 1000;
constexpr int kTransferTimeoutMs = 5 * 60 * 1000; // idle time, not total
constexpr int kSignInTimeoutMs = 5 * 60 * 1000;
constexpr int kRefreshMarginSec = 60;

std::string GetStr(const char *key)
{
	const char *v = config_get_string(App()->GetUserConfig(), kSection, key);
	return v ? v : "";
}

void ClearTokens()
{
	config_t *cfg = App()->GetUserConfig();
	config_remove_value(cfg, kSection, "Access");
	config_remove_value(cfg, kSection, "Refresh");
	config_remove_value(cfg, kSection, "AccessExpires");
	config_save_safe(cfg, "tmp", nullptr);
}

// {"access","refresh","expiresIn"}; the refresh token rotates, so always store the new one.
bool StoreTokens(const nlohmann::json &j)
{
	if (!j.is_object() || !j.contains("access") || !j["access"].is_string() || !j.contains("refresh") ||
	    !j["refresh"].is_string() || !j.contains("expiresIn") || !j["expiresIn"].is_number())
		return false;

	config_t *cfg = App()->GetUserConfig();
	config_set_string(cfg, kSection, "Access", j["access"].get<std::string>().c_str());
	config_set_string(cfg, kSection, "Refresh", j["refresh"].get<std::string>().c_str());
	config_set_int(cfg, kSection, "AccessExpires", (int64_t)time(nullptr) + j["expiresIn"].get<int64_t>());
	config_save_safe(cfg, "tmp", nullptr);
	return true;
}

QString Base()
{
	QString base = QStringLiteral(SSX_CLOUD_URL);
	while (base.endsWith('/'))
		base.chop(1);
	return base;
}

int StatusOf(QNetworkReply *reply)
{
	return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(); // 0 if no HTTP response
}

nlohmann::json BodyOf(QNetworkReply *reply)
{
	const QByteArray data = reply->readAll();
	auto j = nlohmann::json::parse(data.begin(), data.end(), nullptr, false);
	return j.is_discarded() ? nlohmann::json() : j;
}

QString Describe(QNetworkReply *reply)
{
	int status = StatusOf(reply);
	return status ? QString("HTTP %1: %2").arg(status).arg(reply->errorString()) : reply->errorString();
}

QString PathToQt(const std::filesystem::path &p)
{
	return QString::fromStdWString(p.wstring());
}

} // namespace

Client::Client(QObject *parent) : QObject(parent), nam(this)
{
	signInTimer.setSingleShot(true);
	connect(&signInTimer, &QTimer::timeout, this, [this]() {
		StopSignIn();
		emit error(QStringLiteral("Sign-in timed out"));
	});
}

bool Client::IsSignedIn() const
{
	return !GetStr("Refresh").empty();
}

void Client::SignOut()
{
	Cancel(); // aborted refresh/exchange replies must not write tokens back
	ClearTokens();
}

void Client::StopSignIn()
{
	signInTimer.stop();
	if (listener) {
		listener->deleteLater();
		listener = nullptr;
	}
}

void Client::Watch(QNetworkReply *reply, std::function<void()> onFinished)
{
	inflight.insert(reply);
	connect(reply, &QNetworkReply::finished, this, [this, reply, onFinished = std::move(onFinished)]() {
		inflight.remove(reply);
		onFinished();
		reply->deleteLater();
	});
}

QNetworkReply *Client::Send(const QByteArray &verb, const QString &path, const nlohmann::json &body, bool bearer)
{
	QNetworkRequest req(QUrl(Base() + path));
	req.setTransferTimeout(kApiTimeoutMs);
	if (bearer)
		req.setRawHeader("Authorization", QByteArray("Bearer ") + GetStr("Access").c_str());

	QByteArray data;
	if (!body.is_null()) {
		req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
		data = QByteArray::fromStdString(body.dump());
	}
	return nam.sendCustomRequest(req, verb, data);
}

void Client::Refresh(std::function<void(int)> cb)
{
	refreshWaiters.push_back(std::move(cb));
	if (refreshing) // refresh tokens rotate: never run two at once
		return;
	refreshing = true;

	// 200 = refreshed, 401 = session rejected (tokens cleared), 0 = network failure/cancelled (tokens kept)
	auto finish = [this](int result) {
		refreshing = false;
		auto waiters = std::move(refreshWaiters);
		refreshWaiters.clear();
		for (auto &w : waiters)
			w(result);
	};

	std::string refresh = GetStr("Refresh");
	if (refresh.empty()) {
		// Defer so callers never see a synchronous callback.
		QTimer::singleShot(0, this, [finish]() { finish(401); });
		return;
	}

	QNetworkReply *reply = Send("POST", "/auth/refresh", {{"refresh", refresh}}, false);
	Watch(reply, [this, reply, finish]() {
		int status = StatusOf(reply);
		if (status == 200 && StoreTokens(BodyOf(reply))) {
			finish(200);
			return;
		}
		// Only a server rejection ends the session; a network blip keeps the tokens.
		if (status == 400 || status == 401 || status == 403) {
			ClearTokens();
			emit signedOut();
			finish(401);
			return;
		}
		finish(0);
	});
}

void Client::Api(const QByteArray &verb, const QString &path, const nlohmann::json &body, JsonCb cb)
{
	if (GetStr("Access").empty()) {
		QTimer::singleShot(0, this, [cb]() { cb(401, nlohmann::json()); });
		return;
	}

	if ((int64_t)config_get_int(App()->GetUserConfig(), kSection, "AccessExpires") - (int64_t)time(nullptr) <
	    kRefreshMarginSec) {
		Refresh([this, verb, path, body, cb](int result) {
			if (result == 200)
				ApiSend(verb, path, body, cb, false);
			else
				cb(result, nlohmann::json());
		});
		return;
	}
	ApiSend(verb, path, body, cb, false);
}

void Client::ApiSend(const QByteArray &verb, const QString &path, const nlohmann::json &body, JsonCb cb, bool retried)
{
	QNetworkReply *reply = Send(verb, path, body, true);
	Watch(reply, [this, reply, verb, path, body, cb, retried]() {
		int status = StatusOf(reply);
		if (status == 401 && !retried) {
			Refresh([this, verb, path, body, cb](int result) {
				if (result == 200)
					ApiSend(verb, path, body, cb, true);
				else
					cb(result, nlohmann::json());
			});
			return;
		}
		cb(status, BodyOf(reply));
	});
}

void Client::Get(const QString &path, JsonCb cb)
{
	Api("GET", path, nlohmann::json(), std::move(cb));
}

void Client::Post(const QString &path, const nlohmann::json &body, JsonCb cb)
{
	Api("POST", path, body.is_null() ? nlohmann::json::object() : body, std::move(cb));
}

void Client::Put(const QString &path, const nlohmann::json &body, JsonCb cb)
{
	Api("PUT", path, body.is_null() ? nlohmann::json::object() : body, std::move(cb));
}

void Client::SignIn(QWidget *)
{
	StopSignIn();

	// 32 random bytes -> 43 chars of [A-Za-z0-9_-], within the server's 1..128 limit.
	QByteArray raw(32, 0);
	QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(raw.data()), raw.size() / 4);
	const QString state = QString::fromLatin1(raw.toBase64(QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals));

	listener = new AuthListener(this);
	if (listener->GetPort() == 0) {
		StopSignIn();
		emit error(QStringLiteral("Could not start the local sign-in listener"));
		return;
	}
	listener->SetState(state);
	connect(listener, &AuthListener::ok, this, [this](const QString &code) {
		StopSignIn();
		Exchange(code);
	});
	connect(listener, &AuthListener::fail, this, [this]() {
		StopSignIn();
		emit error(QStringLiteral("Sign-in failed"));
	});

	const QUrl url(QString("%1/login?port=%2&state=%3").arg(Base()).arg(listener->GetPort()).arg(state));
	if (!QDesktopServices::openUrl(url)) {
		StopSignIn();
		emit error(QStringLiteral("Could not open the browser"));
		return;
	}
	signInTimer.start(kSignInTimeoutMs);
}

void Client::Exchange(const QString &code)
{
	QNetworkReply *reply = Send("POST", "/auth/exchange", {{"code", code.toStdString()}}, false);
	Watch(reply, [this, reply]() {
		if (reply->error() == QNetworkReply::OperationCanceledError)
			return;
		int status = StatusOf(reply);
		if (status == 403) {
			emit error(QStringLiteral("This account is not allowed to use SSX Cloud"));
			return;
		}
		if (status != 200 || !StoreTokens(BodyOf(reply))) {
			emit error(QStringLiteral("Sign-in failed: %1").arg(Describe(reply)));
			return;
		}
		Get("/me", [this](int st, nlohmann::json j) {
			if (st != 200) {
				emit error(QStringLiteral("Could not load account (HTTP %1)").arg(st));
				return;
			}
			QString name;
			if (j.is_object() && j.contains("discordName") && j["discordName"].is_string())
				name = QString::fromStdString(j["discordName"].get<std::string>());
			emit signedIn(name);
		});
	});
}

void Client::UploadFile(const QUrl &presigned, const std::filesystem::path &file, ProgressCb progress, DoneCb done)
{
	auto *f = new QFile(PathToQt(file));
	if (!f->open(QIODevice::ReadOnly)) {
		QString err = f->errorString();
		delete f;
		QTimer::singleShot(0, this, [done, err]() { done(false, err); });
		return;
	}

	QNetworkRequest req(presigned); // presigned: no bearer
	req.setTransferTimeout(kTransferTimeoutMs);
	req.setHeader(QNetworkRequest::ContentLengthHeader, f->size()); // the URL signs content-length

	QNetworkReply *reply = nam.put(req, f);
	f->setParent(reply);
	if (progress)
		connect(reply, &QNetworkReply::uploadProgress, this, [progress](qint64 s, qint64 t) { progress(s, t); });
	Watch(reply, [reply, done]() {
		bool ok = reply->error() == QNetworkReply::NoError;
		done(ok, ok ? QString() : Describe(reply));
	});
}

void Client::DownloadFile(const QUrl &presigned, const std::filesystem::path &dest, ProgressCb progress, DoneCb done)
{
	std::filesystem::path part = dest;
	part += ".part";

	auto *f = new QFile(PathToQt(part));
	if (!f->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		QString err = f->errorString();
		delete f;
		QTimer::singleShot(0, this, [done, err]() { done(false, err); });
		return;
	}

	QNetworkRequest req(presigned);
	req.setTransferTimeout(kTransferTimeoutMs);

	QNetworkReply *reply = nam.get(req);
	f->setParent(reply);
	auto writeError = std::make_shared<QString>();
	connect(reply, &QNetworkReply::readyRead, this, [reply, f, writeError]() {
		if (!writeError->isEmpty())
			return;
		const QByteArray data = reply->readAll();
		if (f->write(data) != data.size()) {
			*writeError = f->errorString();
			reply->abort();
		}
	});
	if (progress)
		connect(reply, &QNetworkReply::downloadProgress, this, [progress](qint64 r, qint64 t) { progress(r, t); });

	Watch(reply, [reply, f, part, dest, writeError, done]() {
		QString err;
		if (!writeError->isEmpty())
			err = *writeError;
		else if (reply->error() != QNetworkReply::NoError)
			err = Describe(reply);
		else {
			const QByteArray rest = reply->readAll(); // anything left after the last readyRead
			if (f->write(rest) != rest.size() || !f->flush())
				err = f->errorString();
		}

		f->close();
		if (err.isEmpty()) {
			std::error_code ec;
			std::filesystem::rename(part, dest, ec); // replaces an existing dest
			if (ec)
				err = QString::fromStdString(ec.message());
		}
		if (!err.isEmpty()) {
			std::error_code ec;
			std::filesystem::remove(part, ec);
		}
		done(err.isEmpty(), err);
	});
}

void Client::Cancel()
{
	StopSignIn();
	const auto replies = inflight.values();
	for (QNetworkReply *r : replies)
		r->abort();
}

} // namespace SsxCloud
