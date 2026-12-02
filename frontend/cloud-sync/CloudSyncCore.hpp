#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

// Qt-free pure logic for SSX Cloud backup/restore.
namespace SsxCloud {

struct ConfigFile {
	std::string relPath; // forward slashes, relative to appConfigDir
	std::filesystem::path absPath;
};

std::vector<std::filesystem::path> FindMediaPaths(const nlohmann::json &sceneCollection);
// Absolute local path strings (same places and URL/data: exclusions as FindMediaPaths) that do not exist.
std::vector<std::string> FindMissingMediaPaths(const nlohmann::json &sceneCollection);
size_t RewriteMediaPaths(nlohmann::json &sceneCollection, const std::map<std::string, std::string> &oldToNew);

std::vector<ConfigFile> CollectConfigFiles(const std::filesystem::path &appConfigDir,
					   const std::filesystem::path &profilesDir,
					   const std::filesystem::path &scenesDir);

std::string StripIniSection(const std::string &ini, const std::string &section);
std::string StripIniKeys(const std::string &ini, const std::string &section, const std::vector<std::string> &keys);

bool ApplyStagedRestore(const std::filesystem::path &appConfigDir, std::string &error);

// Lowercase hex SHA-256; empty string if the file cannot be read.
std::string Sha256File(const std::filesystem::path &path);

} // namespace SsxCloud
