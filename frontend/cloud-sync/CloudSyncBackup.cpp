#include "CloudSyncCore.hpp"
#include "CloudSyncUI.hpp"

#include <OBSApp.hpp>
#include <widgets/OBSBasic.hpp>

#include <qt-wrappers.hpp>

#include <QCryptographicHash>
#include <QLocale>
#include <QMessageBox>
#include <QPushButton>
#include <QSysInfo>

#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using nlohmann::json;

namespace SsxCloud {

namespace {

// Exact UTF-8 spelling of the path (no separator normalisation), as stored in scene JSON.
std::string U8(const fs::path &p)
{
	auto s = p.u8string();
	return std::string(s.begin(), s.end());
}

bool ReadWholeFile(const fs::path &p, std::string &out)
{
	std::ifstream f(p, std::ios::binary);
	if (!f) {
		return false;
	}
	std::ostringstream ss;
	ss << f.rdbuf();
	out = ss.str();
	return !f.bad();
}

std::string Base64(const std::string &data)
{
	return QByteArray::fromStdString(data).toBase64().toStdString();
}

json FilesOf(const std::vector<MediaEntry> &media, const std::vector<size_t> &which)
{
	json files = json::array();
	for (size_t i : which) {
		files.push_back({{"sha256", media[i].sha256}, {"size", media[i].size}});
	}
	return files;
}

} // namespace

void UI::StartBackup()
{
	if (!client.IsSignedIn()) {
		OBSMessageBox::warning(main, QTStr("SSXCloud.Title"), QTStr("SSXCloud.NotSignedIn"));
		return;
	}
	if (!StartJob(QTStr("SSXCloud.Progress.Connecting"))) {
		return;
	}

	main->SaveProject(); // queued, so it runs before the /me reply arrives
	config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
	config_save_safe(App()->GetAppConfig(), "tmp", nullptr);

	job->appConfigDir = AppConfigDir();
	job->profilesDir = App()->userProfilesLocation / fs::u8path("obs-studio/basic/profiles");
	job->scenesDir = App()->userScenesLocation / fs::u8path("obs-studio/basic/scenes");
	job->userIni = App()->userConfigLocation / fs::u8path("obs-studio/user.ini");

	GetMe([this](const json &me) {
		if (closing && IsFreshInstall(me)) {
			return Finish(); // never auto-push a fresh install's empty config over the real backup
		}
		const QString thisMachine = QSysInfo::machineHostName();
		const bool hasRestored = config_get_bool(App()->GetUserConfig(), "SSXCloud", "HasRestored");
		const json &backups = Field(me, "backups");
		for (const auto &b : backups.is_array() ? backups : json::array()) {
			if (Field(b, "slot") != 0 || !Field(b, "machineName").is_string()) {
				continue;
			}
			const QString machine = FormatMachine(b["machineName"]);
			if (hasRestored || machine.compare(thisMachine, Qt::CaseInsensitive) == 0) {
				continue;
			}

			// Protects the old machine's backup when backing up from a fresh install by mistake.
			QMessageBox box(QMessageBox::Warning, QTStr("SSXCloud.Title"),
					QTStr("SSXCloud.WrongMachine").arg(machine), QMessageBox::Cancel, main);
			QPushButton *go = box.addButton(QTStr("SSXCloud.BackupAnyway"), QMessageBox::DestructiveRole);
			box.setDefaultButton(QMessageBox::Cancel);
			box.exec();
			if (box.clickedButton() != go) {
				return Finish();
			}
		}
		BackupCollect();
	});
}

void UI::BackupCollect()
{
	auto j = job;
	SetProgress(QTStr("SSXCloud.Progress.Hashing"), 0, 0);
	if (closing) {
		const char *last = config_get_string(App()->GetUserConfig(), "SSXCloud", "LastBundleSha");
		j->lastBundleSha = last ? last : "";
	}

	RunInWorker(
		[this, j]() {
			std::vector<ConfigFile> files =
				CollectConfigFiles(j->appConfigDir, j->profilesDir, j->scenesDir);
			// user.ini lives in the user config location, which may differ from appConfigDir.
			files.erase(std::remove_if(files.begin(), files.end(),
						   [](const ConfigFile &f) { return f.relPath == "user.ini"; }),
				    files.end());
			std::error_code ec;
			if (fs::is_regular_file(j->userIni, ec)) {
				files.push_back({"user.ini", j->userIni});
			}

			json bundleFiles = json::object();
			std::vector<std::string> mediaPaths;
			std::set<std::string> seen;
			for (const auto &f : files) {
				std::string content;
				if (!ReadWholeFile(f.absPath, content)) {
					j->skipped.push_back(U8(f.absPath));
					continue;
				}
				if (f.relPath == "user.ini") {
					content = StripIniSection(content, "SSXCloud"); // never upload tokens
				}
				if (f.relPath.rfind("basic/scenes/", 0) == 0) {
					const json scene = json::parse(content, nullptr, false);
					if (!scene.is_discarded()) {
						for (const auto &p : FindMediaPaths(scene)) {
							if (seen.insert(U8(p)).second) {
								mediaPaths.push_back(U8(p));
							}
						}
						for (const auto &m : FindMissingMediaPaths(scene)) {
							if (seen.insert(m).second) {
								j->notFound.push_back(m);
							}
						}
					}
				}
				bundleFiles[f.relPath] = Base64(content);
			}
			j->configFiles = bundleFiles.size();
			j->bundle = Base64(json{{"files", bundleFiles}}.dump());
			j->bundleSha = QCryptographicHash::hash(QByteArray::fromStdString(j->bundle),
								QCryptographicHash::Sha256)
					       .toHex()
					       .toStdString();
			// shortcut: a media file edited in place under the same path is not noticed here; a manual backup still catches it
			if (!j->lastBundleSha.empty() && j->bundleSha == j->lastBundleSha) {
				j->unchanged = true;
				return;
			}

			std::map<std::string, size_t> bySha;
			for (size_t i = 0; i < mediaPaths.size(); i++) {
				if (j->cancelled) {
					return;
				}
				QMetaObject::invokeMethod(
					this,
					[this, j, i, n = mediaPaths.size()]() {
						if (j == job) {
							SetProgress(QTStr("SSXCloud.Progress.Hashing"), (qint64)i,
								    (qint64)n);
						}
					},
					Qt::QueuedConnection);

				const fs::path p = fs::u8path(mediaPaths[i]);
				const auto size = fs::file_size(p, ec);
				const std::string sha = ec ? std::string() : Sha256File(p);
				if (sha.empty()) {
					j->skipped.push_back(mediaPaths[i]);
					continue;
				}
				auto [it, added] = bySha.emplace(sha, j->media.size());
				if (added) {
					MediaEntry e;
					e.sha256 = sha;
					e.size = (int64_t)size;
					e.ext = U8(p.extension());
					if (!e.ext.empty() && e.ext[0] == '.') {
						e.ext.erase(0, 1);
					}
					e.file = p;
					j->media.push_back(std::move(e));
				}
				j->media[it->second].originalPaths.push_back(mediaPaths[i]);
			}
		},
		[this, j]() {
			if (j != job) {
				return;
			}
			if (j->cancelled) {
				return Finish();
			}
			if (!j->error.isEmpty()) {
				return Fail(j->error);
			}
			if (j->unchanged) {
				return Finish();
			}
			BackupCheck();
		});
}

void UI::BackupCheck()
{
	if (job->media.empty()) {
		return BackupPut();
	}

	auto j = job;
	std::vector<size_t> all(j->media.size());
	for (size_t i = 0; i < all.size(); i++) {
		all[i] = i;
	}

	SetProgress(QTStr("SSXCloud.Progress.Checking"), 0, 0);
	PostChunks("/media/check", "files", std::make_shared<json>(FilesOf(j->media, all)), 0,
		   std::make_shared<json>(json::object()), [this, j](int status, json reply) {
			   if (j != job) {
				   return;
			   }
			   if (j->cancelled) {
				   return Finish();
			   }
			   if (status != 200) {
				   return Fail(StatusError(status));
			   }

			   std::set<std::string> missing;
			   const json list = Field(reply, "missing");
			   for (const auto &s : list) {
				   if (s.is_string()) {
					   missing.insert(s.get<std::string>());
				   }
			   }
			   for (size_t i = 0; i < j->media.size(); i++) {
				   if (missing.count(j->media[i].sha256)) {
					   j->pending.push_back(i);
					   j->totalBytes += j->media[i].size;
				   }
			   }
			   if (j->pending.empty()) {
				   return BackupPut();
			   }

			   BackupUploadNext();
		   });
}

// One file at a time: fetch its URL right before uploading (URLs expire after 15 min) and commit it right after,
// so a slow backup keeps its progress and a retry skips everything already committed.
void UI::BackupUploadNext()
{
	auto j = job;
	if (j->next >= j->pending.size()) {
		return BackupPut();
	}

	const QString label = QTStr("SSXCloud.Progress.Uploading").arg(j->next + 1).arg(j->pending.size());
	SetProgress(label, j->doneBytes, j->totalBytes);

	const json files = FilesOf(j->media, {j->pending[j->next]});
	client.Post("/media/upload-urls", {{"files", files}}, [this, j, label, files](int status, json reply) {
		if (j != job) {
			return;
		}
		if (j->cancelled) {
			return Finish();
		}
		if (status != 200) {
			return Fail(StatusError(status));
		}
		const MediaEntry &cur = j->media[j->pending[j->next]];
		const json &url = Field(Field(reply, "urls"), cur.sha256.c_str());
		if (!url.is_string()) {
			return Fail(QTStr("SSXCloud.Error.Upload")
					    .arg(QString::fromStdString(U8(cur.file)), "no upload URL"));
		}

		client.UploadFile(
			QUrl::fromEncoded(QByteArray::fromStdString(url.get<std::string>())), cur.file,
			[this, j, label](qint64 done, qint64) {
				if (j == job) {
					SetProgress(label, j->doneBytes + done, j->totalBytes);
				}
			},
			[this, j, files](bool ok, QString err) {
				if (j != job) {
					return;
				}
				if (j->cancelled) {
					return Finish();
				}
				const MediaEntry &up = j->media[j->pending[j->next]];
				if (!ok) {
					return Fail(QTStr("SSXCloud.Error.Upload")
							    .arg(QString::fromStdString(U8(up.file)), err));
				}
				client.Post("/media/commit", {{"files", files}}, [this, j](int st, json) {
					if (j != job) {
						return;
					}
					if (j->cancelled) {
						return Finish();
					}
					if (st != 200) {
						return Fail(StatusError(st));
					}
					j->doneBytes += j->media[j->pending[j->next]].size;
					j->next++;
					BackupUploadNext();
				});
			});
	});
}

void UI::BackupPut()
{
	auto j = job;
	json manifest = {{"files", json::array()}};
	for (const auto &m : j->media) {
		manifest["files"].push_back(
			{{"sha256", m.sha256}, {"size", m.size}, {"ext", m.ext}, {"original_paths", m.originalPaths}});
	}

	const json body = {{"obsVersion", obs_get_version_string()},
			   {"machineName", QSysInfo::machineHostName().toStdString()},
			   {"bundle", j->bundle},
			   {"manifest", manifest}};

	SetProgress(QTStr("SSXCloud.Progress.Saving"), 0, 0);
	client.Put("/backup", body, [this, j](int status, json) {
		if (j != job) {
			return;
		}
		if (j->cancelled) {
			return Finish();
		}
		if (status != 200) {
			return Fail(StatusError(status));
		}
		config_set_string(App()->GetUserConfig(), "SSXCloud", "LastBundleSha", j->bundleSha.c_str());
		config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
		if (closing) {
			return Finish(); // quiet on success; Finish() closes OBS
		}

		QString msg = QTStr("SSXCloud.BackupDone")
				      .arg(j->configFiles)
				      .arg(j->media.size())
				      .arg(j->pending.size())
				      .arg(QLocale().formattedDataSize(j->totalBytes));
		auto list = [](const std::vector<std::string> &v) {
			QStringList lines;
			for (size_t i = 0; i < v.size() && i < 20; i++) {
				lines << QString::fromStdString(v[i]);
			}
			if (v.size() > 20) {
				lines << QTStr("SSXCloud.AndMore").arg(v.size() - 20);
			}
			return lines.join("\n");
		};
		if (!j->notFound.empty()) {
			msg += "\n\n" + QTStr("SSXCloud.BackupNotFound").arg(list(j->notFound));
		}
		if (!j->skipped.empty()) {
			msg += "\n\n" + QTStr("SSXCloud.BackupSkipped").arg(list(j->skipped));
		}
		Finish();
		RefreshMe();
		OBSMessageBox::information(main, QTStr("SSXCloud.Title"), msg);
	});
}

} // namespace SsxCloud
