#include "CloudSyncCore.hpp"
#include "CloudSyncUI.hpp"

#include <OBSApp.hpp>
#include <widgets/OBSBasic.hpp>

#include <qt-wrappers.hpp>

#include <QInputDialog>
#include <QLocale>
#include <QProgressDialog>

#include <algorithm>
#include <fstream>
#include <optional>
#include <set>

extern bool restart;

namespace fs = std::filesystem;
using nlohmann::json;

namespace SsxCloud {

namespace {

bool IsSha256(const std::string &s)
{
	return s.size() == 64 &&
	       std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// Bundle paths come from the server: allow only the items ApplyStagedRestore moves, and nothing that could escape
// the staging folder.
bool IsSafeRelPath(const std::string &rel)
{
	if (rel != "global.ini" && rel != "user.ini" && rel.rfind("basic/", 0) != 0 &&
	    rel.rfind("plugin_config/", 0) != 0) {
		return false;
	}
	if (rel.find_first_of("\\:") != std::string::npos) {
		return false;
	}
	size_t start = 0;
	while (start <= rel.size()) {
		size_t end = rel.find('/', start);
		if (end == std::string::npos) {
			end = rel.size();
		}
		const std::string part = rel.substr(start, end - start);
		if (part.empty() || part == "." || part == "..") {
			return false;
		}
		start = end + 1;
	}
	return true;
}

std::string SafeExt(const std::string &ext)
{
	if (ext.size() > 16 || !std::all_of(ext.begin(), ext.end(), [](char c) {
		    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
	    })) {
		return {};
	}
	return ext;
}

std::optional<std::string> FromBase64(const json &v)
{
	if (!v.is_string()) {
		return std::nullopt;
	}
	auto r = QByteArray::fromBase64Encoding(QByteArray::fromStdString(v.get<std::string>()),
						QByteArray::AbortOnBase64DecodingErrors);
	if (!r) {
		return std::nullopt;
	}
	return r.decoded.toStdString();
}

bool WriteWholeFile(const fs::path &p, const std::string &data)
{
	std::error_code ec;
	fs::create_directories(p.parent_path(), ec);
	std::ofstream f(p, std::ios::binary | std::ios::trunc);
	f.write(data.data(), (std::streamsize)data.size());
	f.close();
	return !f.fail();
}

std::string GenericU8(const fs::path &p)
{
	auto s = p.generic_u8string();
	return std::string(s.begin(), s.end());
}

// Backup's user.ini, without location overrides, plus this machine's sign-in and the restore flags.
std::string StagedUserIni(const std::string &backupIni, const std::string &ssxSection)
{
	std::string ini = StripIniKeys(StripIniSection(backupIni, "SSXCloud"), "General",
				       {"userProfilesLocation", "userScenesLocation"});
	if (!ini.empty() && ini.back() != '\n') {
		ini += '\n';
	}
	return ini + "[SSXCloud]\n" + ssxSection + "HasRestored=true\nJustRestored=true\n";
}

} // namespace

void UI::StartRestore()
{
	if (!client.IsSignedIn()) {
		OBSMessageBox::warning(main, QTStr("SSXCloud.Title"), QTStr("SSXCloud.NotSignedIn"));
		return;
	}
	if (!StartJob(QTStr("SSXCloud.Progress.Connecting"))) {
		return;
	}

	GetMe([this](const json &me) {
		QStringList items;
		std::vector<int> slotNums;
		std::vector<QString> dates, machines;
		const json &backups = Field(me, "backups");
		for (const auto &b : backups.is_array() ? backups : json::array()) {
			const json &slot = Field(b, "slot");
			if (slot != 0 && slot != 1) {
				continue;
			}
			const json &bytes = Field(b, "totalBytes");
			dates.push_back(FormatDate(Field(b, "createdAt")));
			machines.push_back(FormatMachine(Field(b, "machineName")));
			slotNums.push_back(slot.get<int>());
			items << QTStr("SSXCloud.BackupItem")
					 .arg(QTStr(slot == 0 ? "SSXCloud.Latest" : "SSXCloud.Previous"), dates.back(),
					      machines.back(),
					      QLocale().formattedDataSize(bytes.is_number() ? bytes.get<qint64>() : 0));
		}
		if (items.isEmpty()) {
			Finish();
			OBSMessageBox::information(main, QTStr("SSXCloud.Title"), QTStr("SSXCloud.NoBackups"));
			return;
		}

		job->progress->hide();
		bool ok = false;
		const QString choice = QInputDialog::getItem(main, QTStr("SSXCloud.Title"),
							     QTStr("SSXCloud.ChooseBackup"), items, 0, false, &ok);
		const qsizetype idx = items.indexOf(choice);
		if (!ok || idx < 0) {
			return Finish();
		}
		if (OBSMessageBox::question(main, QTStr("SSXCloud.Title"),
					    QTStr("SSXCloud.ConfirmRestore").arg(dates[idx], machines[idx])) !=
		    QMessageBox::Yes) {
			return Finish();
		}
		job->progress->show();
		RestoreFetch(slotNums[idx]);
	});
}

void UI::RestoreFetch(int slot)
{
	auto j = job;
	SetProgress(QTStr("SSXCloud.Progress.Connecting"), 0, 0);
	client.Get(QString("/backup?slot=%1").arg(slot), [this, j](int status, json b) {
		if (j != job) {
			return;
		}
		if (j->cancelled) {
			return Finish();
		}
		if (status == 404) {
			return Fail(QTStr("SSXCloud.NoBackups"));
		}
		if (status != 200) {
			return Fail(StatusError(status));
		}

		auto corrupt = [this](const QString &what) {
			Fail(QTStr("SSXCloud.Error.Corrupt").arg(what));
		};

		const auto bundleText = FromBase64(Field(b, "bundle"));
		if (!bundleText) {
			return corrupt("bundle");
		}
		const json bundle = json::parse(*bundleText, nullptr, false);
		const json &files = Field(bundle, "files");
		if (!files.is_object()) {
			return corrupt("bundle");
		}
		for (const auto &[rel, content] : files.items()) {
			const auto decoded = FromBase64(content);
			if (!IsSafeRelPath(rel) || !decoded) {
				return corrupt(QString::fromStdString(rel));
			}
			j->bundleFiles[rel] = *decoded;
		}
		if (!j->bundleFiles.count("global.ini")) {
			return corrupt("global.ini");
		}

		const fs::path cacheDir = AppConfigDir() / "ssx-cloud-media";
		std::error_code ec;
		fs::create_directories(cacheDir, ec);

		std::map<std::string, size_t> bySha;
		const json &manifestFiles = Field(Field(b, "manifest"), "files");
		if (!manifestFiles.is_array()) {
			return corrupt("manifest");
		}
		for (const auto &f : manifestFiles) {
			const json &sha = Field(f, "sha256");
			const json &size = Field(f, "size");
			const json &paths = Field(f, "original_paths");
			if (!sha.is_string() || !IsSha256(sha.get<std::string>()) || !size.is_number_integer() ||
			    size.get<int64_t>() < 0 || !paths.is_array()) {
				return corrupt("manifest");
			}

			auto [it, added] = bySha.emplace(sha.get<std::string>(), j->media.size());
			if (added) {
				MediaEntry e;
				e.sha256 = sha.get<std::string>();
				e.size = size.get<int64_t>();
				const json &ext = Field(f, "ext");
				e.ext = SafeExt(ext.is_string() ? ext.get<std::string>() : std::string());
				e.file = cacheDir / fs::u8path(e.sha256 + (e.ext.empty() ? "" : "." + e.ext));
				j->media.push_back(std::move(e));
			}
			for (const auto &p : paths) {
				if (p.is_string()) {
					j->media[it->second].originalPaths.push_back(p.get<std::string>());
				}
			}
		}

		RestoreCheckCache();
	});
}

void UI::RestoreCheckCache()
{
	auto j = job;
	SetProgress(QTStr("SSXCloud.Progress.CheckingLocal"), 0, (qint64)j->media.size());
	RunInWorker(
		[this, j]() {
			for (size_t i = 0; i < j->media.size(); i++) {
				if (j->cancelled) {
					return;
				}
				QMetaObject::invokeMethod(
					this,
					[this, j, i]() {
						if (j == job) {
							SetProgress(QTStr("SSXCloud.Progress.CheckingLocal"), (qint64)i,
								    (qint64)j->media.size());
						}
					},
					Qt::QueuedConnection);
				const MediaEntry &e = j->media[i];
				std::error_code ec;
				if (fs::is_regular_file(e.file, ec) && Sha256File(e.file) == e.sha256) {
					continue;
				}
				j->pending.push_back(i);
				j->totalBytes += e.size;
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
			if (j->pending.empty()) {
				return RestoreStage();
			}

			RestoreDownloadNext();
		});
}

// One file at a time, fetching its URL right before the download (URLs expire after 15 min).
void UI::RestoreDownloadNext()
{
	auto j = job;
	if (j->next >= j->pending.size()) {
		return RestoreStage();
	}

	const QString label = QTStr("SSXCloud.Progress.Downloading").arg(j->next + 1).arg(j->pending.size());
	SetProgress(label, j->doneBytes, j->totalBytes);

	const json shas = json::array({j->media[j->pending[j->next]].sha256});
	client.Post("/media/download-urls", {{"sha256s", shas}}, [this, j, label](int status, json reply) {
		if (j != job) {
			return;
		}
		if (j->cancelled) {
			return Finish();
		}
		if (status != 200) {
			return Fail(StatusError(status));
		}
		const MediaEntry &m = j->media[j->pending[j->next]];
		const json &url = Field(Field(reply, "urls"), m.sha256.c_str());
		if (!url.is_string()) {
			return Fail(QTStr("SSXCloud.Error.Download").arg("no download URL"));
		}
		client.DownloadFile(
			QUrl::fromEncoded(QByteArray::fromStdString(url.get<std::string>())), m.file,
			[this, j, label](qint64 done, qint64) {
				if (j == job) {
					SetProgress(label, j->doneBytes + done, j->totalBytes);
				}
			},
			[this, j](bool ok, QString err) {
				if (j != job) {
					return;
				}
				if (j->cancelled) {
					return Finish();
				}
				if (!ok) {
					return Fail(QTStr("SSXCloud.Error.Download").arg(err));
				}
				j->doneBytes += j->media[j->pending[j->next]].size;
				j->next++;
				RestoreDownloadNext();
			});
	});
}

void UI::RestoreStage()
{
	auto j = job;
	const fs::path appDir = AppConfigDir();
	// After the last API call: a refresh may have rotated the tokens since the restore started.
	j->ssxSection.clear();
	// shortcut: copies the token keys Client stores; extend if Client ever stores more.
	for (const char *key : {"Access", "Refresh", "AccessExpires"}) {
		const char *v = config_get_string(App()->GetUserConfig(), "SSXCloud", key);
		if (v && *v) {
			j->ssxSection += std::string(key) + "=" + v + "\n";
		}
	}
	SetProgress(QTStr("SSXCloud.Progress.Preparing"), 0, 0);
	RunInWorker(
		[j, appDir]() {
			for (size_t i : j->pending) {
				if (j->cancelled) {
					return;
				}
				const MediaEntry &e = j->media[i];
				if (Sha256File(e.file) != e.sha256) {
					j->error = QString("downloaded file does not match: %1").arg(e.sha256.c_str());
					return;
				}
			}

			std::map<std::string, std::string> oldToNew;
			for (const auto &e : j->media) {
				for (const auto &orig : e.originalPaths) {
					oldToNew[orig] = GenericU8(e.file);
				}
			}

			const fs::path staging = appDir / "ssx-cloud-staging";
			std::error_code ec;
			fs::remove_all(staging, ec);
			fs::create_directories(staging / "basic", ec); // ApplyStagedRestore requires basic/
			if (ec) {
				j->error = QString::fromStdString("cannot create staging folder: " + ec.message());
				return;
			}

			if (!j->bundleFiles.count("user.ini")) {
				j->bundleFiles["user.ini"] = std::string();
			}
			for (const auto &[rel, content] : j->bundleFiles) {
				std::string out = content;
				if (rel == "user.ini") {
					out = StagedUserIni(content, j->ssxSection);
				} else if (rel == "global.ini") {
					// Locations from the old machine would point OBS away from the restored basic/.
					out = StripIniSection(content, "Locations");
				} else if (rel.rfind("basic/scenes/", 0) == 0 && rel.size() > 5 &&
					   rel.compare(rel.size() - 5, 5, ".json") == 0) {
					json scene = json::parse(content, nullptr, false);
					if (!scene.is_discarded()) {
						RewriteMediaPaths(scene, oldToNew);
						out = scene.dump(4);
					}
				}
				if (!WriteWholeFile(staging / fs::u8path(rel), out)) {
					j->error = QString::fromStdString("cannot write " + rel);
					return;
				}
			}
			if (!WriteWholeFile(staging / "READY", std::string())) {
				j->error = "cannot write READY marker";
			}
		},
		[this, j, appDir]() {
			if (j != job) {
				return;
			}
			if (j->cancelled || !j->error.isEmpty()) {
				std::error_code ec; // a READY marker must not survive a cancelled/failed restore
				fs::remove_all(appDir / "ssx-cloud-staging", ec);
			}
			if (j->cancelled) {
				return Finish();
			}
			if (!j->error.isEmpty()) {
				return Fail(QTStr("SSXCloud.Error.Staging").arg(j->error));
			}

			config_set_bool(App()->GetUserConfig(), "SSXCloud", "HasRestored", true);
			config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
			Finish();
			OBSMessageBox::information(main, QTStr("SSXCloud.Title"), QTStr("SSXCloud.RestartNow"));
			restart = true; // a declined close prompt resets this, but READY stays and applies on next launch
			main->close();
		});
}

} // namespace SsxCloud
