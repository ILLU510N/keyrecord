#include "platform/capture_backend.h"

#include "key_metadata.h"
#include "platform/macos_keymap.h"
#include "platform/platform_util.h"
#include "platform/virtual_keys.h"

#include <ApplicationServices/ApplicationServices.h>
#import <AppKit/AppKit.h>
#include <dispatch/dispatch.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <mutex>

namespace {

// Darwin IOKit 左右修饰键设备标志位（避免引入额外内核头）。
constexpr CGEventFlags kDeviceLCtrlMask = 0x00000001;
constexpr CGEventFlags kDeviceLShiftMask = 0x00000002;
constexpr CGEventFlags kDeviceRShiftMask = 0x00000004;
constexpr CGEventFlags kDeviceLCmdMask = 0x00000008;
constexpr CGEventFlags kDeviceRCmdMask = 0x00000010;
constexpr CGEventFlags kDeviceLAltMask = 0x00000020;
constexpr CGEventFlags kDeviceRAltMask = 0x00000040;
constexpr CGEventFlags kDeviceRCtrlMask = 0x00002000;
constexpr CGEventFlags kAnyDeviceModMask =
    kDeviceLCtrlMask | kDeviceRCtrlMask |
    kDeviceLShiftMask | kDeviceRShiftMask |
    kDeviceLAltMask | kDeviceRAltMask |
    kDeviceLCmdMask | kDeviceRCmdMask;

std::mutex stopControlMutex;
CFRunLoopRef captureRunLoop = nullptr;
CFRunLoopSourceRef stopSource = nullptr;
CFMachPortRef eventTap = nullptr;
const keyrecord::KeyEventCallback* eventCallback = nullptr;

std::uint8_t extractMacModifiers(CGEventFlags flags) noexcept {
    std::uint8_t mods = 0;
    if ((flags & kCGEventFlagMaskControl) != 0) mods |= keyrecord::kModCtrl;
    if ((flags & kCGEventFlagMaskShift) != 0) mods |= keyrecord::kModShift;
    if ((flags & kCGEventFlagMaskAlternate) != 0) mods |= keyrecord::kModAlt;
    if ((flags & kCGEventFlagMaskCommand) != 0) mods |= keyrecord::kModWin;
    return mods;
}

bool isFlagKeyDown(keyrecord::KeyCode vkCode, CGEventFlags flags) noexcept {
    const bool hasDeviceBits = (flags & kAnyDeviceModMask) != 0;
    switch (vkCode) {
        case keyrecord::vk::LControl:
            return hasDeviceBits
                ? (flags & kDeviceLCtrlMask) != 0
                : (flags & kCGEventFlagMaskControl) != 0;
        case keyrecord::vk::RControl:
            return hasDeviceBits
                ? (flags & kDeviceRCtrlMask) != 0
                : (flags & kCGEventFlagMaskControl) != 0;
        case keyrecord::vk::LShift:
            return hasDeviceBits
                ? (flags & kDeviceLShiftMask) != 0
                : (flags & kCGEventFlagMaskShift) != 0;
        case keyrecord::vk::RShift:
            return hasDeviceBits
                ? (flags & kDeviceRShiftMask) != 0
                : (flags & kCGEventFlagMaskShift) != 0;
        case keyrecord::vk::LMenu:
            return hasDeviceBits
                ? (flags & kDeviceLAltMask) != 0
                : (flags & kCGEventFlagMaskAlternate) != 0;
        case keyrecord::vk::RMenu:
            return hasDeviceBits
                ? (flags & kDeviceRAltMask) != 0
                : (flags & kCGEventFlagMaskAlternate) != 0;
        case keyrecord::vk::LWin:
            return hasDeviceBits
                ? (flags & kDeviceLCmdMask) != 0
                : (flags & kCGEventFlagMaskCommand) != 0;
        case keyrecord::vk::RWin:
            return hasDeviceBits
                ? (flags & kDeviceRCmdMask) != 0
                : (flags & kCGEventFlagMaskCommand) != 0;
        case keyrecord::vk::Capital:
            return (flags & kCGEventFlagMaskAlphaShift) != 0;
        default:
            return false;
    }
}

void triggerAppKitStop() {
    @autoreleasepool {
        [NSApp stop:nil];
        NSEvent* wakeEvent = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                                location:NSMakePoint(0, 0)
                                           modifierFlags:0
                                               timestamp:0
                                            windowNumber:0
                                                 context:nil
                                                 subtype:0
                                                   data1:0
                                                   data2:0];
        if (wakeEvent) {
            [NSApp postEvent:wakeEvent atStart:YES];
        }
    }
}

void stopRunLoopSourceCallback(void*) {
    triggerAppKitStop();
}

CGEventRef captureCallback(
    CGEventTapProxy,
    CGEventType type,
    CGEventRef event,
    void*) {
    if (type == kCGEventTapDisabledByTimeout ||
        type == kCGEventTapDisabledByUserInput) {
        if (eventTap) {
            CGEventTapEnable(eventTap, true);
        }
        return event;
    }

    if (!eventCallback) {
        return event;
    }

    if (type == kCGEventKeyDown || type == kCGEventKeyUp || type == kCGEventFlagsChanged) {
        if (type == kCGEventKeyDown &&
            CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0) {
            return event;
        }

        const auto nativeCode = static_cast<int>(
            CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode));
        const keyrecord::KeyCode vkCode = keyrecord::macVirtualKeyToVk(nativeCode);
        if (vkCode == 0 || vkCode > 255) {
            return event;
        }

        const CGEventFlags flags = CGEventGetFlags(event);
        const std::uint8_t mods = extractMacModifiers(flags);
        bool isDown = false;
        if (type == kCGEventKeyDown) {
            isDown = true;
        } else if (type == kCGEventKeyUp) {
            isDown = false;
        } else {
            isDown = isFlagKeyDown(vkCode, flags);
        }

        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        (*eventCallback)(keyrecord::RawKeyEvent{
            nowMs,
            vkCode,
            isDown,
            true,
            mods,
        });
    }
    return event;
}

} // namespace

namespace keyrecord {

int runCaptureLoop(const KeyEventCallback& callback) {
    if (!CGPreflightListenEventAccess() && !CGRequestListenEventAccess()) {
        debugLog(
            "KeyRecord: Input Monitoring permission is required; enable KeyRecord "
            "in System Settings > Privacy & Security > Input Monitoring\n");
        return 1;
    }

    eventCallback = &callback;
    const CGEventMask eventMask =
        CGEventMaskBit(kCGEventKeyDown) |
        CGEventMaskBit(kCGEventKeyUp) |
        CGEventMaskBit(kCGEventFlagsChanged);
    eventTap = CGEventTapCreate(
        kCGSessionEventTap,
        kCGHeadInsertEventTap,
        kCGEventTapOptionListenOnly,
        eventMask,
        captureCallback,
        nullptr);
    if (!eventTap) {
        debugLog("KeyRecord: failed to create event tap; verify Input Monitoring permission\n");
        eventCallback = nullptr;
        return 1;
    }

    CFRunLoopSourceRef tapSource =
        CFMachPortCreateRunLoopSource(kCFAllocatorDefault, eventTap, 0);
    if (!tapSource) {
        debugLog("KeyRecord: failed to create event-tap run-loop source\n");
        CFRelease(eventTap);
        eventTap = nullptr;
        eventCallback = nullptr;
        return 1;
    }

    CFRunLoopSourceContext stopCtx = {};
    stopCtx.perform = stopRunLoopSourceCallback;
    CFRunLoopSourceRef wakeSource =
        CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &stopCtx);
    if (!wakeSource) {
        debugLog("KeyRecord: failed to create stop run-loop source\n");
        CFRelease(tapSource);
        CFRelease(eventTap);
        eventTap = nullptr;
        eventCallback = nullptr;
        return 1;
    }

    // 使用 GCD 信号源替代 250ms 轮询定时器，后台空闲零唤醒。
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    dispatch_source_t sigIntSource = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_t sigTermSource = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    if (sigIntSource) {
        dispatch_source_set_event_handler(sigIntSource, ^{
            triggerAppKitStop();
        });
        dispatch_resume(sigIntSource);
    }
    if (sigTermSource) {
        dispatch_source_set_event_handler(sigTermSource, ^{
            triggerAppKitStop();
        });
        dispatch_resume(sigTermSource);
    }

    CFRunLoopRef runLoop = CFRunLoopGetCurrent();
    {
        std::lock_guard<std::mutex> lock(stopControlMutex);
        stopSource = wakeSource;
        captureRunLoop = runLoop;
    }
    CFRunLoopAddSource(runLoop, tapSource, kCFRunLoopCommonModes);
    CFRunLoopAddSource(runLoop, wakeSource, kCFRunLoopCommonModes);
    CGEventTapEnable(eventTap, true);

    [NSApp run];

    {
        std::lock_guard<std::mutex> lock(stopControlMutex);
        captureRunLoop = nullptr;
        stopSource = nullptr;
    }
    if (sigTermSource) {
        dispatch_source_cancel(sigTermSource);
    }
    if (sigIntSource) {
        dispatch_source_cancel(sigIntSource);
    }
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);

    CGEventTapEnable(eventTap, false);
    CFRunLoopRemoveSource(runLoop, wakeSource, kCFRunLoopCommonModes);
    CFRunLoopRemoveSource(runLoop, tapSource, kCFRunLoopCommonModes);
    CFRelease(wakeSource);
    CFRelease(tapSource);
    CFRelease(eventTap);
    eventTap = nullptr;
    eventCallback = nullptr;
    return 0;
}

void requestStopCapture() {
    std::lock_guard<std::mutex> lock(stopControlMutex);
    if (stopSource && captureRunLoop) {
        CFRunLoopSourceSignal(stopSource);
        CFRunLoopWakeUp(captureRunLoop);
    }
}

} // namespace keyrecord
