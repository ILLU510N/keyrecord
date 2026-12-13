#include "server.h"

#include "platform/platform_util.h"

#include <boost/asio/dispatch.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/signal_set.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/http/span_body.hpp>
#include <boost/beast/version.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace keyrecord {
namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

constexpr auto SESSION_IO_TIMEOUT = std::chrono::seconds(15);
constexpr std::uint64_t MAX_REQUEST_BODY_BYTES = 0;
constexpr std::uint32_t MAX_REQUEST_HEADER_BYTES = 16 * 1024;

template <typename Body>
void populateCommonFields(http::response<Body>& out, const HttpResponse& src, bool keepAlive) {
    out.set(http::field::server, BOOST_BEAST_VERSION_STRING);
    if (!src.contentType.empty()) out.set(http::field::content_type, src.contentType);
    out.keep_alive(keepAlive);
    for (const auto& hdr : src.headers) out.set(hdr.name, hdr.value);
}

class SessionRegistry;

class HttpSession : public std::enable_shared_from_this<HttpSession> {
public:
    HttpSession(
        tcp::socket&& socket,
        std::shared_ptr<VisualizationService> service,
        std::shared_ptr<SessionRegistry> registry)
        : stream_(std::move(socket)), service_(std::move(service)), registry_(std::move(registry)) {}

    void start();
    void forceClose();

private:
    template <typename Body>
    void writeResponse(std::shared_ptr<http::response<Body>> msg) {
        stream_.expires_after(SESSION_IO_TIMEOUT);
        const bool closeConn = msg->need_eof();
        http::async_write(
            stream_, *msg,
            [self = shared_from_this(), msg, closeConn](beast::error_code ec, std::size_t) {
                if (ec || closeConn) self->doClose();
                else self->doRead();
            });
    }

    void doRead();
    void onRead(beast::error_code ec, std::size_t);
    void doClose();

    beast::tcp_stream stream_;
    beast::flat_buffer buffer_;
    std::optional<http::request_parser<http::string_body>> parser_;
    std::shared_ptr<VisualizationService> service_;
    std::shared_ptr<SessionRegistry> registry_;
    std::atomic<bool> closed_{false};
};

class SessionRegistry {
public:
    void add(const std::shared_ptr<HttpSession>& session) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            session->forceClose();
            return;
        }
        sessions_.insert(session);
    }

    void remove(HttpSession* rawPtr) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
            if (it->get() == rawPtr) {
                sessions_.erase(it);
                break;
            }
        }
    }

    void closeAll() {
        std::vector<std::shared_ptr<HttpSession>> snapshot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
            snapshot.assign(sessions_.begin(), sessions_.end());
            sessions_.clear();
        }
        for (const auto& s : snapshot) s->forceClose();
    }

private:
    std::mutex mutex_;
    bool stopping_ = false;
    std::unordered_set<std::shared_ptr<HttpSession>> sessions_;
};

void HttpSession::start() {
    registry_->add(shared_from_this());
    net::dispatch(stream_.get_executor(), beast::bind_front_handler(&HttpSession::doRead, shared_from_this()));
}

void HttpSession::forceClose() {
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    net::dispatch(stream_.get_executor(), [self = shared_from_this()] {
        beast::error_code ec;
        self->stream_.socket().shutdown(tcp::socket::shutdown_both, ec);
        self->stream_.close();
    });
}

void HttpSession::doRead() {
    if (closed_.load(std::memory_order_acquire)) return;
    parser_.emplace();
    parser_->body_limit(MAX_REQUEST_BODY_BYTES);
    parser_->header_limit(MAX_REQUEST_HEADER_BYTES);
    stream_.expires_after(SESSION_IO_TIMEOUT);
    http::async_read(stream_, buffer_, *parser_, beast::bind_front_handler(&HttpSession::onRead, shared_from_this()));
}

void HttpSession::onRead(beast::error_code ec, std::size_t) {
    if (ec) {
        doClose();
        return;
    }

    const auto req = parser_->release();
    const auto method = req.method_string();
    const auto target = req.target();
    const auto inm = req[http::field::if_none_match];

    HttpResponse resp = service_->handleRequest(
        std::string_view(method.data(), method.size()),
        std::string_view(target.data(), target.size()),
        std::string_view(inm.data(), inm.size()));

    if (resp.headOnly || resp.status == 204 || resp.status == 304) {
        auto msg = std::make_shared<http::response<http::empty_body>>(
            static_cast<http::status>(resp.status), req.version());
        populateCommonFields(*msg, resp, req.keep_alive());
        if (resp.headOnly && resp.status != 204 && resp.status != 304) {
            msg->content_length(resp.contentLength);
        }
        writeResponse(std::move(msg));
        return;
    }

    if (!resp.staticBody.empty()) {
        auto msg = std::make_shared<http::response<http::span_body<const unsigned char>>>(
            static_cast<http::status>(resp.status), req.version());
        populateCommonFields(*msg, resp, req.keep_alive());
        msg->body() = beast::span<const unsigned char>(resp.staticBody.data(), resp.staticBody.size());
        msg->prepare_payload();
        writeResponse(std::move(msg));
        return;
    }

    auto msg = std::make_shared<http::response<http::string_body>>(
        static_cast<http::status>(resp.status), req.version());
    populateCommonFields(*msg, resp, req.keep_alive());
    msg->body() = std::move(resp.dynamicBody);
    msg->prepare_payload();
    writeResponse(std::move(msg));
}

void HttpSession::doClose() {
    registry_->remove(this);
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    beast::error_code ec;
    stream_.socket().shutdown(tcp::socket::shutdown_send, ec);
    stream_.close();
}

} // namespace

struct AsyncHttpServer::Impl {
    std::unique_ptr<net::io_context> ioContext;
    std::optional<net::executor_work_guard<net::io_context::executor_type>> workGuard;
    std::unique_ptr<tcp::acceptor> acceptor;
    std::shared_ptr<VisualizationService> service;
    std::shared_ptr<SessionRegistry> registry;
    std::vector<std::thread> workers;
    std::atomic<bool> running{false};
    std::atomic<unsigned short> boundPort{0};

    void doAccept() {
        if (!acceptor || !running.load(std::memory_order_acquire)) return;
        acceptor->async_accept(
            net::make_strand(*ioContext),
            [this](beast::error_code ec, tcp::socket socket) {
                if (!running.load(std::memory_order_acquire)) return;
                if (!ec) std::make_shared<HttpSession>(std::move(socket), service, registry)->start();
                if (ec != net::error::operation_aborted) doAccept();
            });
    }
};

AsyncHttpServer::AsyncHttpServer() : impl_(std::make_unique<Impl>()) {}
AsyncHttpServer::~AsyncHttpServer() { stop(); }

bool AsyncHttpServer::start(
    const ServerConfig& config,
    std::shared_ptr<VisualizationService> service,
    std::string* errorMessage,
    std::size_t workerThreads) {
    if (errorMessage) errorMessage->clear();
    if (!service) {
        if (errorMessage) *errorMessage = "visualization service is null";
        return false;
    }
    stop();

    const std::size_t threads = std::max<std::size_t>(1, workerThreads);
    impl_->ioContext = std::make_unique<net::io_context>(static_cast<int>(threads));
    impl_->service = std::move(service);
    impl_->registry = std::make_shared<SessionRegistry>();

    auto failStart = [&](std::string msg) {
        if (errorMessage) *errorMessage = std::move(msg);
        stop();
        return false;
    };

    beast::error_code ec;
    const auto address = net::ip::make_address(config.address, ec);
    if (ec) {
        return failStart("invalid listen address '" + config.address + "': " + ec.message());
    }

    impl_->acceptor = std::make_unique<tcp::acceptor>(*impl_->ioContext);
    const tcp::endpoint endpoint{address, config.port};
    if (impl_->acceptor->open(endpoint.protocol(), ec); ec) {
        return failStart("open socket failed: " + ec.message());
    }
    if (impl_->acceptor->set_option(net::socket_base::reuse_address(true), ec); ec) {
        return failStart("set reuse_address failed: " + ec.message());
    }
    if (impl_->acceptor->bind(endpoint, ec); ec) {
        return failStart("bind " + config.address + ":" + std::to_string(config.port) + " failed: " + ec.message());
    }
    if (impl_->acceptor->listen(net::socket_base::max_listen_connections, ec); ec) {
        return failStart("listen failed: " + ec.message());
    }

    const auto localEp = impl_->acceptor->local_endpoint(ec);
    impl_->boundPort.store(ec ? config.port : localEp.port(), std::memory_order_release);
    impl_->workGuard.emplace(net::make_work_guard(*impl_->ioContext));
    impl_->running.store(true, std::memory_order_release);
    impl_->doAccept();

    impl_->workers.reserve(threads);
    for (std::size_t i = 0; i < threads; ++i) {
        impl_->workers.emplace_back([io = impl_->ioContext.get()] { io->run(); });
    }
    return true;
}

void AsyncHttpServer::stop() {
    if (!impl_) return;
    if (impl_->running.exchange(false, std::memory_order_acq_rel) && impl_->ioContext) {
        if (impl_->acceptor) {
            net::dispatch(impl_->acceptor->get_executor(), [acc = impl_->acceptor.get()] {
                beast::error_code ec;
                acc->close(ec);
            });
        }
        if (impl_->registry) impl_->registry->closeAll();
        impl_->workGuard.reset();
        impl_->ioContext->stop();
    }
    for (auto& t : impl_->workers) {
        if (t.joinable()) t.join();
    }
    impl_->workers.clear();
    impl_->acceptor.reset();
    impl_->registry.reset();
    impl_->service.reset();
    impl_->ioContext.reset();
    impl_->boundPort.store(0, std::memory_order_release);
}

bool AsyncHttpServer::isRunning() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

unsigned short AsyncHttpServer::boundPort() const noexcept {
    return impl_ ? impl_->boundPort.load(std::memory_order_acquire) : 0;
}

namespace {

#ifdef _WIN32
std::atomic<net::io_context*> g_foregroundSignalIo{nullptr};

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        if (auto* io = g_foregroundSignalIo.load(std::memory_order_acquire)) {
            io->stop();
            return TRUE;
        }
    }
    return FALSE;
}
#endif

std::mutex g_inProcessMutex;
std::condition_variable g_inProcessCv;
std::thread g_inProcessManagerThread;
bool g_inProcessThreadStarted = false;
bool g_inProcessStopRequested = false;
bool g_inProcessOpenPending = false;
std::string g_inProcessTargetDbPath;

void inProcessManagerLoop() {
    AsyncHttpServer server;
    ServerConfig runningConfig;

    while (true) {
        std::string targetDb;
        {
            std::unique_lock<std::mutex> lock(g_inProcessMutex);
            g_inProcessCv.wait(lock, [] { return g_inProcessStopRequested || g_inProcessOpenPending; });
            if (g_inProcessStopRequested) break;
            g_inProcessOpenPending = false;
            targetDb = g_inProcessTargetDbPath;
        }

        ServerConfig desired = resolveServerConfig();
        if (!targetDb.empty()) desired.dbPath = targetDb;

        if (!server.isRunning() ||
            runningConfig.address != desired.address ||
            runningConfig.port != desired.port ||
            runningConfig.dbPath != desired.dbPath) {
            server.stop();
            std::string err;
            auto service = VisualizationService::open(desired.dbPath, &err);
            if (!service) {
                showError("Failed to open visualization database: " + err);
                continue;
            }
            if (!server.start(desired, std::shared_ptr<VisualizationService>(std::move(service)), &err)) {
                showError("Failed to start visualization server: " + err);
                continue;
            }
            runningConfig = desired;
        }

        ServerConfig urlCfg = runningConfig;
        urlCfg.port = server.boundPort();
        std::string browserErr;
        if (!openUrlInBrowser(buildVisualizationPageUrl(urlCfg), &browserErr)) {
            showError(browserErr);
        }
    }
    server.stop();
}

} // namespace

int runForegroundServer(const ServerConfig& config) {
    std::string err;
    auto service = VisualizationService::open(config.dbPath, &err);
    if (!service) {
        std::cerr << "Failed to open visualization database: " << err << "\n";
        return 1;
    }

    const unsigned int hw = std::thread::hardware_concurrency();
    AsyncHttpServer server;
    if (!server.start(config, std::shared_ptr<VisualizationService>(std::move(service)), &err,
                      std::clamp<std::size_t>(hw > 0 ? hw : 4, 2, 8))) {
        std::cerr << "Failed to start visualization server: " << err << "\n";
        return 1;
    }

    ServerConfig effective = config;
    effective.port = server.boundPort();
    std::cout << buildServerStartupBanner(effective) << std::flush;

    net::io_context signalIo{1};
    net::signal_set signals(signalIo, SIGINT, SIGTERM);
    signals.async_wait([&signalIo](const beast::error_code&, int) { signalIo.stop(); });
#ifdef _WIN32
    g_foregroundSignalIo.store(&signalIo, std::memory_order_release);
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
#endif
    signalIo.run();
#ifdef _WIN32
    SetConsoleCtrlHandler(consoleCtrlHandler, FALSE);
    g_foregroundSignalIo.store(nullptr, std::memory_order_release);
#endif
    server.stop();
    return 0;
}

void requestOpenVisualizationAsync(const std::string& activeDbPath) {
    {
        std::lock_guard<std::mutex> lock(g_inProcessMutex);
        if (g_inProcessStopRequested) return;
        g_inProcessTargetDbPath = activeDbPath;
        g_inProcessOpenPending = true;
        if (!g_inProcessThreadStarted) {
            g_inProcessThreadStarted = true;
            g_inProcessManagerThread = std::thread(inProcessManagerLoop);
        }
    }
    g_inProcessCv.notify_one();
}

void shutdownInProcessVisualization() {
    std::thread threadToJoin;
    {
        std::lock_guard<std::mutex> lock(g_inProcessMutex);
        if (!g_inProcessThreadStarted) return;
        g_inProcessStopRequested = true;
        g_inProcessOpenPending = false;
        threadToJoin = std::move(g_inProcessManagerThread);
        g_inProcessThreadStarted = false;
    }
    g_inProcessCv.notify_all();
    if (threadToJoin.joinable()) threadToJoin.join();
    std::lock_guard<std::mutex> lock(g_inProcessMutex);
    g_inProcessStopRequested = false;
}

} // namespace keyrecord
