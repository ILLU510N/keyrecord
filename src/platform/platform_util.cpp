#include "platform/platform_util.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <cstdio>
#include <iostream>
#elif defined(__APPLE__) || defined(__unix__)
#include <cerrno>
#include <cstdio>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
extern char** environ;
#endif

namespace keyrecord {

#ifdef _WIN32
namespace {

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

} // namespace
#endif

bool localTime(std::tm& out, std::time_t value) {
#ifdef _WIN32
    return localtime_s(&out, &value) == 0;
#else
    return localtime_r(&value, &out) != nullptr;
#endif
}

void debugLog(const std::string& message) {
#ifdef _WIN32
    const std::wstring wide = utf8ToWide(message);
    OutputDebugStringW(wide.c_str());
#else
    std::fputs(message.c_str(), stderr);
#endif
}

void showError(const std::string& message) {
#ifdef _WIN32
    const std::wstring wide = utf8ToWide(message);
    MessageBoxW(nullptr, wide.c_str(), L"KeyRecord", MB_OK | MB_ICONERROR);
#else
    std::fputs(("KeyRecord: " + message + "\n").c_str(), stderr);
#endif
}

bool openUrlInBrowser(const std::string& url, std::string* errorMessage) {
    if (errorMessage) {
        errorMessage->clear();
    }
#ifdef _WIN32
    const std::wstring wideUrl = utf8ToWide(url);
    const HINSTANCE result = ShellExecuteW(
        nullptr, L"open", wideUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    const auto code = reinterpret_cast<INT_PTR>(result);
    if (code <= 32) {
        if (errorMessage) {
            *errorMessage = "Failed to launch default browser (ShellExecute code " +
                std::to_string(code) + ")";
        }
        return false;
    }
    return true;
#elif defined(__APPLE__)
    char prog[] = "/usr/bin/open";
    std::string urlCopy = url;
    char* argv[] = {prog, urlCopy.data(), nullptr};
    pid_t pid = 0;
    if (posix_spawn(&pid, "/usr/bin/open", nullptr, nullptr, argv, environ) != 0) {
        if (errorMessage) {
            *errorMessage = "Failed to spawn /usr/bin/open for visualization URL";
        }
        return false;
    }
    std::thread([pid] {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }).detach();
    return true;
#else
    char prog[] = "xdg-open";
    std::string urlCopy = url;
    char* argv[] = {prog, urlCopy.data(), nullptr};
    pid_t pid = 0;
    if (posix_spawnp(&pid, "xdg-open", nullptr, nullptr, argv, environ) != 0) {
        if (errorMessage) {
            *errorMessage = "Failed to spawn xdg-open for visualization URL";
        }
        return false;
    }
    std::thread([pid] {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }).detach();
    return true;
#endif
}

void attachParentConsoleIfPresent() {
#ifdef _WIN32
    const HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    const HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
    const bool hasOut = (hOut != nullptr && hOut != INVALID_HANDLE_VALUE);
    const bool hasErr = (hErr != nullptr && hErr != INVALID_HANDLE_VALUE);
    if (!hasOut || !hasErr) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* stream = nullptr;
            if (!hasOut) {
                freopen_s(&stream, "CONOUT$", "w", stdout);
            }
            if (!hasErr) {
                freopen_s(&stream, "CONOUT$", "w", stderr);
            }
            std::ios::sync_with_stdio(true);
            std::cout.clear();
            std::cerr.clear();
        }
    }
#endif
}

} // namespace keyrecord
