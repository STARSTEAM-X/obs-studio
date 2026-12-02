#pragma once

#include <nlohmann/json.hpp>

#include <QNetworkAccessManager>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QUrl>

#include <filesystem>
#include <functional>
#include <vector>

class AuthListener;
class QNetworkReply;
class QWidget;

namespace SsxCloud {

// Qt networking for SSX Cloud. Everything is async and must be used from the main thread;
// callbacks are never invoked after the Client is destroyed.
class Client : public QObject {
	Q_OBJECT

public:
	using JsonCb = std::function<void(int status, nlohmann::json)>;
	using ProgressCb = std::function<void(qint64 done, qint64 total)>;
	using DoneCb = std::function<void(bool ok, QString err)>;

	explicit Client(QObject *parent = nullptr);

	void SignIn(QWidget *parent);
	bool IsSignedIn() const;
	void SignOut();

	// status 0 = network error/cancelled (tokens kept); 401 = not signed in, or the server rejected the session
	// (tokens cleared, signedOut() emitted).
	void Get(const QString &path, JsonCb cb);
	void Post(const QString &path, const nlohmann::json &body, JsonCb cb);
	void Put(const QString &path, const nlohmann::json &body, JsonCb cb);

	void UploadFile(const QUrl &presigned, const std::filesystem::path &file, ProgressCb progress, DoneCb done);
	void DownloadFile(const QUrl &presigned, const std::filesystem::path &dest, ProgressCb progress, DoneCb done);

	void Cancel();

signals:
	void signedIn(QString discordName);
	void signedOut();
	void error(QString message);

private:
	QNetworkAccessManager nam;
	QSet<QNetworkReply *> inflight;
	QPointer<AuthListener> listener;
	QTimer signInTimer;
	bool refreshing = false;
	std::vector<std::function<void(int)>> refreshWaiters;

	QNetworkReply *Send(const QByteArray &verb, const QString &path, const nlohmann::json &body, bool bearer);
	void Watch(QNetworkReply *reply, std::function<void()> onFinished);
	void Api(const QByteArray &verb, const QString &path, const nlohmann::json &body, JsonCb cb);
	void ApiSend(const QByteArray &verb, const QString &path, const nlohmann::json &body, JsonCb cb, bool retried);
	void Refresh(std::function<void(int)> cb);
	void StopSignIn();
	void Exchange(const QString &code);
};

} // namespace SsxCloud
