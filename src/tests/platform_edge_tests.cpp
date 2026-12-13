#include "app_config.h"
#include "key_metadata.h"
#include "platform/linux_keymap.h"
#include "platform/macos_keymap.h"
#include "platform/virtual_keys.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

// 编译期跨平台键码归一化与单一键位元数据注册表回归断言。
namespace vk = keyrecord::vk;
using keyrecord::linuxEvdevToVk;
using keyrecord::macVirtualKeyToVk;

static_assert(vk::Back == 0x08 && vk::Tab == 0x09 && vk::Return == 0x0D);
static_assert(vk::Shift == 0x10 && vk::Control == 0x11 && vk::Menu == 0x12);
static_assert(vk::Escape == 0x1B && vk::Space == 0x20);
static_assert(vk::Left == 0x25 && vk::Up == 0x26 && vk::Right == 0x27 && vk::Down == 0x28);
static_assert(vk::Numpad0 == 0x60 && vk::Numpad9 == 0x69 && vk::Divide == 0x6F);
static_assert(vk::F1 == 0x70 && vk::F12 == 0x7B);
static_assert(vk::LShift == 0xA0 && vk::RControl == 0xA3 && vk::RMenu == 0xA5);
static_assert(vk::Oem1 == 0xBA && vk::Oem3 == 0xC0 && vk::Oem7 == 0xDE);

static_assert(linuxEvdevToVk(30) == static_cast<keyrecord::KeyCode>('A'));
static_assert(linuxEvdevToVk(50) == static_cast<keyrecord::KeyCode>('M'));
static_assert(linuxEvdevToVk(16) == static_cast<keyrecord::KeyCode>('Q'));
static_assert(linuxEvdevToVk(2) == static_cast<keyrecord::KeyCode>('1'));
static_assert(linuxEvdevToVk(11) == static_cast<keyrecord::KeyCode>('0'));
static_assert(linuxEvdevToVk(1) == vk::Escape);
static_assert(linuxEvdevToVk(28) == vk::Return && linuxEvdevToVk(96) == vk::Return);
static_assert(linuxEvdevToVk(57) == vk::Space && linuxEvdevToVk(14) == vk::Back);
static_assert(linuxEvdevToVk(41) == vk::Oem3 && linuxEvdevToVk(40) == vk::Oem7);
static_assert(linuxEvdevToVk(42) == vk::LShift && linuxEvdevToVk(54) == vk::RShift);
static_assert(linuxEvdevToVk(29) == vk::LControl && linuxEvdevToVk(97) == vk::RControl);
static_assert(linuxEvdevToVk(59) == vk::F1 && linuxEvdevToVk(88) == vk::F12);
static_assert(linuxEvdevToVk(82) == vk::Numpad0 && linuxEvdevToVk(98) == vk::Divide);
static_assert(linuxEvdevToVk(103) == vk::Up && linuxEvdevToVk(111) == vk::Delete);
static_assert(linuxEvdevToVk(0) == 0 && linuxEvdevToVk(9999) == 0);

static_assert(macVirtualKeyToVk(0x00) == static_cast<keyrecord::KeyCode>('A'));
static_assert(macVirtualKeyToVk(0x06) == static_cast<keyrecord::KeyCode>('Z'));
static_assert(macVirtualKeyToVk(0x0C) == static_cast<keyrecord::KeyCode>('Q'));
static_assert(macVirtualKeyToVk(0x12) == static_cast<keyrecord::KeyCode>('1'));
static_assert(macVirtualKeyToVk(0x1D) == static_cast<keyrecord::KeyCode>('0'));
static_assert(macVirtualKeyToVk(0x35) == vk::Escape);
static_assert(macVirtualKeyToVk(0x24) == vk::Return && macVirtualKeyToVk(0x4C) == vk::Return);
static_assert(macVirtualKeyToVk(0x31) == vk::Space && macVirtualKeyToVk(0x33) == vk::Back);
static_assert(macVirtualKeyToVk(0x75) == vk::Delete);
static_assert(macVirtualKeyToVk(0x32) == vk::Oem3 && macVirtualKeyToVk(0x27) == vk::Oem7);
static_assert(macVirtualKeyToVk(0x38) == vk::LShift && macVirtualKeyToVk(0x3C) == vk::RShift);
static_assert(macVirtualKeyToVk(0x37) == vk::LWin && macVirtualKeyToVk(0x3A) == vk::LMenu);
static_assert(macVirtualKeyToVk(0x7A) == vk::F1 && macVirtualKeyToVk(0x6F) == vk::F12);
static_assert(macVirtualKeyToVk(0x52) == vk::Numpad0 && macVirtualKeyToVk(0x4B) == vk::Divide);
static_assert(macVirtualKeyToVk(0x7E) == vk::Up && macVirtualKeyToVk(0x73) == vk::Home);
static_assert(macVirtualKeyToVk(0x3F) == 0 && macVirtualKeyToVk(0x0A) == 0);

namespace {

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << "\n";
        return false;
    }
    return true;
}

bool expectEqual(std::string_view actual, std::string_view expected, const char* message) {
    if (actual != expected) {
        std::cerr << "FAIL: " << message << "\n  expected: " << expected << "\n  actual:   " << actual << "\n";
        return false;
    }
    return true;
}

std::string normalizeUtf8Path(const std::string& utf8) {
    return keyrecord::pathToUtf8(keyrecord::utf8ToPath(utf8).lexically_normal());
}

class ScopedHomeEnv {
public:
    explicit ScopedHomeEnv(const std::filesystem::path& newHome) {
#ifdef _WIN32
        const wchar_t* prev = _wgetenv(L"USERPROFILE");
        if (prev) {
            oldWide_ = prev;
        }
        _wputenv_s(L"USERPROFILE", newHome.wstring().c_str());
#else
        const char* prev = std::getenv("HOME");
        if (prev) {
            oldNarrow_ = prev;
        }
        const std::string utf8 = keyrecord::pathToUtf8(newHome);
        setenv("HOME", utf8.c_str(), 1);
#endif
    }

    ~ScopedHomeEnv() {
#ifdef _WIN32
        _wputenv_s(L"USERPROFILE", oldWide_ ? oldWide_->c_str() : L"");
#else
        if (oldNarrow_) {
            setenv("HOME", oldNarrow_->c_str(), 1);
        } else {
            unsetenv("HOME");
        }
#endif
    }

private:
#ifdef _WIN32
    std::optional<std::wstring> oldWide_;
#else
    std::optional<std::string> oldNarrow_;
#endif
};

bool testKeyMetadataRegistry() {
    bool ok = true;

    ok = expect(keyrecord::getKeyRegion('A') == keyrecord::KeyRegion::Letters, "A region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion('9') == keyrecord::KeyRegion::Digits, "9 region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(96) == keyrecord::KeyRegion::Numpad, "Numpad0 region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(112) == keyrecord::KeyRegion::Function, "F1 region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(33) == keyrecord::KeyRegion::Navigation, "PageUp region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(46) == keyrecord::KeyRegion::Navigation, "Delete region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(160) == keyrecord::KeyRegion::Modifiers, "LeftShift region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(20) == keyrecord::KeyRegion::Modifiers, "CapsLock region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(13) == keyrecord::KeyRegion::Control, "Enter region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(222) == keyrecord::KeyRegion::Punctuation, "Quote region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(-1) == keyrecord::KeyRegion::Other, "Negative VK region mismatch") && ok;
    ok = expect(keyrecord::getKeyRegion(255) == keyrecord::KeyRegion::Other, "Unmapped VK region mismatch") && ok;

    ok = expect(keyrecord::getKeyHand('Q') == keyrecord::KeyHand::Left, "Q hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand('5') == keyrecord::KeyHand::Left, "5 hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand(117) == keyrecord::KeyHand::Left, "F6 hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand('Y') == keyrecord::KeyHand::Right, "Y hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand(118) == keyrecord::KeyHand::Right, "F7 hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand(98) == keyrecord::KeyHand::Right, "Numpad2 hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand(32) == keyrecord::KeyHand::Both, "Space hand mismatch") && ok;
    ok = expect(keyrecord::getKeyHand(91) == keyrecord::KeyHand::Unknown, "LeftWin hand mismatch") && ok;

    const auto f5Pos = keyrecord::getKeyPosition(116);
    ok = expect(f5Pos.has_value() && std::abs(f5Pos->x - 425.0) < 0.001 && std::abs(f5Pos->y - 45.0) < 0.001,
                "F5 layout coordinates mismatch") && ok;
    const auto tabPos = keyrecord::getKeyPosition(9);
    ok = expect(tabPos.has_value() && std::abs(tabPos->x - 87.5) < 0.001 && std::abs(tabPos->y - 165.0) < 0.001,
                "Tab half-pixel center layout coordinates mismatch") && ok;
    ok = expect(!keyrecord::getKeyPosition(255).has_value(), "Unknown VK must not have layout position") && ok;

    ok = expectEqual(keyrecord::getKeyName(222), "'", "Single-quote key name mismatch") && ok;
    ok = expectEqual(keyrecord::getKeyName(255), "Unknown_255", "Fallback key name mismatch") && ok;
    ok = expectEqual(
             keyrecord::formatComboName(
                 static_cast<std::uint8_t>(keyrecord::kModCtrl | keyrecord::kModShift), 'S'),
             "Ctrl+Shift+S",
             "Multi-modifier combo name format mismatch") && ok;
    ok = expectEqual(
             keyrecord::formatComboName(
                 static_cast<std::uint8_t>(
                     keyrecord::kModCtrl | keyrecord::kModShift | keyrecord::kModAlt | keyrecord::kModWin),
                 vk::Delete),
             "Ctrl+Shift+Alt+Win+Delete",
             "Full modifier order combo format mismatch") && ok;

    return ok;
}

bool testConfigCliAndUnicodePaths() {
    using namespace keyrecord;
    bool ok = true;

    // 1. 纯文本 INI 配置解析边界
    {
        std::string warnings;
        const std::string ini =
            std::string("\xEF\xBB\xBF") +
            "# full-line comment\n"
            "; semicolon comment\n"
            "[SERVER]\n"
            "  Address = 0.0.0.0 \n"
            "  Port = 8088 \n"
            "[STORAGE]\n"
            "db_dir = D:/data/kr\n"
            "db_path = D:/data#1/explicit.db\n";
        const auto parsed = parseConfigText(ini, &warnings);
        ok = expect(warnings.empty(), "Valid INI with BOM should emit no warnings") && ok;
        ok = expect(parsed.address.has_value() && *parsed.address == "0.0.0.0", "INI address mismatch") && ok;
        ok = expect(parsed.port.has_value() && *parsed.port == 8088, "INI port mismatch") && ok;
        ok = expect(parsed.dbPath.has_value() && *parsed.dbPath == "D:/data#1/explicit.db",
                    "db_path must win over db_dir and preserve '#'") && ok;
    }

    {
        std::string warnings;
        const auto bad = parseConfigText(
            "[server]\nport = 70000\nmissing_equals\n= empty_key\n[unclosed\nport = 3001\n",
            &warnings);
        ok = expect(!bad.port.has_value(), "Out-of-range port and unclosed section port must be ignored") && ok;
        ok = expect(!warnings.empty(), "Malformed INI lines must produce warnings") && ok;
    }

    // 2. 含中文字符的临时 HOME / USERPROFILE 目录与命令行优先级
    const auto nowCount = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto unicodeHome = std::filesystem::temp_directory_path() /
        utf8ToPath("kr_cfg_\xE4\xB8\xAD\xE6\x96\x87\xE7\x94\xA8\xE6\x88\xB7_" + std::to_string(nowCount));
    std::filesystem::remove_all(unicodeHome);
    std::filesystem::create_directories(unicodeHome);

    {
        ScopedHomeEnv homeGuard(unicodeHome);

        // 只读 --server <db_path> 与非法参数解析不得在磁盘上提前创建 .config/keyrecord 目录
        {
            std::string cliErr;
            const char* badArgv[] = {"keyrecord", "--invalid"};
            ok = expect(!parseCommandLine(2, badArgv, &cliErr).has_value(),
                        "Invalid CLI flag must fail before touching filesystem") && ok;
            const char* explicitServerArgv[] = {"keyrecord", "--server", "explicit.db"};
            const auto explicitOpt = parseCommandLine(3, explicitServerArgv, &cliErr);
            ok = expect(explicitOpt.has_value() && explicitOpt->mode == RunMode::Server &&
                        explicitOpt->serverConfig.dbPath == "explicit.db",
                        "--server <db_path> must parse cleanly without existing config dir") && ok;
            ok = expect(!std::filesystem::exists(unicodeHome / ".config" / "keyrecord"),
                        "Read-only CLI parsing must not eagerly create config directory") && ok;
        }

        const std::string cfgDir = getConfigDir();
        ok = expect(std::filesystem::is_directory(utf8ToPath(cfgDir)),
                    "UTF-8 config directory must be created on disk") && ok;

        const std::string defaultDb = getDefaultDatabasePath();
        ok = expectEqual(
                 normalizeUtf8Path(defaultDb),
                 normalizeUtf8Path(pathToUtf8(unicodeHome / ".config" / "keyrecord" / "keyrecord.db")),
                 "Default database path under UTF-8 home mismatch") && ok;

        // ensureParentDirectoryExists 边界校验
        {
            std::string dirErr;
            const std::string nestedDb = pathToUtf8(unicodeHome / "nested" / "sub" / "custom.db");
            ok = expect(ensureParentDirectoryExists(nestedDb, &dirErr) && dirErr.empty(),
                        "ensureParentDirectoryExists should create nested UTF-8 directories") && ok;
            ok = expect(ensureParentDirectoryExists("bare_file.db", &dirErr) && dirErr.empty(),
                        "ensureParentDirectoryExists should succeed for bare filename") && ok;

            const auto blockerFile = unicodeHome / "blocker_file";
            {
                std::ofstream out(blockerFile, std::ios::binary);
                out << "x";
            }
            const std::string blockedDb = pathToUtf8(blockerFile / "child" / "keyrecord.db");
            ok = expect(!ensureParentDirectoryExists(blockedDb, &dirErr) && !dirErr.empty(),
                        "ensureParentDirectoryExists must fail when blocked by a regular file") && ok;
        }

        // 无配置文件时的 CLI 解析
        {
            std::string cliErr;
            const char* captureArgv[] = {"keyrecord"};
            const auto captureOpt = parseCommandLine(1, captureArgv, &cliErr);
            ok = expect(captureOpt.has_value() && captureOpt->mode == RunMode::Capture,
                        "Zero arguments should select Capture mode") && ok;
            if (captureOpt) {
                ok = expectEqual(normalizeUtf8Path(captureOpt->serverConfig.dbPath),
                                 normalizeUtf8Path(defaultDb),
                                 "Default capture dbPath mismatch") && ok;
            }
        }

        // 写入 config.ini 后测试：默认 < config.ini < --server [db_path]
        const std::string configuredDir = pathToUtf8(unicodeHome / "\xE6\x95\xB0\xE6\x8D\xAE");
        {
            std::ofstream out(utf8ToPath(getDefaultConfigFilePath()), std::ios::binary);
            out << "[server]\naddress = 192.168.1.20\nport = 9090\n"
                << "[storage]\ndb_dir = " << configuredDir << "\n";
        }

        const std::string expectedConfiguredDb =
            normalizeUtf8Path(pathToUtf8(utf8ToPath(configuredDir) / "keyrecord.db"));
        ok = expectEqual(normalizeUtf8Path(resolveDatabasePath()), expectedConfiguredDb,
                         "resolveDatabasePath must honor UTF-8 db_dir in config.ini") && ok;

        {
            std::string cliErr;
            const char* serverArgv[] = {"keyrecord", "--server"};
            const auto serverOpt = parseCommandLine(2, serverArgv, &cliErr);
            ok = expect(serverOpt.has_value() && serverOpt->mode == RunMode::Server,
                        "--server should select Server mode") && ok;
            if (serverOpt) {
                ok = expectEqual(serverOpt->serverConfig.address, "192.168.1.20",
                                 "--server must inherit address from config.ini") && ok;
                ok = expect(serverOpt->serverConfig.port == 9090,
                            "--server must inherit port from config.ini") && ok;
                ok = expectEqual(normalizeUtf8Path(serverOpt->serverConfig.dbPath), expectedConfiguredDb,
                                 "--server must inherit dbPath from config.ini") && ok;
            }
        }

        {
            std::string cliErr;
            const std::string cliDb = pathToUtf8(unicodeHome / "cli_override.db");
            const char* overrideArgv[] = {"keyrecord", "--server", cliDb.c_str()};
            const auto overrideOpt = parseCommandLine(3, overrideArgv, &cliErr);
            ok = expect(overrideOpt.has_value() && overrideOpt->mode == RunMode::Server,
                        "--server <db_path> should build Server mode options") && ok;
            if (overrideOpt) {
                ok = expectEqual(overrideOpt->serverConfig.dbPath, cliDb,
                                 "CLI db_path must override config.ini") && ok;
                ok = expectEqual(overrideOpt->serverConfig.address, "192.168.1.20",
                                 "CLI db_path override must keep config.ini address") && ok;
                ok = expect(overrideOpt->serverConfig.port == 9090,
                            "CLI db_path override must keep config.ini port") && ok;
            }
        }

        // 非法 CLI 参数拒绝
        {
            std::string cliErr;
            const char* emptyDbArgv[] = {"keyrecord", "--server", ""};
            ok = expect(!parseCommandLine(3, emptyDbArgv, &cliErr).has_value() &&
                        cliErr == "db_path must not be empty",
                        "Empty CLI db_path must be rejected") && ok;

            const char* badFlagArgv[] = {"keyrecord", "--unknown"};
            ok = expect(!parseCommandLine(2, badFlagArgv, &cliErr).has_value() && !cliErr.empty(),
                        "Unknown CLI flag must be rejected") && ok;

            const char* extraArgv[] = {"keyrecord", "--server", "a.db", "extra"};
            ok = expect(!parseCommandLine(4, extraArgv, &cliErr).has_value() && !cliErr.empty(),
                        "Extra CLI positional arguments must be rejected") && ok;
        }
    }

    std::error_code cleanupEc;
    std::filesystem::remove_all(unicodeHome, cleanupEc);

    // 3. 可视化 URL 与启动横幅格式化
    ok = expectEqual(buildVisualizationPageUrl(ConfigFileValues{}), "http://127.0.0.1:3000/",
                     "Default visualization URL mismatch") && ok;
    ConfigFileValues wildV4;
    wildV4.address = "0.0.0.0";
    wildV4.port = 8080;
    ok = expectEqual(buildVisualizationPageUrl(wildV4), "http://127.0.0.1:8080/",
                     "Wildcard IPv4 URL mismatch") && ok;
    ConfigFileValues wildV6;
    wildV6.address = "::";
    wildV6.port = 8081;
    ok = expectEqual(buildVisualizationPageUrl(wildV6), "http://[::1]:8081/",
                     "Wildcard IPv6 URL mismatch") && ok;

    ServerConfig bannerCfg{"127.0.0.1", 3456, "D:/test/keyrecord.db"};
    ok = expectEqual(
             buildServerStartupBanner(bannerCfg),
             "KeyRecord visualization server starting\n"
             "Listen address: http://127.0.0.1:3456\n"
             "Database path: D:/test/keyrecord.db\n",
             "Server startup banner format mismatch") && ok;

    return ok;
}

} // namespace

int main() {
    bool ok = true;
    ok = testKeyMetadataRegistry() && ok;
    ok = testConfigCliAndUnicodePaths() && ok;
    return ok ? 0 : 1;
}
