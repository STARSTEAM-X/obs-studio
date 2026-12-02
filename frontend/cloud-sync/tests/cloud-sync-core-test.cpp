#include "CloudSyncCore.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;
using namespace SsxCloud;
using nlohmann::json;

static int failures = 0;
#define CHECK(cond)                                                                   \
	do {                                                                          \
		if (!(cond)) {                                                        \
			++failures;                                                   \
			std::cerr << __FILE__ << ":" << __LINE__ << " CHECK failed: " #cond "\n"; \
		}                                                                     \
	} while (0)

static fs::path root;

static void Touch(const fs::path &p, const std::string &content = "x")
{
	fs::create_directories(p.parent_path());
	std::ofstream(p, std::ios::binary) << content;
}

static std::string Read(const fs::path &p)
{
	std::ifstream f(p, std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(f), {});
}

static std::string U8(const fs::path &p)
{
	auto s = p.generic_u8string();
	return std::string(s.begin(), s.end());
}

static bool Has(const std::vector<fs::path> &v, const fs::path &p)
{
	return std::any_of(v.begin(), v.end(), [&](const fs::path &x) { return x == p; });
}

static void FindsImageAndMediaPaths()
{
	fs::path img = root / "a.png", vid = root / "b.mp4";
	Touch(img);
	Touch(vid);
	json sc = {{"sources",
		    {{{"id", "image_source"}, {"settings", {{"file", U8(img)}}}},
		     {{"id", "ffmpeg_source"}, {"settings", {{"local_file", U8(vid)}}}}}}};
	auto r = FindMediaPaths(sc);
	CHECK(r.size() == 2);
	CHECK(Has(r, img) && Has(r, vid));
}

static void FindsSlideshowArrayPaths()
{
	fs::path a = root / "s1.png", b = root / "s2.png";
	Touch(a);
	Touch(b);
	json sc = {{"sources",
		    {{{"id", "slideshow"},
		      {"settings",
		       {{"files", {{{"value", U8(a)}, {"hidden", false}}, {{"value", U8(b)}, {"hidden", false}}}}}}}}}};
	auto r = FindMediaPaths(sc);
	CHECK(r.size() == 2);
}

static void FindsFilterPaths()
{
	fs::path lut = root / "lut.png";
	Touch(lut);
	json sc = {{"sources",
		    {{{"id", "scene"},
		      {"settings", json::object()},
		      {"filters", {{{"id", "clut_filter"}, {"settings", {{"image_path", U8(lut)}}}}}}}}}};
	auto r = FindMediaPaths(sc);
	CHECK(r.size() == 1 && Has(r, lut));
}

static void FindsUnicodePaths()
{
	fs::path p = root / fs::u8path("\xE0\xB9\x82\xE0\xB8\xA5\xE0\xB9\x82\xE0\xB8\x81\xE0\xB9\x89 \xF0\x9F\x98\x80.png");
	Touch(p);
	json sc = {{"sources", {{{"settings", {{"file", U8(p)}}}}}}};
	auto r = FindMediaPaths(sc);
	CHECK(r.size() == 1 && Has(r, p));
}

static void SkipsMissingFiles()
{
	json sc = {{"sources", {{{"settings", {{"file", U8(root / "nope.png")}}}}}}};
	CHECK(FindMediaPaths(sc).empty());
}

static void FindsMissingMediaPaths()
{
	Touch(root / "here.png");
	const std::string gone = U8(root / "gone.png");
	json sc = {{"sources",
		    {{{"settings",
		       {{"file", gone},
			{"same", gone},
			{"ok", U8(root / "here.png")},
			{"dir", U8(root)},
			{"url", "http://example.com/x.png"},
			{"d", "data:image/png;base64,AAAA"},
			{"rel", "missing-rel.png"},
			{"text", "hello"}}},
		      {"filters", {{{"settings", {{"lut", U8(root / "gone.cube")}}}}}}}}},
		   {"transitions", {{{"settings", {{"path", U8(root / "gone.webm")}}}}}}};
	auto r = FindMissingMediaPaths(sc);
	std::sort(r.begin(), r.end());
	std::vector<std::string> want = {gone, U8(root / "gone.cube"), U8(root / "gone.webm")};
	std::sort(want.begin(), want.end());
	CHECK(r == want);
	json outside = {{"sources", {{{"name", gone}, {"settings", json::object()}}}}};
	CHECK(FindMissingMediaPaths(outside).empty());
}

static void SkipsUrlsAndRelative()
{
	Touch(root / "rel.png");
	json sc = {{"sources",
		    {{{"settings",
		       {{"url", "http://example.com/a.png"},
			{"u2", "https://example.com/a.png"},
			{"d", "data:image/png;base64,AAAA"},
			{"rel", "rel.png"},
			{"dir", U8(root)}}}}}}};
	CHECK(FindMediaPaths(sc).empty());
}

static void DeduplicatesAndIgnoresOutsideSettings()
{
	fs::path img = root / "dup.png";
	Touch(img);
	json sc = {{"sources",
		    {{{"name", U8(img)}, {"settings", {{"file", U8(img)}}}}, {{"settings", {{"file", U8(img)}}}}}}};
	CHECK(FindMediaPaths(sc).size() == 1);
	json sc2 = {{"sources", {{{"name", U8(img)}, {"settings", json::object()}}}}};
	CHECK(FindMediaPaths(sc2).empty());
}

static void RewritesAllReferences()
{
	json sc = {{"sources",
		    {{{"settings", {{"file", "C:/a.png"}}}},
		     {{"settings", {{"file", "C:/a.png"}}}, {"filters", {{{"settings", {{"x", "keep"}}}}}}},
		     {{"settings", {{"files", {{{"value", "C:/a.png"}}, {{"value", "C:/other.png"}}}}}}}}}};
	size_t n = RewriteMediaPaths(sc, {{"C:/a.png", "D:/new/a.png"}});
	CHECK(n == 3);
	CHECK(sc["sources"][0]["settings"]["file"] == "D:/new/a.png");
	CHECK(sc["sources"][1]["settings"]["file"] == "D:/new/a.png");
	CHECK(sc["sources"][2]["settings"]["files"][0]["value"] == "D:/new/a.png");
	CHECK(sc["sources"][2]["settings"]["files"][1]["value"] == "C:/other.png");
}

static void CollectExcludesBakAndBrowserCache()
{
	fs::path cfg = root / "cfg";
	Touch(cfg / "global.ini");
	Touch(cfg / "user.ini");
	Touch(cfg / "basic/profiles/P1/basic.ini");
	Touch(cfg / "basic/profiles/P1/sub/service.json");
	Touch(cfg / "basic/scenes/S1.json");
	Touch(cfg / "basic/scenes/S1.json.bak");
	Touch(cfg / "plugin_config/foo/a.json");
	Touch(cfg / "plugin_config/obs-browser/Cache/x");
	Touch(cfg / "other/ignored.txt");
	auto files = CollectConfigFiles(cfg, cfg / "basic/profiles", cfg / "basic/scenes");
	std::vector<std::string> rel;
	for (auto &f : files) {
		rel.push_back(f.relPath);
		CHECK(fs::is_regular_file(f.absPath));
	}
	std::sort(rel.begin(), rel.end());
	std::vector<std::string> want = {"basic/profiles/P1/basic.ini", "basic/profiles/P1/sub/service.json",
					 "basic/scenes/S1.json", "global.ini", "plugin_config/foo/a.json",
					 "user.ini"};
	CHECK(rel == want);
}

static void StripIniSectionRemovesOnlyThatSection()
{
	std::string ini = "[A]\r\nx=1\r\n[SSXCloud]\r\ntoken=abc\r\nfoo=bar\r\n[B]\r\ny=2\r\n";
	CHECK(StripIniSection(ini, "SSXCloud") == "[A]\r\nx=1\r\n[B]\r\ny=2\r\n");
	CHECK(StripIniSection(ini, "Missing") == ini);
	CHECK(StripIniSection("[SSXCloud]\nk=v", "SSXCloud").empty());
}

static void StripIniKeysOnlyInSection()
{
	std::string ini = "[Basic]\nuserProfilesLocation=C:/x\nkeep=1\n[Other]\nuserProfilesLocation=C:/y\n";
	CHECK(StripIniKeys(ini, "Basic", {"userProfilesLocation", "userScenesLocation"}) ==
	      "[Basic]\nkeep=1\n[Other]\nuserProfilesLocation=C:/y\n");
}

static void ApplyStagedRestoreMovesOldToPreviousAndStagedIntoPlace()
{
	fs::path cfg = root / "restore";
	Touch(cfg / "global.ini", "old-global");
	Touch(cfg / "basic/scenes/old.json", "old-scene");
	Touch(cfg / "ssx-cloud-staging/global.ini", "new-global");
	Touch(cfg / "ssx-cloud-staging/user.ini", "new-user");
	Touch(cfg / "ssx-cloud-staging/basic/scenes/new.json", "new-scene");
	Touch(cfg / "ssx-cloud-staging/READY", "");
	std::string err;
	CHECK(ApplyStagedRestore(cfg, err));
	CHECK(err.empty());
	CHECK(Read(cfg / "global.ini") == "new-global");
	CHECK(Read(cfg / "user.ini") == "new-user");
	CHECK(fs::exists(cfg / "basic/scenes/new.json"));
	CHECK(!fs::exists(cfg / "basic/scenes/old.json"));
	CHECK(!fs::exists(cfg / "ssx-cloud-staging"));
	int n = 0;
	for (auto &d : fs::directory_iterator(cfg / "ssx-cloud-previous")) {
		++n;
		CHECK(d.path().filename().string().size() == 15); // yyyyMMdd-HHmmss
		CHECK(Read(d.path() / "global.ini") == "old-global");
		CHECK(fs::exists(d.path() / "basic/scenes/old.json"));
	}
	CHECK(n == 1);
}

static void ApplyStagedRestoreNoopWithoutReadyMarker()
{
	fs::path cfg = root / "noop";
	Touch(cfg / "global.ini", "old");
	Touch(cfg / "ssx-cloud-staging/global.ini", "new");
	std::string err;
	CHECK(ApplyStagedRestore(cfg, err));
	CHECK(Read(cfg / "global.ini") == "old");
	CHECK(fs::exists(cfg / "ssx-cloud-staging/global.ini"));
	CHECK(!fs::exists(cfg / "ssx-cloud-previous"));
}

static void FindsAndRewritesStingerTransitionPaths()
{
	fs::path v = root / "stinger.webm", m = root / "matte.webm";
	Touch(v);
	Touch(m);
	json sc = {{"sources", json::array()},
		   {"transitions",
		    {{{"id", "obs_stinger_transition"}, {"settings", {{"path", U8(v)}, {"track_matte_path", U8(m)}}}}}}};
	auto r = FindMediaPaths(sc);
	CHECK(r.size() == 2 && Has(r, v) && Has(r, m));
	CHECK(RewriteMediaPaths(sc, {{U8(v), "D:/s.webm"}}) == 1);
	CHECK(sc["transitions"][0]["settings"]["path"] == "D:/s.webm");
}

static void StripIniHandlesUtf8Bom()
{
	std::string ini = "\xEF\xBB\xBF[SSXCloud]\r\ntoken=abc\r\n[B]\r\ny=2\r\n";
	CHECK(StripIniSection(ini, "SSXCloud") == "[B]\r\ny=2\r\n");
	std::string ini2 = "\xEF\xBB\xBF[Basic]\nuserScenesLocation=x\nkeep=1\n";
	CHECK(StripIniKeys(ini2, "Basic", {"userScenesLocation"}) == "\xEF\xBB\xBF[Basic]\nkeep=1\n");
}

static void ApplyStagedRestoreRefusesIncompleteStaging()
{
	fs::path cfg = root / "incomplete";
	Touch(cfg / "global.ini", "old");
	Touch(cfg / "basic/scenes/old.json", "o");
	Touch(cfg / "ssx-cloud-staging/READY", "");
	std::string err;
	CHECK(!ApplyStagedRestore(cfg, err));
	CHECK(!err.empty());
	CHECK(Read(cfg / "global.ini") == "old");
	CHECK(fs::exists(cfg / "basic/scenes/old.json"));
	CHECK(!fs::exists(cfg / "ssx-cloud-previous"));
}

static void ApplyStagedRestoreKeepsLocalBrowserData()
{
	fs::path cfg = root / "browser";
	Touch(cfg / "global.ini", "old");
	Touch(cfg / "plugin_config/obs-browser/login", "secret");
	Touch(cfg / "plugin_config/other/a.json", "o");
	Touch(cfg / "ssx-cloud-staging/global.ini", "new");
	Touch(cfg / "ssx-cloud-staging/basic/scenes/n.json", "n");
	Touch(cfg / "ssx-cloud-staging/plugin_config/foo/b.json", "f");
	Touch(cfg / "ssx-cloud-staging/READY", "");
	std::string err;
	CHECK(ApplyStagedRestore(cfg, err));
	CHECK(Read(cfg / "plugin_config/obs-browser/login") == "secret");
	CHECK(fs::exists(cfg / "plugin_config/foo/b.json"));
	CHECK(!fs::exists(cfg / "plugin_config/other/a.json"));
	CHECK(!fs::exists(cfg / "ssx-cloud-staging"));
}

static void ApplyStagedRestoreSafetyFolderCollision()
{
	fs::path cfg = root / "collide";
	for (int i = 0; i < 2; ++i) {
		Touch(cfg / "global.ini", "old" + std::to_string(i));
		Touch(cfg / "ssx-cloud-staging/global.ini", "new");
		Touch(cfg / "ssx-cloud-staging/basic/x.json", "n");
		Touch(cfg / "ssx-cloud-staging/READY", "");
		std::string err;
		CHECK(ApplyStagedRestore(cfg, err));
	}
	int n = 0;
	for (auto &d : fs::directory_iterator(cfg / "ssx-cloud-previous")) {
		(void)d;
		++n;
	}
	CHECK(n == 2);
}

static void Sha256OfKnownContent()
{
	Touch(root / "abc.txt", "abc");
	CHECK(Sha256File(root / "abc.txt") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	CHECK(Sha256File(root / "missing.txt").empty());
}

int main()
{
	root = fs::temp_directory_path() /
	       ("ssx-cloud-core-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	fs::create_directories(root);

	FindsImageAndMediaPaths();
	FindsSlideshowArrayPaths();
	FindsFilterPaths();
	FindsUnicodePaths();
	SkipsMissingFiles();
	FindsMissingMediaPaths();
	SkipsUrlsAndRelative();
	DeduplicatesAndIgnoresOutsideSettings();
	RewritesAllReferences();
	CollectExcludesBakAndBrowserCache();
	StripIniSectionRemovesOnlyThatSection();
	StripIniKeysOnlyInSection();
	ApplyStagedRestoreMovesOldToPreviousAndStagedIntoPlace();
	ApplyStagedRestoreNoopWithoutReadyMarker();
	FindsAndRewritesStingerTransitionPaths();
	StripIniHandlesUtf8Bom();
	ApplyStagedRestoreRefusesIncompleteStaging();
	ApplyStagedRestoreKeepsLocalBrowserData();
	ApplyStagedRestoreSafetyFolderCollision();
	Sha256OfKnownContent();

	std::error_code ec;
	fs::remove_all(root, ec);
	std::cerr << (failures ? "FAILED: " : "OK: ") << failures << " failure(s)\n";
	return failures ? 1 : 0;
}
