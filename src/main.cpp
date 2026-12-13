#include "app_config.h"
#include "platform/platform_util.h"
#include "server.h"
#include "tray_app.h"

#include <exception>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

int runKeyrecordWithArgs(int argc, const char* const argv[]) {
    try {
        if (argc > 1) {
            keyrecord::attachParentConsoleIfPresent();
        }

        std::string errorMessage;
        const auto options = keyrecord::parseCommandLine(argc, argv, &errorMessage);
        if (!options) {
            std::cerr << "Argument error: " << errorMessage << "\n";
            keyrecord::debugLog("KeyRecord argument error: " + errorMessage + "\n");
            return 1;
        }

        if (options->mode == keyrecord::RunMode::Server) {
            return keyrecord::runForegroundServer(options->serverConfig);
        }

        return runKeyrecordCaptureApp(options->serverConfig.dbPath);
    } catch (const std::exception& ex) {
        const std::string msg = std::string("Unexpected startup failure: ") + ex.what();
        if (argc > 1) {
            std::cerr << msg << "\n";
        } else {
            keyrecord::showError(msg);
        }
        return 1;
    }
}

} // namespace

#ifdef _WIN32
int WINAPI WinMain(
    _In_ HINSTANCE,
    _In_opt_ HINSTANCE,
    _In_ LPSTR,
    _In_ int) {
    int argc = 0;
    LPWSTR* wideArgv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wideArgv || argc <= 0) {
        const char* fallbackArgv[] = {"keyrecord"};
        return runKeyrecordWithArgs(1, fallbackArgv);
    }

    std::vector<std::string> utf8Storage;
    std::vector<const char*> utf8Ptrs;
    utf8Storage.reserve(static_cast<std::size_t>(argc));
    utf8Ptrs.reserve(static_cast<std::size_t>(argc));

    for (int i = 0; i < argc; ++i) {
        const int needed = WideCharToMultiByte(
            CP_UTF8, 0, wideArgv[i], -1, nullptr, 0, nullptr, nullptr);
        if (needed <= 1) {
            utf8Storage.emplace_back();
        } else {
            std::string arg(static_cast<std::size_t>(needed - 1), '\0');
            WideCharToMultiByte(
                CP_UTF8, 0, wideArgv[i], -1, arg.data(), needed, nullptr, nullptr);
            utf8Storage.push_back(std::move(arg));
        }
    }
    LocalFree(wideArgv);

    for (const auto& arg : utf8Storage) {
        utf8Ptrs.push_back(arg.c_str());
    }
    return runKeyrecordWithArgs(argc, utf8Ptrs.data());
}
#else
int main(int argc, char* argv[]) {
    return runKeyrecordWithArgs(argc, argv);
}
#endif
