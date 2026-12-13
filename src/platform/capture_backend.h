#pragma once

#include "key_event_writer.h"

#include <functional>

namespace keyrecord {

// 采集端平台抽象：各平台后端在原生事件循环中捕获物理按键按下/释放帧并归一化为 Windows VK。
using KeyEventCallback = std::function<void(const RawKeyEvent& event)>;

int runCaptureLoop(const KeyEventCallback& callback);
void requestStopCapture();

} // namespace keyrecord
