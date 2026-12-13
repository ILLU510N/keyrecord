#pragma once

#include <functional>

namespace keyrecord {

using TrayActionCallback = std::function<void()>;
using TrayExitCallback = TrayActionCallback;
using TrayOpenVisualizationCallback = TrayActionCallback;

// 初始化当前平台的常驻入口（Windows 系统托盘与 macOS 状态栏菜单均支持打开可视化页面）。
bool initializeTray(
    TrayExitCallback exitCallback,
    TrayOpenVisualizationCallback openVisualizationCallback);

// 移除托盘资源；允许在未成功初始化时调用。
void shutdownTray();

} // namespace keyrecord
