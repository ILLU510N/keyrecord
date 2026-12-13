#include "tray_app.h"

#include "app_config.h"
#include "key_event_writer.h"
#include "platform/capture_backend.h"
#include "platform/platform_util.h"
#include "platform/tray.h"
#include "server.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

#ifdef _WIN32
struct SingleInstanceGuard {
    HANDLE mutex = nullptr;
    bool alreadyRunning = false;

    explicit SingleInstanceGuard(const std::string& dbPath) {
        const std::string normalized = keyrecord::pathToUtf8(
            keyrecord::utf8ToPath(dbPath).lexically_normal());
        std::uint64_t hash = 14695981039346656037ULL;
        for (const unsigned char ch : normalized) {
            const unsigned char lowered = (ch >= 'A' && ch <= 'Z')
                ? static_cast<unsigned char>(ch + ('a' - 'A'))
                : ch;
            hash ^= lowered;
            hash *= 1099511628211ULL;
        }
        wchar_t name[64];
        std::swprintf(
            name,
            sizeof(name) / sizeof(name[0]),
            L"Local\\KeyRecord_Capture_%016llx",
            static_cast<unsigned long long>(hash));
        mutex = CreateMutexW(nullptr, FALSE, name);
        if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
            alreadyRunning = true;
        }
    }

    ~SingleInstanceGuard() {
        if (mutex) {
            CloseHandle(mutex);
        }
    }
};
#endif

} // namespace

int runKeyrecordCaptureApp(const std::string& dbPath) {
#ifdef _WIN32
    SingleInstanceGuard instanceGuard(dbPath);
    if (instanceGuard.alreadyRunning) {
        keyrecord::debugLog("KeyRecord: another capture instance is already running\n");
        return 0;
    }
#endif

    std::string writerError;
    if (!keyrecord::startWriter(
            dbPath,
            [] { keyrecord::requestStopCapture(); },
            &writerError)) {
        keyrecord::showError(
            writerError.empty() ? "Failed to initialize database writer" : writerError);
        return 1;
    }

    if (!keyrecord::initializeTray(
            [] { keyrecord::requestStopCapture(); },
            [dbPath] { keyrecord::requestOpenVisualizationAsync(dbPath); })) {
        keyrecord::stopWriter();
        keyrecord::showError("Failed to initialize tray integration");
        return 1;
    }

    const int result = keyrecord::runCaptureLoop([](const keyrecord::RawKeyEvent& event) {
        if (!keyrecord::enqueueRawKeyEvent(event)) {
            keyrecord::requestStopCapture();
        }
    });

    keyrecord::shutdownTray();
    keyrecord::shutdownInProcessVisualization();
    keyrecord::stopWriter();
    return (result != 0 || keyrecord::getWriterState() == keyrecord::WriterState::Failed) ? 1 : 0;
}
