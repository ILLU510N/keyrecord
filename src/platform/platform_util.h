#pragma once

#include <ctime>
#include <string>

namespace keyrecord {

// 把 time_t 转换为本地时间，屏蔽 localtime_s（MSVC）与 localtime_r（POSIX）差异。
bool localTime(std::tm& out, std::time_t value);

// 调试日志输出：Windows 走 OutputDebugStringW，其它平台写入 stderr。
void debugLog(const std::string& message);

// 向用户显示不可恢复的错误：Windows 使用宽字符消息框，其它平台写入 stderr。
void showError(const std::string& message);

// 调用系统默认浏览器打开指定 URL；失败时返回 false 并写入英文错误说明。
bool openUrlInBrowser(const std::string& url, std::string* errorMessage = nullptr);

// Windows GUI 子系统在进入命令行模式时尝试附着父控制台。
void attachParentConsoleIfPresent();

} // namespace keyrecord
