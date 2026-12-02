#include "CloudSyncCore.hpp"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <set>
#include <type_traits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

namespace fs = std::filesystem;
using nlohmann::json;

namespace SsxCloud {

namespace {

std::string ToU8(const fs::path &p)
{
	auto s = p.generic_u8string();
	return std::string(s.begin(), s.end());
}

bool IsLocalAbsolute(const std::string &s)
{
	if (s.empty() || s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0 || s.rfind("data:", 0) == 0)
		return false;
	try {
		return fs::u8path(s).is_absolute();
	} catch (...) {
		return false;
	}
}

bool IsExistingAbsoluteFile(const std::string &s)
{
	std::error_code ec;
	return IsLocalAbsolute(s) && fs::is_regular_file(fs::u8path(s), ec);
}

// Calls fn(string&) for every string anywhere under sources[*].settings and sources[*].filters[*].settings.
template<typename Json, typename Fn> void ForEachSettingsString(Json &root, Fn &&fn)
{
	auto walk = [&](auto &self, auto &v) -> void {
		if (v.is_string())
			fn(v.template get_ref<std::conditional_t<std::is_const_v<std::remove_reference_t<decltype(v)>>, const std::string &, std::string &>>());
		else if (v.is_object() || v.is_array())
			for (auto &child : v)
				self(self, child);
	};
	if (!root.is_object())
		return;
	auto trans = root.find("transitions"); // stinger: settings.path / track_matte_path
	if (trans != root.end() && trans->is_array()) {
		for (auto &t : *trans) {
			if (!t.is_object())
				continue;
			auto ts = t.find("settings");
			if (ts != t.end())
				walk(walk, *ts);
		}
	}
	auto src = root.find("sources");
	if (src == root.end() || !src->is_array())
		return;
	for (auto &source : *src) {
		if (!source.is_object())
			continue;
		auto s = source.find("settings");
		if (s != source.end())
			walk(walk, *s);
		auto f = source.find("filters");
		if (f != source.end() && f->is_array()) {
			for (auto &filter : *f) {
				if (!filter.is_object())
					continue;
				auto fs_ = filter.find("settings");
				if (fs_ != filter.end())
					walk(walk, *fs_);
			}
		}
	}
}

bool IsSectionHeader(const std::string &line, std::string *name = nullptr)
{
	size_t b = line.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0; // UTF-8 BOM on first line
	b = line.find_first_not_of(" \t", b);
	if (b == std::string::npos || line[b] != '[')
		return false;
	size_t e = line.find(']', b);
	if (e == std::string::npos)
		return false;
	if (name)
		*name = line.substr(b + 1, e - b - 1);
	return true;
}

// Splits into lines keeping their terminators so output preserves original line endings.
std::vector<std::string> SplitLines(const std::string &s)
{
	std::vector<std::string> out;
	size_t i = 0;
	while (i < s.size()) {
		size_t nl = s.find('\n', i);
		size_t end = nl == std::string::npos ? s.size() : nl + 1;
		out.push_back(s.substr(i, end - i));
		i = end;
	}
	return out;
}

std::string LocalTimestamp()
{
	std::time_t t = std::time(nullptr);
	std::tm tm{};
#ifdef _WIN32
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	char buf[32];
	std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
	return buf;
}

} // namespace

std::vector<fs::path> FindMediaPaths(const json &sceneCollection)
{
	std::vector<fs::path> result;
	std::set<std::string> seen;
	ForEachSettingsString(sceneCollection, [&](const std::string &s) {
		if (IsExistingAbsoluteFile(s) && seen.insert(s).second)
			result.push_back(fs::u8path(s));
	});
	return result;
}

std::vector<std::string> FindMissingMediaPaths(const json &sceneCollection)
{
	std::vector<std::string> result;
	std::set<std::string> seen;
	ForEachSettingsString(sceneCollection, [&](const std::string &s) {
		std::error_code ec;
		if (IsLocalAbsolute(s) && !fs::exists(fs::u8path(s), ec) && seen.insert(s).second)
			result.push_back(s);
	});
	return result;
}

size_t RewriteMediaPaths(json &sceneCollection, const std::map<std::string, std::string> &oldToNew)
{
	size_t count = 0;
	ForEachSettingsString(sceneCollection, [&](std::string &s) {
		auto it = oldToNew.find(s);
		if (it != oldToNew.end()) {
			s = it->second;
			++count;
		}
	});
	return count;
}

std::vector<ConfigFile> CollectConfigFiles(const fs::path &appConfigDir, const fs::path &profilesDir,
					   const fs::path &scenesDir)
{
	std::vector<ConfigFile> out;
	std::error_code ec;

	auto add = [&](const std::string &rel, const fs::path &abs) { out.push_back({rel, abs}); };
	auto addTree = [&](const std::string &relBase, const fs::path &dir, const fs::path &skipDir) {
		std::error_code e;
		if (!fs::is_directory(dir, e))
			return;
		fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, e), end;
		for (; !e && it != end; it.increment(e)) {
			if (!skipDir.empty() && it->path() == skipDir) {
				it.disable_recursion_pending();
				continue;
			}
			std::error_code e2;
			if (!it->is_regular_file(e2))
				continue;
			add(relBase + "/" + ToU8(fs::relative(it->path(), dir, e2)), it->path());
		}
	};

	for (const char *name : {"global.ini", "user.ini"})
		if (fs::is_regular_file(appConfigDir / name, ec))
			add(name, appConfigDir / name);

	addTree("basic/profiles", profilesDir, {});

	if (fs::is_directory(scenesDir, ec)) {
		for (fs::directory_iterator it(scenesDir, ec), end; !ec && it != end; it.increment(ec)) {
			std::error_code e2;
			if (it->is_regular_file(e2) && it->path().extension() == ".json")
				add("basic/scenes/" + ToU8(it->path().filename()), it->path());
		}
	}

	addTree("plugin_config", appConfigDir / "plugin_config", appConfigDir / "plugin_config" / "obs-browser");
	return out;
}

std::string StripIniSection(const std::string &ini, const std::string &section)
{
	std::string out, name;
	bool skipping = false;
	for (const auto &line : SplitLines(ini)) {
		if (IsSectionHeader(line, &name))
			skipping = (name == section);
		if (!skipping)
			out += line;
	}
	return out;
}

std::string StripIniKeys(const std::string &ini, const std::string &section, const std::vector<std::string> &keys)
{
	std::string out, name;
	bool inSection = false;
	for (const auto &line : SplitLines(ini)) {
		if (IsSectionHeader(line, &name)) {
			inSection = (name == section);
		} else if (inSection) {
			size_t eq = line.find('=');
			if (eq != std::string::npos) {
				size_t b = line.find_first_not_of(" \t");
				std::string key = line.substr(b, eq - b);
				key.erase(key.find_last_not_of(" \t") + 1);
				if (std::find(keys.begin(), keys.end(), key) != keys.end())
					continue;
			}
		}
		out += line;
	}
	return out;
}

bool ApplyStagedRestore(const fs::path &appConfigDir, std::string &error)
{
	static const char *const items[] = {"global.ini", "user.ini", "basic", "plugin_config"};

	const fs::path staging = appConfigDir / "ssx-cloud-staging";
	std::error_code ec;
	if (!fs::exists(staging / "READY", ec))
		return true;

	// An incomplete staging tree must never displace a working config.
	if (!fs::is_directory(staging / "basic", ec) || !fs::is_regular_file(staging / "global.ini", ec)) {
		error = "staged restore is incomplete (missing basic/ or global.ini)";
		return false;
	}

	const fs::path prevRoot = appConfigDir / "ssx-cloud-previous";
	const std::string stamp = LocalTimestamp();
	fs::path safety = prevRoot / stamp;
	for (int i = 1; fs::exists(safety, ec); ++i)
		safety = prevRoot / (stamp + "-" + std::to_string(i));

	std::vector<std::string> movedOld;    // items now in safety
	std::vector<std::string> movedStaged; // items now in appConfigDir, from staging
	bool keptBrowser = false;             // live plugin_config/obs-browser carried over

	const fs::path liveBrowser = appConfigDir / "plugin_config" / "obs-browser";
	const fs::path safetyBrowser = safety / "plugin_config" / "obs-browser";

	auto fail = [&](const std::string &msg) {
		std::error_code e;
		// Undo in reverse order.
		if (keptBrowser)
			fs::rename(liveBrowser, safetyBrowser, e);
		for (const auto &n : movedStaged)
			fs::rename(appConfigDir / n, staging / n, e);
		for (const auto &n : movedOld)
			fs::rename(safety / n, appConfigDir / n, e);
		error = msg;
		return false;
	};

	fs::create_directories(safety, ec);
	if (ec)
		return fail("cannot create " + ToU8(safety) + ": " + ec.message());

	for (const char *n : items) {
		if (!fs::exists(appConfigDir / n, ec))
			continue;
		fs::rename(appConfigDir / n, safety / n, ec);
		if (ec)
			return fail(std::string("cannot back up ") + n + ": " + ec.message());
		movedOld.push_back(n);
	}
	for (const char *n : items) {
		if (!fs::exists(staging / n, ec))
			continue;
		fs::rename(staging / n, appConfigDir / n, ec);
		if (ec)
			return fail(std::string("cannot restore ") + n + ": " + ec.message());
		movedStaged.push_back(n);
	}

	// obs-browser data is never backed up; keep the local copy (browser dock logins).
	if (fs::is_directory(safetyBrowser, ec) && !fs::exists(liveBrowser, ec)) {
		fs::create_directories(liveBrowser.parent_path(), ec);
		fs::rename(safetyBrowser, liveBrowser, ec);
		if (ec)
			return fail("cannot keep obs-browser data: " + ec.message());
		keptBrowser = true;
	}

	// Drop the marker first so a half-deleted staging dir can never be re-applied.
	fs::remove(staging / "READY", ec);
	if (fs::exists(staging / "READY", ec))
		return true; // applied; incomplete-staging guard above blocks any re-run
	fs::remove_all(staging, ec); // best effort
	return true;
}

std::string Sha256File(const fs::path &path)
{
#ifdef _WIN32
	std::ifstream f(path, std::ios::binary);
	if (!f)
		return {};

	BCRYPT_ALG_HANDLE alg = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	std::string result;

	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
		return {};
	if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
		std::vector<char> buf(1 << 20);
		bool ok = true;
		while (f) {
			f.read(buf.data(), (std::streamsize)buf.size());
			std::streamsize n = f.gcount();
			if (n > 0 && BCryptHashData(hash, (PUCHAR)buf.data(), (ULONG)n, 0) < 0) {
				ok = false;
				break;
			}
		}
		unsigned char digest[32];
		if (ok && f.eof() && BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0) {
			static const char hex[] = "0123456789abcdef";
			for (unsigned char b : digest) {
				result += hex[b >> 4];
				result += hex[b & 15];
			}
		}
		BCryptDestroyHash(hash);
	}
	BCryptCloseAlgorithmProvider(alg, 0);
	return result;
#else
	(void)path;
	return {};
#endif
}

} // namespace SsxCloud
