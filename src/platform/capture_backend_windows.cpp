#include "platform/capture_backend.h"

#include "key_metadata.h"
#include "platform/platform_util.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace {

HHOOK keyboardHook = nullptr;
std::atomic<DWORD> uiThreadId{0};
std::atomic<DWORD> hookThreadId{0};
const keyrecord::KeyEventCallback* eventCallback = nullptr;

std::uint8_t sampleWindowsModifiers(keyrecord::KeyCode currentVk, bool currentIsDown) noexcept {
    bool lCtrl = (GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0;
    bool rCtrl = (GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0;
    bool lShift = (GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0;
    bool rShift = (GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0;
    bool lAlt = (GetAsyncKeyState(VK_LMENU) & 0x8000) != 0;
    bool rAlt = (GetAsyncKeyState(VK_RMENU) & 0x8000) != 0;
    bool lWin = (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0;
    bool rWin = (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;

    // WH_KEYBOARD_LL 在内核更新当前键的异步状态前触发，需叠加当前帧自身的按下/释放跃迁。
    switch (currentVk) {
        case VK_LCONTROL: lCtrl = currentIsDown; break;
        case VK_RCONTROL: rCtrl = currentIsDown; break;
        case VK_CONTROL:
            if (currentIsDown) lCtrl = true;
            else lCtrl = rCtrl = false;
            break;
        case VK_LSHIFT: lShift = currentIsDown; break;
        case VK_RSHIFT: rShift = currentIsDown; break;
        case VK_SHIFT:
            if (currentIsDown) lShift = true;
            else lShift = rShift = false;
            break;
        case VK_LMENU: lAlt = currentIsDown; break;
        case VK_RMENU: rAlt = currentIsDown; break;
        case VK_MENU:
            if (currentIsDown) lAlt = true;
            else lAlt = rAlt = false;
            break;
        case VK_LWIN: lWin = currentIsDown; break;
        case VK_RWIN: rWin = currentIsDown; break;
        default: break;
    }

    std::uint8_t mods = 0;
    if (lCtrl || rCtrl) mods |= keyrecord::kModCtrl;
    if (lShift || rShift) mods |= keyrecord::kModShift;
    if (lAlt || rAlt) mods |= keyrecord::kModAlt;
    if (lWin || rWin) mods |= keyrecord::kModWin;
    return mods;
}

LRESULT CALLBACK keyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && eventCallback) {
        const auto* event = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const auto vk = static_cast<keyrecord::KeyCode>(event->vkCode);
        if (vk > 0 && vk <= 255) {
            const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP ||
                               (event->flags & LLKHF_UP) != 0);
            const bool isDown = !isUp;
            const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const std::uint8_t mods = sampleWindowsModifiers(vk, isDown);

            (*eventCallback)(keyrecord::RawKeyEvent{
                nowMs,
                vk,
                isDown,
                true,
                mods,
            });
        }
    }
    return CallNextHookEx(keyboardHook, code, wParam, lParam);
}

} // namespace

namespace keyrecord {

int runCaptureLoop(const KeyEventCallback& callback) {
    uiThreadId.store(GetCurrentThreadId(), std::memory_order_release);
    eventCallback = &callback;

    std::mutex startupMutex;
    std::condition_variable startupCv;
    bool hookReady = false;
    bool hookInstalled = false;
    int hookExitCode = 0;

    // 独立低级键盘钩子线程：与系统托盘菜单/弹窗线程彻底解耦，防止 UI 消息阻塞引发钩子超时摘除。
    std::thread hookThread([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        MSG initMsg = {};
        PeekMessageW(&initMsg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
        hookThreadId.store(GetCurrentThreadId(), std::memory_order_release);

        keyboardHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardProc, nullptr, 0);
        {
            std::lock_guard<std::mutex> lock(startupMutex);
            hookReady = true;
            hookInstalled = (keyboardHook != nullptr);
        }
        startupCv.notify_one();

        if (!keyboardHook) {
            hookThreadId.store(0, std::memory_order_release);
            return;
        }

        MSG msg = {};
        while (true) {
            const int ret = GetMessageW(&msg, nullptr, 0, 0);
            if (ret == 0) {
                break;
            }
            if (ret == -1) {
                hookExitCode = 1;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        UnhookWindowsHookEx(keyboardHook);
        keyboardHook = nullptr;
        hookThreadId.store(0, std::memory_order_release);
    });

    {
        std::unique_lock<std::mutex> lock(startupMutex);
        startupCv.wait(lock, [&] { return hookReady; });
    }

    if (!hookInstalled) {
        if (hookThread.joinable()) {
            hookThread.join();
        }
        debugLog("KeyRecord: failed to set keyboard hook\n");
        showError("Failed to set keyboard hook");
        eventCallback = nullptr;
        uiThreadId.store(0, std::memory_order_release);
        return 1;
    }

    int uiResult = 0;
    MSG message = {};
    while (true) {
        const int getMessageResult = GetMessageW(&message, nullptr, 0, 0);
        if (getMessageResult == 0) {
            break;
        }
        if (getMessageResult == -1) {
            debugLog("KeyRecord: Windows message loop failed\n");
            uiResult = 1;
            break;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    if (const DWORD hTid = hookThreadId.load(std::memory_order_acquire); hTid != 0) {
        PostThreadMessageW(hTid, WM_QUIT, 0, 0);
    }
    if (hookThread.joinable()) {
        hookThread.join();
    }

    eventCallback = nullptr;
    uiThreadId.store(0, std::memory_order_release);
    return (uiResult != 0 || hookExitCode != 0) ? 1 : 0;
}

void requestStopCapture() {
    if (const DWORD hTid = hookThreadId.load(std::memory_order_acquire); hTid != 0) {
        PostThreadMessageW(hTid, WM_QUIT, 0, 0);
    }
    if (const DWORD uTid = uiThreadId.load(std::memory_order_acquire); uTid != 0) {
        PostThreadMessageW(uTid, WM_QUIT, 0, 0);
    }
}

} // namespace keyrecord
