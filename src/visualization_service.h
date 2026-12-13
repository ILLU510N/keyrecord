#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace keyrecord {

struct HttpHeader {
    std::string name;
    std::string value;
};

struct HttpResponse {
    int status = 200;
    std::string contentType;
    std::span<const unsigned char> staticBody{};
    std::string dynamicBody;
    std::vector<HttpHeader> headers;
    bool headOnly = false;
    std::size_t contentLength = 0;

    std::string_view bodyView() const noexcept {
        if (!staticBody.empty()) {
            return std::string_view(
                reinterpret_cast<const char*>(staticBody.data()),
                staticBody.size());
        }
        return dynamicBody;
    }
};

class VisualizationService {
public:
    static std::unique_ptr<VisualizationService> open(
        const std::string& dbPath,
        std::string* errorMessage = nullptr,
        std::size_t maxPoolSize = 8);

    VisualizationService(const VisualizationService&) = delete;
    VisualizationService& operator=(const VisualizationService&) = delete;
    ~VisualizationService();

    HttpResponse handleRequest(
        std::string_view method,
        std::string_view target,
        std::string_view ifNoneMatch = {}) const;

    // 返回指定 /api/* 请求对应的 SQLite EXPLAIN QUERY PLAN 详情，用于零全表扫描契约验证。
    std::optional<std::string> explainQueryPlan(std::string_view target) const;

    std::size_t cachedResponseCount() const;

private:
    struct PooledConnection;

    struct DbVersion {
        std::uint64_t writeEpoch = 0;
        std::int64_t dataVersion = 0;

        bool operator==(const DbVersion& other) const noexcept {
            return writeEpoch == other.writeEpoch && dataVersion == other.dataVersion;
        }
        bool operator!=(const DbVersion& other) const noexcept {
            return !(*this == other);
        }
    };

    struct CachedApiEntry {
        std::string body;
        std::string etag;
        std::list<std::string>::iterator recency;
    };

    VisualizationService(
        std::string dbPath,
        std::size_t maxPoolSize,
        sqlite3* versionProbeDb,
        sqlite3_stmt* versionProbeStmt,
        std::unique_ptr<PooledConnection> initialConn);

    std::unique_ptr<PooledConnection> acquireConnection(std::string* errorMessage = nullptr) const;
    void releaseConnection(std::unique_ptr<PooledConnection> conn) const;
    DbVersion probeCurrentVersionLocked() const;

    std::string dbPath_;
    std::size_t maxPoolSize_ = 8;

    mutable std::mutex poolMutex_;
    mutable std::condition_variable poolCv_;
    mutable std::size_t totalConnections_ = 0;
    mutable std::vector<std::unique_ptr<PooledConnection>> idleConnections_;

    mutable std::mutex cacheMutex_;
    sqlite3* versionProbeDb_ = nullptr;
    sqlite3_stmt* versionProbeStmt_ = nullptr;
    mutable DbVersion cachedVersion_{};
    mutable std::list<std::string> cacheRecency_;
    mutable std::unordered_map<std::string, CachedApiEntry> apiCache_;
};

} // namespace keyrecord
