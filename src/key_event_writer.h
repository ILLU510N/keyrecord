#pragma once

#include "app_config.h"
#include "platform/key_code.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace keyrecord {

enum class WriterState {
    Stopped,
    Running,
    Failed,
};

struct RawKeyEvent {
    std::int64_t timestampMs = 0;     // Unix 毫秒时间戳
    KeyCode vkCode = 0;               // 归一化 Windows VK (1..255)
    bool isDown = true;               // true=按下，false=释放
    bool osModsAuthoritative = false; // 系统修饰键快照是否具备权威性
    std::uint8_t osModsSnapshot = 0;  // 1=Ctrl, 2=Shift, 4=Alt, 8=Win
};

using WriterFailureCallback = std::function<void()>;

bool startWriter(
    const std::string& dbPath = getDefaultDatabasePath(),
    WriterFailureCallback failureCallback = {},
    std::string* errorMessage = nullptr);

// 零互斥锁、零动态分配的 SPSC 环形队列入队接口，供全局键盘钩子回调直接调用。
bool enqueueRawKeyEvent(const RawKeyEvent& event) noexcept;

// 便捷重载（默认按下帧），兼容直接传入 time_point 的调用方。
bool enqueueKeyEvent(
    KeyCode vkCode,
    std::chrono::system_clock::time_point eventTime = std::chrono::system_clock::now(),
    bool isDown = true,
    bool osModsAuthoritative = false,
    std::uint8_t osModsSnapshot = 0) noexcept;

void stopWriter();
WriterState getWriterState() noexcept;
std::string getLastWriterError();

// 全局 64 位写入代数计数器：每次事务提交成功后原子递增，供进程内 HTTP ETag 即时演进。
std::uint64_t getWriteEpoch() noexcept;

} // namespace keyrecord
