#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace keyrecord {

inline constexpr char DEFAULT_SERVER_ADDRESS[] = "127.0.0.1";
inline constexpr unsigned short DEFAULT_SERVER_PORT = 3000;

struct ConfigFileValues {
    std::optional<std::string> address;
    std::optional<unsigned short> port;
    std::optional<std::string> dbPath;
};

struct ServerConfig {
    std::string address = DEFAULT_SERVER_ADDRESS;
    unsigned short port = DEFAULT_SERVER_PORT;
    std::string dbPath;
};

enum class RunMode {
    Capture,
    Server,
};

struct AppLaunchOptions {
    RunMode mode = RunMode::Capture;
    ServerConfig serverConfig;
};

// 标准 UTF-8 字符串与 std::filesystem::path 互转，避免 Windows 窄字符代码页污染路径。
std::filesystem::path utf8ToPath(std::string_view utf8);
std::string pathToUtf8(const std::filesystem::path& path);

std::string getConfigDir();
std::string defaultDatabaseFileName();
std::string getDefaultDatabasePath();
std::string getDefaultConfigFilePath();
bool ensureParentDirectoryExists(const std::string& filePath, std::string* errorMessage = nullptr);

ConfigFileValues parseConfigText(const std::string& text, std::string* warnings = nullptr);
ConfigFileValues parseConfigFile(const std::string& path, std::string* warnings = nullptr);

std::string resolveDatabasePath();
void applyConfigFileValues(ServerConfig& config, const ConfigFileValues& values);
ServerConfig resolveServerConfig();

std::optional<AppLaunchOptions> parseCommandLine(
    int argc,
    const char* const argv[],
    std::string* errorMessage = nullptr);

std::string buildVisualizationPageUrl(const ConfigFileValues& values);
std::string buildVisualizationPageUrl(const ServerConfig& config);
std::string buildServerStartupBanner(const ServerConfig& config);

} // namespace keyrecord
