#pragma once

#include "app_config.h"
#include "visualization_service.h"

#include <cstddef>
#include <memory>
#include <string>

namespace keyrecord {

class AsyncHttpServer {
public:
    AsyncHttpServer();
    AsyncHttpServer(const AsyncHttpServer&) = delete;
    AsyncHttpServer& operator=(const AsyncHttpServer&) = delete;
    ~AsyncHttpServer();

    bool start(
        const ServerConfig& config,
        std::shared_ptr<VisualizationService> service,
        std::string* errorMessage = nullptr,
        std::size_t workerThreads = 4);

    void stop();
    bool isRunning() const noexcept;
    unsigned short boundPort() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 前台独立运行模式（keyrecord --server [db_path]），支持 SIGINT / SIGTERM 优雅退出。
int runForegroundServer(const ServerConfig& config);

// 桌面常驻模式下异步按需启动进程内 HTTP 服务并打开默认浏览器（绝不阻塞钩子/UI 线程）。
void requestOpenVisualizationAsync(const std::string& activeDbPath);
void shutdownInProcessVisualization();

} // namespace keyrecord
