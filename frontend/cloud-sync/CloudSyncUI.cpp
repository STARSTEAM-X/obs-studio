#include "CloudSyncUI.hpp"

#include <OBSApp.hpp>
#include <widgets/OBSBasic.hpp>

#include <obs.hpp>
#include <qt-wrappers.hpp>

#include <QDateTime>
#include <QFontDatabase>
#include <QLocale>
#include <QMenu>
#include <QProgressDialog>
#include <QTimer>

#include <algorithm>
#include <cstring>

#include "moc_CloudSyncUI.cpp"

using nlohmann::json;

namespace SsxCloud {

constexpr size_t kMaxBatch = 500; // server limit per request array

namespace {

struct ReportCtx {
	QStringList lines;
	QStringList families = QFontDatabase::families();
	QString parent;
};

void ReportFilter(obs_source_t *, obs_source_t *filter, void *p)
{
	auto *c = static_cast<ReportCtx *>(p);
	const char *id = obs_source_get_id(filter);
	if (id && !obs_source_get_display_name(id)) {
		c->lines << QTStr("SSXCloud.MissingPlugin")
				    .arg(c->parent + " / " + QString::fromUtf8(obs_source_get_name(filter)),
					 QString::fromUtf8(id));
	}
}

bool ReportSource(void *p, obs_source_t *src)
{
	auto *c = static_cast<ReportCtx *>(p);
	const char *id = obs_source_get_id(src);
	const QString name = QString::fromUtf8(obs_source_get_name(src));
	if (!id) {
		return true;
	}

	if (!obs_source_get_display_name(id)) {
		c->lines << QTStr("SSXCloud.MissingPlugin").arg(name, QString::fromUtf8(id));
	} else if (strncmp(id, "text_gdiplus", 12) == 0 || strncmp(id, "text_ft2_source", 15) == 0) {
		OBSDataAutoRelease settings = obs_source_get_settings(src);
		OBSDataAutoRelease font = obs_data_get_obj(settings, "font");
		const QString face = font ? QString::fromUtf8(obs_data_get_string(font, "face")) : QString();
		if (!face.isEmpty() && !c->families.contains(face)) {
			c->lines << QTStr("SSXCloud.MissingFont").arg(name, face);
		}
	}

	c->parent = name;
	obs_source_enum_filters(src, ReportFilter, c);
	return true;
}

} // namespace

std::filesystem::path AppConfigDir()
{
	char path[512];
	if (GetAppConfigPath(path, sizeof(path), "obs-studio") <= 0) {
		return {};
	}
	return std::filesystem::u8path(path);
}

QString StatusError(int status)
{
	switch (status) {
	case 0:
		return QTStr("SSXCloud.Error.Network");
	case 401:
		return QTStr("SSXCloud.Error.SignedOut");
	case 413:
		return QTStr("SSXCloud.Error.TooLarge");
	default:
		return QTStr("SSXCloud.Error.Server").arg(status);
	}
}

QString FormatDate(const json &isoString)
{
	if (!isoString.is_string()) {
		return QString();
	}
	const QString s = QString::fromStdString(isoString.get<std::string>());
	const QDateTime dt = QDateTime::fromString(s, Qt::ISODateWithMs);
	return dt.isValid() ? QLocale().toString(dt.toLocalTime(), QLocale::ShortFormat) : s;
}

QString FormatMachine(const json &machineName)
{
	return machineName.is_string() ? QString::fromStdString(machineName.get<std::string>())
				       : QTStr("SSXCloud.UnknownMachine");
}

bool IsFreshInstall(const json &me)
{
	config_t *cfg = App()->GetUserConfig();
	const char *last = config_get_string(cfg, "SSXCloud", "LastBundleSha");
	const json &backups = Field(me, "backups");
	return !config_get_bool(cfg, "SSXCloud", "HasRestored") && !(last && *last) && backups.is_array() &&
	       !backups.empty();
}

UI::UI(OBSBasic *main_, QMenu *toolsMenu) : QObject(main_), main(main_)
{
	menu = new QMenu(QTStr("SSXCloud.Menu"), toolsMenu);
	signInAction = menu->addAction(QString(), this, [this]() {
		if (client.IsSignedIn()) {
			client.SignOut();
			discordName.clear();
			infoAction->setText(QString());
			UpdateMenu();
		} else {
			client.SignIn(main);
		}
	});
	menu->addSeparator();
	backupAction = menu->addAction(QTStr("SSXCloud.Backup"), this, &UI::StartBackup);
	restoreAction = menu->addAction(QTStr("SSXCloud.Restore"), this, &UI::StartRestore);
	config_set_default_bool(App()->GetUserConfig(), "SSXCloud", "AutoBackup", true);
	autoBackupAction = menu->addAction(QTStr("SSXCloud.AutoBackup"));
	autoBackupAction->setCheckable(true);
	autoBackupAction->setChecked(config_get_bool(App()->GetUserConfig(), "SSXCloud", "AutoBackup"));
	connect(autoBackupAction, &QAction::toggled, this, [](bool on) {
		config_set_bool(App()->GetUserConfig(), "SSXCloud", "AutoBackup", on);
		config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
	});
	menu->addSeparator();
	infoAction = menu->addAction(QString());
	infoAction->setEnabled(false);

	QAction *firstSeparator = nullptr;
	for (QAction *a : toolsMenu->actions()) {
		if (a->isSeparator()) {
			firstSeparator = a;
			break;
		}
	}
	toolsMenu->insertMenu(firstSeparator, menu); // appends if there is no separator

	connect(menu, &QMenu::aboutToShow, this, &UI::RefreshMe);
	connect(&client, &Client::signedIn, this, [this](const QString &name) {
		discordName = name;
		UpdateMenu();
		RefreshMe();
		// New machine: go straight to the restore picker (its Cancel means "not now").
		client.Get("/me", [this](int status, json me) {
			if (status == 200 && !job && IsFreshInstall(me)) {
				StartRestore();
			}
		});
	});
	connect(&client, &Client::signedOut, this, [this]() {
		discordName.clear();
		infoAction->setText(QString());
		UpdateMenu();
	});
	connect(&client, &Client::error, this,
		[this](const QString &message) { OBSMessageBox::warning(main, QTStr("SSXCloud.Title"), message); });

	UpdateMenu();

	if (config_get_bool(App()->GetUserConfig(), "SSXCloud", "JustRestored")) {
		QTimer::singleShot(0, this, &UI::ReportAfterRestore); // after the main window is up
	}
}

UI::~UI()
{
	if (job) {
		job->cancelled = true;
	}
	if (worker.joinable()) {
		worker.join();
	}
}

bool UI::BackupBeforeClose()
{
	if (closeBackupTried || job || !client.IsSignedIn() ||
	    !config_get_bool(App()->GetUserConfig(), "SSXCloud", "AutoBackup")) {
		return false;
	}
	closeBackupTried = true;
	closing = true;
	StartBackup();
	closing = job != nullptr;
	return closing;
}

void UI::UpdateMenu()
{
	const bool signedIn = client.IsSignedIn();
	if (!signedIn) {
		signInAction->setText(QTStr("SSXCloud.SignIn"));
	} else if (discordName.isEmpty()) {
		signInAction->setText(QTStr("SSXCloud.SignOutNoName"));
	} else {
		signInAction->setText(QTStr("SSXCloud.SignOut").arg(discordName));
	}
	signInAction->setEnabled(!job);
	backupAction->setEnabled(signedIn && !job);
	restoreAction->setEnabled(signedIn && !job);
	infoAction->setVisible(signedIn && !infoAction->text().isEmpty());
}

void UI::RefreshMe()
{
	if (!client.IsSignedIn() || meLoading || job) {
		return;
	}
	meLoading = true;
	client.Get("/me", [this](int status, json me) {
		meLoading = false;
		if (status == 200) {
			ApplyMe(me);
		}
		UpdateMenu();
	});
}

void UI::ApplyMe(const json &me)
{
	if (!me.is_object()) {
		return;
	}
	if (me.contains("discordName") && me["discordName"].is_string()) {
		discordName = QString::fromStdString(me["discordName"].get<std::string>());
	}

	infoAction->setText(QTStr("SSXCloud.NoBackup"));
	if (me.contains("backups") && me["backups"].is_array()) {
		for (const auto &b : me["backups"]) {
			if (b.is_object() && Field(b, "slot") == 0) { // slot 0 is always the newest
				infoAction->setText(QTStr("SSXCloud.LastBackup")
							    .arg(FormatDate(Field(b, "createdAt")),
								 FormatMachine(Field(b, "machineName"))));
			}
		}
	}
	UpdateMenu();
}

void UI::ReportAfterRestore()
{
	config_t *cfg = App()->GetUserConfig();
	config_remove_value(cfg, "SSXCloud", "JustRestored");
	config_save_safe(cfg, "tmp", nullptr);

	ReportCtx ctx;
	obs_enum_sources(ReportSource, &ctx);
	obs_enum_scenes(ReportSource, &ctx);

	if (ctx.lines.isEmpty()) {
		OBSMessageBox::information(main, QTStr("SSXCloud.Title"), QTStr("SSXCloud.RestoreComplete"));
	} else {
		OBSMessageBox::warning(main, QTStr("SSXCloud.Title"),
				       QTStr("SSXCloud.RestoreReport") + "\n\n" + ctx.lines.join("\n"));
	}
}

std::shared_ptr<UI::Job> UI::StartJob(const QString &label)
{
	if (job) {
		return nullptr;
	}
	auto j = std::make_shared<Job>();
	job = j;

	auto *dlg = new QProgressDialog(label, QTStr("Cancel"), 0, 0, main);
	dlg->setWindowTitle(QTStr("SSXCloud.Title"));
	dlg->setWindowModality(Qt::WindowModal);
	dlg->setMinimumDuration(0);
	dlg->setAutoClose(false);
	dlg->setAutoReset(false);
	connect(dlg, &QProgressDialog::canceled, this, [this, j]() {
		if (j != job) {
			return;
		}
		j->cancelled = true;
		client.Cancel(); // pending callbacks fire with status 0 / ok=false and then see `cancelled`
	});
	dlg->show();
	j->progress = dlg;

	UpdateMenu();
	return j;
}

void UI::SetProgress(const QString &label, qint64 done, qint64 total)
{
	if (!job || !job->progress) {
		return;
	}
	job->progress->setLabelText(label);
	if (total <= 0) {
		job->progress->setRange(0, 0);
	} else {
		job->progress->setRange(0, 1000);
		job->progress->setValue((int)(std::min(done, total) * 1000 / total));
	}
}

void UI::Finish()
{
	auto j = std::move(job);
	if (j && j->progress) {
		j->progress->hide();
		j->progress->deleteLater();
	}
	UpdateMenu();
	if (closing) {
		closing = false;
		QTimer::singleShot(0, main, [m = main]() { m->close(); });
	}
}

void UI::Fail(const QString &message)
{
	const bool silent = !job || job->cancelled;
	if (!silent && closing) { // show it before Finish() closes OBS
		OBSMessageBox::warning(main, QTStr("SSXCloud.Title"), QTStr("SSXCloud.AutoBackupFailed").arg(message));
		return Finish();
	}
	Finish();
	if (!silent) {
		OBSMessageBox::warning(main, QTStr("SSXCloud.Title"), message);
	}
}

void UI::RunInWorker(std::function<void()> work, std::function<void()> done)
{
	if (worker.joinable()) {
		worker.join();
	}
	auto j = job;
	worker = std::thread([this, j, work = std::move(work), done = std::move(done)]() {
		try {
			work();
		} catch (const std::exception &e) { // an exception escaping a std::thread would terminate OBS
			if (j) {
				j->error = QString::fromUtf8(e.what());
			}
		}
		// Queued to the UI thread; dropped if this object is destroyed first (the destructor joins us).
		QMetaObject::invokeMethod(
			this,
			[this, done]() {
				if (worker.joinable()) {
					worker.join();
				}
				done();
			},
			Qt::QueuedConnection);
	});
}

void UI::PostChunks(const QString &path, const std::string &key, std::shared_ptr<json> items, size_t offset,
		    std::shared_ptr<json> merged, Client::JsonCb cb)
{
	if (offset >= items->size()) {
		cb(200, *merged);
		return;
	}
	const size_t n = std::min(kMaxBatch, items->size() - offset);
	json chunk = json::array();
	for (size_t i = 0; i < n; i++) {
		chunk.push_back((*items)[offset + i]);
	}

	client.Post(path, {{key, chunk}}, [this, path, key, items, offset, n, merged, cb](int status, json reply) {
		if (status != 200) {
			cb(status, json());
			return;
		}
		// Merge chunk replies: arrays are concatenated, objects merged.
		if (reply.is_object()) {
			for (auto &[k, v] : reply.items()) {
				json &m = (*merged)[k];
				if (v.is_array()) {
					if (!m.is_array()) {
						m = json::array();
					}
					m.insert(m.end(), v.begin(), v.end());
				} else if (v.is_object()) {
					if (!m.is_object()) {
						m = json::object();
					}
					m.update(v);
				}
			}
		}
		PostChunks(path, key, items, offset + n, merged, cb);
	});
}

void UI::GetMe(std::function<void(const json &me)> cb)
{
	auto j = job;
	client.Get("/me", [this, j, cb](int status, json me) {
		if (j != job) {
			return;
		}
		if (j->cancelled) {
			return Finish();
		}
		if (status != 200 || !me.is_object()) {
			return Fail(StatusError(status));
		}
		ApplyMe(me);
		cb(me);
	});
}

} // namespace SsxCloud
