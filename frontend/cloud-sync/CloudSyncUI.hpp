#pragma once

#include "CloudSyncClient.hpp"

#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class OBSBasic;
class QAction;
class QMenu;
class QProgressDialog;

namespace SsxCloud {

// Tools -> SSX Cloud menu plus the Backup / Restore flows. Owned by (a child of) the main window.
class UI : public QObject {
	Q_OBJECT

public:
	UI(OBSBasic *main, QMenu *toolsMenu);
	~UI() override;

	// Starts the auto-backup on close and returns true if the close should wait for it.
	bool BackupBeforeClose();

private:
	struct Job; // one running Backup or Restore

	OBSBasic *main;
	Client client;
	QMenu *menu;
	QAction *signInAction;
	QAction *backupAction;
	QAction *restoreAction;
	QAction *autoBackupAction;
	QAction *infoAction;
	QString discordName;
	bool meLoading = false;
	bool closing = false;          // the running backup was started by closing OBS
	bool closeBackupTried = false; // one auto-backup per close; the next close goes through
	std::shared_ptr<Job> job;
	std::thread worker;

	void UpdateMenu();
	void RefreshMe();
	void ApplyMe(const nlohmann::json &me);
	void ReportAfterRestore();

	// Shared plumbing for the flows (CloudSyncUI.cpp).
	std::shared_ptr<Job> StartJob(const QString &label);
	void SetProgress(const QString &label, qint64 done, qint64 total);
	void Fail(const QString &message);
	void Finish();
	void RunInWorker(std::function<void()> work, std::function<void()> done);
	void PostChunks(const QString &path, const std::string &key, std::shared_ptr<nlohmann::json> items,
			size_t offset, std::shared_ptr<nlohmann::json> merged, Client::JsonCb cb);
	void GetMe(std::function<void(const nlohmann::json &me)> cb);

	// CloudSyncBackup.cpp
	void StartBackup();
	void BackupCollect();
	void BackupCheck();
	void BackupUploadNext();
	void BackupPut();

	// CloudSyncRestore.cpp
	void StartRestore();
	void RestoreFetch(int slot);
	void RestoreCheckCache();
	void RestoreDownloadNext();
	void RestoreStage();
};

struct MediaEntry {
	std::string sha256;
	int64_t size = 0;
	std::string ext; // without dot, may be empty
	std::vector<std::string> originalPaths;
	std::filesystem::path file; // backup: a local copy to upload; restore: cache destination
};

struct UI::Job {
	std::atomic<bool> cancelled{false};
	QPointer<QProgressDialog> progress;
	QString error; // set by a worker, read after it finishes

	std::vector<MediaEntry> media;
	std::vector<size_t> pending; // indexes into media still to upload / download
	size_t next = 0;
	qint64 doneBytes = 0;
	qint64 totalBytes = 0;

	// Backup
	std::filesystem::path appConfigDir, profilesDir, scenesDir, userIni;
	std::string bundle; // base64 of {"files":{relPath: base64 content}}
	size_t configFiles = 0;
	std::string bundleSha;     // hex SHA-256 of bundle
	std::string lastBundleSha; // auto-backup only: bundle of the last backup, to skip unchanged ones
	bool unchanged = false;
	std::vector<std::string> skipped;  // unreadable files
	std::vector<std::string> notFound; // referenced by scenes but missing on disk

	// Restore
	std::map<std::string, std::string> bundleFiles; // relPath -> content
	std::string ssxSection;                         // this machine's [SSXCloud] lines, for the staged user.ini
};

// Helpers shared between the UI source files.
// o[key], or null when o is not an object or lacks key (server replies are not trusted to be well-formed).
inline const nlohmann::json &Field(const nlohmann::json &o, const char *key)
{
	static const nlohmann::json null;
	if (!o.is_object()) {
		return null;
	}
	auto it = o.find(key);
	return it == o.end() ? null : *it;
}
std::filesystem::path AppConfigDir();
QString StatusError(int status);
QString FormatDate(const nlohmann::json &isoString);
QString FormatMachine(const nlohmann::json &machineName);
// This install has never backed up or restored, but the cloud already holds a backup (likely a new machine).
bool IsFreshInstall(const nlohmann::json &me);

} // namespace SsxCloud
