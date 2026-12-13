#include "platform/capture_backend.h"

#include "platform/linux_keymap.h"
#include "platform/platform_util.h"

#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::size_t BITS_PER_LONG = sizeof(unsigned long) * 8;

std::atomic<int> wakeWriteFd{-1};
std::atomic_flag stopRequested = ATOMIC_FLAG_INIT;

struct InputDevice {
    int fd = -1;
    std::string path;
    std::bitset<256> heldVks{};
};

void signalWakePipe() noexcept {
    const int fd = wakeWriteFd.load(std::memory_order_relaxed);
    if (fd >= 0) {
        const char byte = 1;
        const ssize_t ignored = write(fd, &byte, 1);
        (void)ignored;
    }
}

void handleStopSignal(int) {
    stopRequested.test_and_set(std::memory_order_relaxed);
    signalWakePipe();
}

class SignalHandlerGuard {
public:
    bool install() {
        struct sigaction action = {};
        action.sa_handler = handleStopSignal;
        sigemptyset(&action.sa_mask);

        if (sigaction(SIGINT, &action, &oldInterrupt_) != 0) {
            return false;
        }
        interruptInstalled_ = true;
        if (sigaction(SIGTERM, &action, &oldTerminate_) != 0) {
            return false;
        }
        terminateInstalled_ = true;
        return true;
    }

    ~SignalHandlerGuard() {
        if (terminateInstalled_) {
            sigaction(SIGTERM, &oldTerminate_, nullptr);
        }
        if (interruptInstalled_) {
            sigaction(SIGINT, &oldInterrupt_, nullptr);
        }
    }

private:
    struct sigaction oldInterrupt_ = {};
    struct sigaction oldTerminate_ = {};
    bool interruptInstalled_ = false;
    bool terminateInstalled_ = false;
};

template <std::size_t N>
bool isBitSet(int bit, const std::array<unsigned long, N>& bits) {
    const auto index = static_cast<std::size_t>(bit) / BITS_PER_LONG;
    const auto offset = static_cast<std::size_t>(bit) % BITS_PER_LONG;
    return index < bits.size() && (bits[index] & (1UL << offset)) != 0;
}

bool isKeyboardDevice(int fd) {
    std::array<unsigned long, (EV_MAX + BITS_PER_LONG) / BITS_PER_LONG> eventBits = {};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(eventBits)), eventBits.data()) < 0 ||
        !isBitSet(EV_KEY, eventBits)) {
        return false;
    }

    std::array<unsigned long, (KEY_MAX + BITS_PER_LONG) / BITS_PER_LONG> keyBits = {};
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keyBits)), keyBits.data()) < 0) {
        return false;
    }

    return isBitSet(KEY_A, keyBits) &&
           isBitSet(KEY_ENTER, keyBits) &&
           isBitSet(KEY_SPACE, keyBits);
}

void tryOpenDevicePath(const std::string& fullPath, std::vector<InputDevice>& devices) {
    for (const auto& existing : devices) {
        if (existing.fd >= 0 && existing.path == fullPath) {
            return;
        }
    }
    const int fd = open(fullPath.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    if (!isKeyboardDevice(fd)) {
        close(fd);
        return;
    }
    devices.push_back(InputDevice{fd, fullPath, {}});
}

void scanExistingKeyboardDevices(std::vector<InputDevice>& devices) {
    std::vector<std::string> eventPaths;
    std::error_code error;
    std::filesystem::directory_iterator iterator("/dev/input", error);
    std::filesystem::directory_iterator end;
    while (!error && iterator != end) {
        const auto& entry = *iterator;
        const std::string filename = entry.path().filename().string();
        if (filename.starts_with("event")) {
            eventPaths.push_back(entry.path().string());
        }
        iterator.increment(error);
    }
    if (error) {
        keyrecord::debugLog(
            "KeyRecord: failed to enumerate /dev/input: " + error.message() + "\n");
        return;
    }

    std::sort(eventPaths.begin(), eventPaths.end());
    for (const auto& path : eventPaths) {
        tryOpenDevicePath(path, devices);
    }
}

void releaseHeldKeysForDisconnectedDevice(
    const InputDevice& disconnected,
    const std::vector<InputDevice>& allDevices,
    const keyrecord::KeyEventCallback& callback) {
    if (disconnected.heldVks.none()) {
        return;
    }
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    for (std::size_t vk = 1; vk < 256; ++vk) {
        if (!disconnected.heldVks.test(vk)) {
            continue;
        }
        bool stillHeldElsewhere = false;
        for (const auto& other : allDevices) {
            if (other.fd >= 0 && other.heldVks.test(vk)) {
                stillHeldElsewhere = true;
                break;
            }
        }
        if (!stillHeldElsewhere) {
            callback(keyrecord::RawKeyEvent{
                nowMs,
                static_cast<keyrecord::KeyCode>(vk),
                false,
                false,
                0,
            });
        }
    }
}

void closeDevices(std::vector<InputDevice>& devices) {
    for (auto& device : devices) {
        if (device.fd >= 0) {
            close(device.fd);
            device.fd = -1;
        }
    }
}

std::int64_t eventTimestampMs(const input_event& event) noexcept {
#ifdef input_event_sec
    const std::int64_t sec = static_cast<std::int64_t>(event.input_event_sec);
    const std::int64_t usec = static_cast<std::int64_t>(event.input_event_usec);
#else
    const std::int64_t sec = static_cast<std::int64_t>(event.time.tv_sec);
    const std::int64_t usec = static_cast<std::int64_t>(event.time.tv_usec);
#endif
    if (sec <= 0) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    return sec * 1000 + usec / 1000;
}

bool readAvailableEvents(InputDevice& device, const keyrecord::KeyEventCallback& callback) {
    std::array<input_event, 64> events = {};
    while (true) {
        const ssize_t bytesRead = read(device.fd, events.data(), sizeof(events));
        if (bytesRead < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            keyrecord::debugLog(
                "KeyRecord: device disconnected or unreadable (" + device.path + "): " +
                std::strerror(errno) + "\n");
            return false;
        }
        if (bytesRead == 0) {
            return false;
        }
        if (bytesRead % static_cast<ssize_t>(sizeof(input_event)) != 0) {
            return false;
        }

        const auto eventCount = static_cast<std::size_t>(bytesRead) / sizeof(input_event);
        for (std::size_t i = 0; i < eventCount; ++i) {
            const auto& ev = events[i];
            // 过滤 evdev value == 2 自动连发帧，仅处理真实按下（1）与释放（0）。
            if (ev.type != EV_KEY || (ev.value != 0 && ev.value != 1)) {
                continue;
            }
            const keyrecord::KeyCode vkCode = keyrecord::linuxEvdevToVk(ev.code);
            if (vkCode == 0 || vkCode > 255) {
                continue;
            }
            const bool isDown = (ev.value == 1);
            device.heldVks.set(vkCode, isDown);
            callback(keyrecord::RawKeyEvent{
                eventTimestampMs(ev),
                vkCode,
                isDown,
                false,
                0,
            });
        }
    }
}

void drainInotifyEvents(int inotifyFd, std::vector<InputDevice>& devices) {
    alignas(inotify_event) char buffer[4096];
    while (true) {
        const ssize_t len = read(inotifyFd, buffer, sizeof(buffer));
        if (len <= 0) {
            break;
        }
        std::size_t offset = 0;
        while (offset + sizeof(inotify_event) <= static_cast<std::size_t>(len)) {
            const auto* event = reinterpret_cast<const inotify_event*>(buffer + offset);
            const std::size_t step = sizeof(inotify_event) + event->len;
            if (offset + step > static_cast<std::size_t>(len)) {
                break;
            }
            if (event->len > 0 && (event->mask & (IN_CREATE | IN_ATTRIB)) != 0) {
                const std::string_view name(event->name);
                if (name.starts_with("event")) {
                    tryOpenDevicePath(std::string("/dev/input/") + std::string(name), devices);
                }
            }
            offset += step;
        }
    }
}

void drainWakePipe(int fd) {
    char buf[64];
    while (read(fd, buf, sizeof(buf)) > 0) {
    }
}

} // namespace

namespace keyrecord {

int runCaptureLoop(const KeyEventCallback& callback) {
    stopRequested.clear(std::memory_order_relaxed);

    std::error_code dirEc;
    if (!std::filesystem::is_directory("/dev/input", dirEc)) {
        debugLog("KeyRecord: /dev/input directory is unavailable\n");
        return 1;
    }

    int pipeFds[2] = {-1, -1};
    if (pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC) != 0) {
        debugLog("KeyRecord: failed to create wakeup pipe\n");
        return 1;
    }
    wakeWriteFd.store(pipeFds[1], std::memory_order_release);

    const int inotifyFd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int watchWd = -1;
    if (inotifyFd >= 0) {
        watchWd = inotify_add_watch(inotifyFd, "/dev/input", IN_CREATE | IN_ATTRIB);
    }

    std::vector<InputDevice> devices;
    scanExistingKeyboardDevices(devices);
    if (devices.empty()) {
        if (watchWd < 0) {
            debugLog(
                "KeyRecord: no readable keyboard devices found under /dev/input; "
                "check input-group or udev permissions\n");
            if (inotifyFd >= 0) close(inotifyFd);
            wakeWriteFd.store(-1, std::memory_order_release);
            close(pipeFds[0]);
            close(pipeFds[1]);
            return 1;
        }
        debugLog(
            "KeyRecord: no readable keyboard devices currently active; "
            "waiting for /dev/input hotplug events\n");
    }

    SignalHandlerGuard signalHandlers;
    if (!signalHandlers.install()) {
        debugLog("KeyRecord: failed to install signal handlers\n");
        closeDevices(devices);
        if (inotifyFd >= 0) close(inotifyFd);
        wakeWriteFd.store(-1, std::memory_order_release);
        close(pipeFds[0]);
        close(pipeFds[1]);
        return 1;
    }

    // 将 pollfd 数组提升到循环外复用容量，消除周期性堆分配。
    std::vector<pollfd> pollDescriptors;
    pollDescriptors.reserve(16);

    int result = 0;
    while (!stopRequested.test(std::memory_order_relaxed)) {
        pollDescriptors.clear();
        pollDescriptors.push_back({pipeFds[0], POLLIN, 0});
        const bool hasInotify = (inotifyFd >= 0 && watchWd >= 0);
        if (hasInotify) {
            pollDescriptors.push_back({inotifyFd, POLLIN, 0});
        }
        const std::size_t deviceOffset = pollDescriptors.size();
        for (const auto& device : devices) {
            pollDescriptors.push_back({device.fd, POLLIN, 0});
        }

        const int pollResult = poll(
            pollDescriptors.data(),
            static_cast<nfds_t>(pollDescriptors.size()),
            -1);
        if (pollResult < 0) {
            if (errno == EINTR) {
                continue;
            }
            debugLog("KeyRecord: input polling failed: " + std::string(std::strerror(errno)) + "\n");
            result = 1;
            break;
        }

        if ((pollDescriptors[0].revents & POLLIN) != 0) {
            drainWakePipe(pipeFds[0]);
        }
        if (stopRequested.test(std::memory_order_relaxed)) {
            break;
        }

        bool anyDisconnected = false;
        for (std::size_t i = 0; i < devices.size(); ++i) {
            const short revents = pollDescriptors[deviceOffset + i].revents;
            if ((revents & POLLIN) != 0 && !readAvailableEvents(devices[i], callback)) {
                close(devices[i].fd);
                devices[i].fd = -1;
                anyDisconnected = true;
            }
            if ((revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && devices[i].fd >= 0) {
                close(devices[i].fd);
                devices[i].fd = -1;
                anyDisconnected = true;
            }
        }

        if (anyDisconnected) {
            for (const auto& dev : devices) {
                if (dev.fd < 0) {
                    releaseHeldKeysForDisconnectedDevice(dev, devices, callback);
                }
            }
            std::erase_if(devices, [](const InputDevice& dev) { return dev.fd < 0; });
            if (devices.empty() && !hasInotify) {
                debugLog("KeyRecord: all keyboard input devices were disconnected\n");
                result = 1;
                break;
            }
        }

        if (hasInotify && (pollDescriptors[1].revents & POLLIN) != 0) {
            drainInotifyEvents(inotifyFd, devices);
        }
    }

    closeDevices(devices);
    if (inotifyFd >= 0) {
        close(inotifyFd);
    }
    wakeWriteFd.store(-1, std::memory_order_release);
    close(pipeFds[0]);
    close(pipeFds[1]);
    return result;
}

void requestStopCapture() {
    stopRequested.test_and_set(std::memory_order_relaxed);
    signalWakePipe();
}

} // namespace keyrecord
