#include "app_config.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>

namespace keyrecord {
namespace {

std::optional<std::filesystem::path> tryGetHomeDir() {
#ifdef _WIN32
    const wchar_t* home = _wgetenv(L"USERPROFILE");
    if (!home || home[0] == L'\0') {
        return std::nullopt;
    }
    return std::filesystem::path(home);
#else
    const char* home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return std::nullopt;
    }
    return utf8ToPath(home);
#endif
}

std::filesystem::path getHomeDir() {
    const auto home = tryGetHomeDir();
    if (!home) {
        throw std::runtime_error("Failed to get user home directory");
    }
    return *home;
}

std::filesystem::path getDefaultConfigDirPath() {
    return getHomeDir() / ".config" / "keyrecord";
}

std::string trim(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::string toLower(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::optional<unsigned short> parsePort(const std::string& value) {
    if (value.empty()) {
        return std::nullopt;
    }
    unsigned long parsed = 0;
    for (const char c : value) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        parsed = parsed * 10 + static_cast<unsigned long>(c - '0');
        if (parsed > 65535) {
            return std::nullopt;
        }
    }
    if (parsed == 0) {
        return std::nullopt;
    }
    return static_cast<unsigned short>(parsed);
}

void appendWarning(std::string* warnings, int lineNumber, const std::string& reason) {
    if (warnings) {
        *warnings += "line " + std::to_string(lineNumber) + ": " + reason + "\n";
    }
}

std::string formatVisualizationUrl(std::string address, unsigned short port) {
    if (address == "0.0.0.0") {
        address = "127.0.0.1";
    } else if (address == "::") {
        address = "::1";
    }
    if (address.find(':') != std::string::npos) {
        return "http://[" + address + "]:" + std::to_string(port) + "/";
    }
    return "http://" + address + ":" + std::to_string(port) + "/";
}

} // namespace

std::filesystem::path utf8ToPath(std::string_view utf8) {
    return std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size()));
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::string getConfigDir() {
    const auto configPath = getDefaultConfigDirPath();
    std::error_code error;
    std::filesystem::create_directories(configPath, error);
    std::error_code statError;
    const bool isDirectory = std::filesystem::is_directory(configPath, statError);
    if (error || statError || !isDirectory) {
        throw std::runtime_error(
            "Failed to create config directory '" + pathToUtf8(configPath) +
            "': " + (error ? error.message() :
                      statError ? statError.message() : "path is not a directory"));
    }
    return pathToUtf8(configPath);
}

std::string defaultDatabaseFileName() {
    return "keyrecord.db";
}

std::string getDefaultDatabasePath() {
    return pathToUtf8(getDefaultConfigDirPath() / defaultDatabaseFileName());
}

std::string getDefaultConfigFilePath() {
    return pathToUtf8(getDefaultConfigDirPath() / "config.ini");
}

bool ensureParentDirectoryExists(const std::string& filePath, std::string* errorMessage) {
    if (errorMessage) {
        errorMessage->clear();
    }

    const auto parent = utf8ToPath(filePath).parent_path();
    if (parent.empty()) {
        return true;
    }

    std::error_code createEc;
    std::filesystem::create_directories(parent, createEc);

    std::error_code statEc;
    if (std::filesystem::is_directory(parent, statEc)) {
        return true;
    }

    if (errorMessage) {
        *errorMessage = "failed to create database directory '" + pathToUtf8(parent) + "'";
        if (createEc) {
            *errorMessage += ": " + createEc.message();
        }
    }
    return false;
}

ConfigFileValues parseConfigText(const std::string& text, std::string* warnings) {
    ConfigFileValues values;
    std::string content = text;
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    std::optional<std::string> dbPathRaw;
    std::optional<std::string> dbDirRaw;

    std::istringstream stream(content);
    std::string line;
    std::string section;
    int lineNumber = 0;

    while (std::getline(stream, line)) {
        ++lineNumber;
        const std::string trimmed = trim(line);
        if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';') {
            continue;
        }

        if (trimmed.front() == '[') {
            if (trimmed.back() == ']') {
                section = toLower(trim(trimmed.substr(1, trimmed.size() - 2)));
            } else {
                section.clear();
                appendWarning(warnings, lineNumber, "missing closing ']' in section header, ignored");
            }
            continue;
        }

        const auto equalsPos = trimmed.find('=');
        if (equalsPos == std::string::npos) {
            appendWarning(warnings, lineNumber, "missing '=', ignored");
            continue;
        }

        const std::string key = toLower(trim(trimmed.substr(0, equalsPos)));
        const std::string value = trim(trimmed.substr(equalsPos + 1));
        if (key.empty()) {
            appendWarning(warnings, lineNumber, "empty key, ignored");
            continue;
        }

        if (section == "server" && key == "address") {
            if (!value.empty()) {
                values.address = value;
            }
        } else if (section == "server" && key == "port") {
            if (auto port = parsePort(value)) {
                values.port = *port;
            } else {
                appendWarning(warnings, lineNumber, "invalid port (expected 1..65535), ignored");
            }
        } else if (section == "storage" && key == "db_path") {
            if (!value.empty()) {
                dbPathRaw = value;
            }
        } else if (section == "storage" && key == "db_dir") {
            if (!value.empty()) {
                dbDirRaw = value;
            }
        }
    }

    if (dbPathRaw) {
        values.dbPath = *dbPathRaw;
    } else if (dbDirRaw) {
        values.dbPath = pathToUtf8(utf8ToPath(*dbDirRaw) / defaultDatabaseFileName());
    }

    return values;
}

ConfigFileValues parseConfigFile(const std::string& path, std::string* warnings) {
    if (path.empty()) {
        return {};
    }
    const auto fsPath = utf8ToPath(path);
    std::error_code ec;
    if (!std::filesystem::exists(fsPath, ec) || ec) {
        return {};
    }

    std::ifstream file(fsPath, std::ios::binary);
    if (!file) {
        return {};
    }

    std::ostringstream buffer;
    buffer << file.rdbuf();
    return parseConfigText(buffer.str(), warnings);
}

std::string resolveDatabasePath() {
    const auto values = parseConfigFile(getDefaultConfigFilePath());
    if (values.dbPath) {
        return *values.dbPath;
    }
    return getDefaultDatabasePath();
}

void applyConfigFileValues(ServerConfig& config, const ConfigFileValues& values) {
    if (values.address) {
        config.address = *values.address;
    }
    if (values.port) {
        config.port = *values.port;
    }
    if (values.dbPath) {
        config.dbPath = *values.dbPath;
    }
}

ServerConfig resolveServerConfig() {
    ServerConfig config;
    config.dbPath = getDefaultDatabasePath();
    applyConfigFileValues(config, parseConfigFile(getDefaultConfigFilePath()));
    return config;
}

std::optional<AppLaunchOptions> parseCommandLine(
    int argc,
    const char* const argv[],
    std::string* errorMessage) {
    if (errorMessage) {
        errorMessage->clear();
    }

    AppLaunchOptions options;
    if (argc <= 1) {
        options.mode = RunMode::Capture;
        options.serverConfig = resolveServerConfig();
        return options;
    }

    if (!argv || !argv[1] || std::string_view(argv[1]) != "--server" || argc > 3) {
        if (errorMessage) {
            *errorMessage = "usage: keyrecord [--server [db_path]]";
        }
        return std::nullopt;
    }

    std::optional<std::string> cliDbPath;
    if (argc == 3) {
        if (!argv[2] || argv[2][0] == '\0') {
            if (errorMessage) {
                *errorMessage = "db_path must not be empty";
            }
            return std::nullopt;
        }
        cliDbPath = argv[2];
    }

    options.mode = RunMode::Server;
    if (cliDbPath) {
        if (const auto home = tryGetHomeDir()) {
            const std::string cfgPath = pathToUtf8(*home / ".config" / "keyrecord" / "config.ini");
            applyConfigFileValues(options.serverConfig, parseConfigFile(cfgPath));
        }
        options.serverConfig.dbPath = *cliDbPath;
    } else {
        options.serverConfig = resolveServerConfig();
    }

    return options;
}

std::string buildVisualizationPageUrl(const ConfigFileValues& values) {
    return formatVisualizationUrl(
        values.address.value_or(DEFAULT_SERVER_ADDRESS),
        values.port.value_or(DEFAULT_SERVER_PORT));
}

std::string buildVisualizationPageUrl(const ServerConfig& config) {
    return formatVisualizationUrl(config.address, config.port);
}

std::string buildServerStartupBanner(const ServerConfig& config) {
    std::string banner = "KeyRecord visualization server starting\n";
    banner += "Listen address: http://" + config.address + ":" + std::to_string(config.port) + "\n";
    banner += "Database path: " + config.dbPath + "\n";
    return banner;
}

} // namespace keyrecord
