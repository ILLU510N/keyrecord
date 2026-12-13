#include "visualization_service.h"

#include "embedded_resources.h"
#include "key_event_writer.h"
#include "key_metadata.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace keyrecord {

namespace {

constexpr std::size_t MAX_API_CACHE_ENTRIES = 128;
constexpr int DEFAULT_KEYS_LIMIT = 20, MAX_KEYS_LIMIT = 100;
constexpr int DEFAULT_COMBOS_LIMIT = 20, MAX_COMBOS_LIMIT = 100;
constexpr int DEFAULT_TIMELINE_LIMIT = 2000, MAX_TIMELINE_LIMIT = 20000;
constexpr int DEFAULT_SPEED_BUCKET = 5, MAX_SPEED_BUCKET = 60;
constexpr int MIN_ALL_DAY = 0, MAX_ALL_DAY = 99991231;

enum StmtIndex : std::size_t {
    kStmtInfo = 0,
    kStmtDailyStats,
    kStmtHourlyStats,
    kStmtHourlyHeatmap,
    kStmtKeyCounts,
    kStmtSpeed,
    kStmtCombos,
    kStmtTimeline,
    kStmtCount,
};

constexpr std::array<const char*, kStmtCount> kPrecompiledSql{
    "SELECT COALESCE(SUM(count), 0), MIN(day), MAX(day), COUNT(DISTINCT vk) FROM daily_key WHERE day BETWEEN 0 AND 99991231",
    "SELECT day, SUM(count) FROM daily_key WHERE day BETWEEN 0 AND 99991231 GROUP BY day ORDER BY day",
    "SELECT hour, count FROM daily_hour WHERE day = ?1 ORDER BY hour",
    "SELECT day, hour, count FROM daily_hour WHERE day BETWEEN ?1 AND ?2",
    "SELECT vk, count FROM daily_key WHERE day BETWEEN ?1 AND ?2",
    "SELECT minute, count FROM daily_minute WHERE day = ?1 ORDER BY minute",
    "SELECT mods, vk, count FROM daily_combo WHERE day BETWEEN ?1 AND ?2",
    "SELECT ts_ms, vk FROM events WHERE day = ?1 ORDER BY id LIMIT ?2",
};

enum class ApiRouteKind {
    Info, DailyStats, HourlyStats, Keys, Heatmap, HourlyHeatmap,
    Timeline, Combos, RegionStats, HandStats, Speed,
};

constexpr StmtIndex stmtIndexForRoute(ApiRouteKind kind) noexcept {
    switch (kind) {
        case ApiRouteKind::Info: return kStmtInfo;
        case ApiRouteKind::DailyStats: return kStmtDailyStats;
        case ApiRouteKind::HourlyStats: return kStmtHourlyStats;
        case ApiRouteKind::HourlyHeatmap: return kStmtHourlyHeatmap;
        case ApiRouteKind::Keys:
        case ApiRouteKind::Heatmap:
        case ApiRouteKind::RegionStats:
        case ApiRouteKind::HandStats: return kStmtKeyCounts;
        case ApiRouteKind::Speed: return kStmtSpeed;
        case ApiRouteKind::Combos: return kStmtCombos;
        case ApiRouteKind::Timeline: return kStmtTimeline;
    }
    return kStmtInfo;
}

struct ParsedTarget {
    std::string path;
    std::vector<std::pair<std::string, std::string>> query;
};

struct ValidatedApiRequest {
    ApiRouteKind kind = ApiRouteKind::Info;
    int startDay = MIN_ALL_DAY;
    int endDay = MAX_ALL_DAY;
    int paramInt = 0;
};

std::uint64_t fnv1a64(std::string_view input) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const unsigned char ch : input) {
        h = (h ^ ch) * 1099511628211ULL;
    }
    return h;
}

std::string buildApiEtag(std::uint64_t writeEpoch, std::int64_t dataVersion, std::string_view target) {
    char buf[80];
    std::snprintf(
        buf, sizeof(buf), "\"v2-%llx-%llx-%llx\"",
        static_cast<unsigned long long>(writeEpoch),
        static_cast<unsigned long long>(dataVersion),
        static_cast<unsigned long long>(fnv1a64(target)));
    return std::string(buf);
}

std::string_view trimView(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

bool ifNoneMatchMatches(std::string_view headerValue, std::string_view currentEtag) noexcept {
    headerValue = trimView(headerValue);
    if (headerValue.empty() || currentEtag.empty()) return false;
    if (headerValue == "*") return true;

    for (std::size_t pos = 0; pos < headerValue.size();) {
        const auto comma = headerValue.find(',', pos);
        std::string_view token = trimView(headerValue.substr(pos, comma - pos));
        if (token.size() >= 2 && (token.substr(0, 2) == "W/" || token.substr(0, 2) == "w/")) {
            token.remove_prefix(2);
        }
        if (token == currentEtag) return true;
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return false;
}

std::string percentDecode(std::string_view value) {
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '+') {
            decoded.push_back(' ');
            continue;
        }
        if (value[i] == '%' && i + 2 < value.size()) {
            int hi = 0, lo = 0;
            const auto hr = std::from_chars(value.data() + i + 1, value.data() + i + 2, hi, 16);
            const auto lr = std::from_chars(value.data() + i + 2, value.data() + i + 3, lo, 16);
            if (hr.ec == std::errc() && lr.ec == std::errc()) {
                decoded.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(value[i]);
    }
    return decoded;
}

ParsedTarget parseTarget(std::string_view target) {
    if (const auto frag = target.find('#'); frag != std::string_view::npos) {
        target = target.substr(0, frag);
    }
    ParsedTarget parsed;
    const auto qPos = target.find('?');
    parsed.path = std::string(target.substr(0, qPos));
    if (parsed.path.empty()) parsed.path = "/";
    if (qPos == std::string_view::npos) return parsed;

    for (std::string_view q = target.substr(qPos + 1); !q.empty();) {
        const auto amp = q.find('&');
        const std::string_view pair = q.substr(0, amp);
        if (!pair.empty()) {
            const auto eq = pair.find('=');
            if (eq == std::string_view::npos) {
                parsed.query.emplace_back(percentDecode(pair), "");
            } else {
                parsed.query.emplace_back(percentDecode(pair.substr(0, eq)), percentDecode(pair.substr(eq + 1)));
            }
        }
        if (amp == std::string_view::npos) break;
        q = q.substr(amp + 1);
    }
    return parsed;
}

std::optional<std::string_view> findQuery(const ParsedTarget& target, std::string_view name) {
    for (const auto& [k, v] : target.query) {
        if (k == name) return std::string_view(v);
    }
    return std::nullopt;
}

bool parseValidDayInt(std::string_view v, int& outDayInt) noexcept {
    if (v.size() != 10 || v[4] != '-' || v[7] != '-') return false;
    auto digits = [&](std::size_t off, std::size_t len) {
        int r = 0;
        for (std::size_t i = 0; i < len; ++i) {
            if (v[off + i] < '0' || v[off + i] > '9') return -1;
            r = r * 10 + (v[off + i] - '0');
        }
        return r;
    };
    const int y = digits(0, 4), m = digits(5, 2), d = digits(8, 2);
    if (y <= 0 || m < 1 || m > 12 || d < 1) return false;
    const bool leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    const int maxDay = (m == 2) ? (leap ? 29 : 28) : ((m == 4 || m == 6 || m == 9 || m == 11) ? 30 : 31);
    if (d > maxDay) return false;
    outDayInt = y * 10000 + m * 100 + d;
    return true;
}

void appendDayString(std::string& out, int dayInt) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "\"%04d-%02d-%02d\"", dayInt / 10000, (dayInt / 100) % 100, dayInt % 100);
    out += buf;
}

constexpr int weekdayFromDayInt(int dayInt) noexcept {
    int y = dayInt / 10000;
    const int m = (dayInt / 100) % 100;
    const int d = dayInt % 100;
    constexpr int kOffsets[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 1 || m > 12) return 0;
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + kOffsets[m - 1] + d) % 7;
}

int parseBoundedInt(const ParsedTarget& target, std::string_view name, int defVal, int maxVal) {
    const auto value = findQuery(target, name);
    if (!value) return defVal;
    int parsed = defVal;
    const auto res = std::from_chars(value->data(), value->data() + value->size(), parsed);
    if (res.ec != std::errc() || res.ptr != value->data() + value->size() || parsed <= 0) return defVal;
    return std::min(parsed, maxVal);
}

void appendJsonString(std::string& out, std::string_view value) {
    out.push_back('"');
    for (const unsigned char ch : value) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char esc[8];
                    std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned int>(ch));
                    out += esc;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
}

void appendKeyNameJson(std::string& out, int vk) {
    const auto& meta = getKeyMetadata(vk);
    if (!meta.name.empty()) appendJsonString(out, meta.name);
    else appendJsonString(out, getKeyName(vk));
}

void appendInt(std::string& out, std::int64_t value) {
    char buf[24];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec == std::errc()) {
        out.append(buf, static_cast<std::size_t>(ptr - buf));
    }
}

void appendCoordNumber(std::string& out, double value) {
    const auto doubled = static_cast<std::int64_t>(value * 2.0 + (value >= 0.0 ? 0.5 : -0.5));
    appendInt(out, doubled / 2);
    if (doubled % 2 != 0) out += ".5";
}

void appendTimelineTimestamp(std::string& out, std::int64_t tsMs) {
    appendInt(out, tsMs / 1000);
    if (const std::int64_t rem = tsMs % 1000; rem > 0) {
        char frac[5];
        std::snprintf(frac, sizeof(frac), ".%03d", static_cast<int>(rem));
        std::string_view sv(frac, 4);
        while (sv.size() > 2 && sv.back() == '0') sv.remove_suffix(1);
        out.append(sv);
    }
}

HttpResponse makeJsonResponse(int status, std::string body, std::vector<HttpHeader> headers = {}) {
    const std::size_t len = body.size();
    return HttpResponse{status, "application/json; charset=utf-8", {}, std::move(body), std::move(headers), false, len};
}

HttpResponse makeBadRequest(const char* msg) {
    return makeJsonResponse(400, std::string("{\"error\":\"") + msg + "\"}");
}

HttpResponse applyHeadFlag(HttpResponse resp, bool isHead) {
    if (isHead) {
        resp.contentLength = resp.bodyView().size();
        resp.staticBody = {};
        resp.dynamicBody.clear();
        resp.headOnly = true;
    }
    return resp;
}

bool validateApiRequest(const ParsedTarget& parsed, ValidatedApiRequest& outReq, std::optional<HttpResponse>& outErr) {
    static const std::pair<std::string_view, ApiRouteKind> kRoutes[] = {
        {"/api/info", ApiRouteKind::Info},
        {"/api/daily-stats", ApiRouteKind::DailyStats},
        {"/api/hourly-stats", ApiRouteKind::HourlyStats},
        {"/api/keys", ApiRouteKind::Keys},
        {"/api/heatmap", ApiRouteKind::Heatmap},
        {"/api/hourly-heatmap", ApiRouteKind::HourlyHeatmap},
        {"/api/timeline", ApiRouteKind::Timeline},
        {"/api/combos", ApiRouteKind::Combos},
        {"/api/region-stats", ApiRouteKind::RegionStats},
        {"/api/hand-stats", ApiRouteKind::HandStats},
        {"/api/speed", ApiRouteKind::Speed},
    };

    bool matched = false;
    for (const auto& [path, kind] : kRoutes) {
        if (parsed.path == path) {
            outReq.kind = kind;
            matched = true;
            break;
        }
    }
    if (!matched) {
        outErr = makeJsonResponse(404, "{\"error\":\"not found\"}");
        return false;
    }

    const auto dateParam = findQuery(parsed, "date");
    const auto startParam = findQuery(parsed, "start");
    const auto endParam = findQuery(parsed, "end");
    if (dateParam && (startParam || endParam)) {
        outErr = makeBadRequest("date cannot be combined with start or end");
        return false;
    }

    auto requireDate = [&]() {
        if (!dateParam) {
            outErr = makeBadRequest("date is required");
            return false;
        }
        int d = 0;
        if (!parseValidDayInt(*dateParam, d)) {
            outErr = makeBadRequest("invalid date format");
            return false;
        }
        outReq.startDay = outReq.endDay = d;
        return true;
    };

    auto optionalRange = [&]() {
        if (startParam.has_value() != endParam.has_value()) {
            outErr = makeBadRequest("start and end must be provided together");
            return false;
        }
        if (!startParam) return true;
        int s = 0, e = 0;
        if (!parseValidDayInt(*startParam, s) || !parseValidDayInt(*endParam, e)) {
            outErr = makeBadRequest("invalid date format");
            return false;
        }
        if (s > e) {
            outErr = makeBadRequest("start date must not be later than end date");
            return false;
        }
        outReq.startDay = s;
        outReq.endDay = e;
        return true;
    };

    auto optionalDateOrRange = [&]() {
        if (!dateParam) return optionalRange();
        int d = 0;
        if (!parseValidDayInt(*dateParam, d)) {
            outErr = makeBadRequest("invalid date format");
            return false;
        }
        outReq.startDay = outReq.endDay = d;
        return true;
    };

    switch (outReq.kind) {
        case ApiRouteKind::Info:
        case ApiRouteKind::DailyStats: return true;
        case ApiRouteKind::HourlyStats: return requireDate();
        case ApiRouteKind::Keys:
            outReq.paramInt = parseBoundedInt(parsed, "limit", DEFAULT_KEYS_LIMIT, MAX_KEYS_LIMIT);
            return optionalRange();
        case ApiRouteKind::Heatmap: return optionalDateOrRange();
        case ApiRouteKind::HourlyHeatmap:
        case ApiRouteKind::RegionStats:
        case ApiRouteKind::HandStats: return optionalRange();
        case ApiRouteKind::Timeline:
            outReq.paramInt = parseBoundedInt(parsed, "limit", DEFAULT_TIMELINE_LIMIT, MAX_TIMELINE_LIMIT);
            return requireDate();
        case ApiRouteKind::Combos:
            outReq.paramInt = parseBoundedInt(parsed, "limit", DEFAULT_COMBOS_LIMIT, MAX_COMBOS_LIMIT);
            return optionalDateOrRange();
        case ApiRouteKind::Speed:
            outReq.paramInt = parseBoundedInt(parsed, "bucket", DEFAULT_SPEED_BUCKET, MAX_SPEED_BUCKET);
            return requireDate();
    }
    return false;
}

bool queryScalarIntRo(sqlite3* db, const char* sql, int& outVal, std::string* errOut = nullptr) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        if (errOut) *errOut = sqlite3_errmsg(db);
        return false;
    }
    const int rc = sqlite3_step(stmt);
    const bool ok = (rc == SQLITE_ROW);
    if (ok) {
        outVal = sqlite3_column_int(stmt, 0);
    } else if (errOut) {
        *errOut = sqlite3_errmsg(db);
    }
    sqlite3_finalize(stmt);
    return ok;
}

bool openReadOnlyHandle(const std::string& dbPath, sqlite3*& outDb, std::string* errorMessage) {
    outDb = nullptr;
    // Prefer READWRITE (without CREATE) + query_only = ON so SQLite can initialize WAL -shm
    // cleanly on macOS when no writer holds the database open; fall back to READONLY for
    // read-only files/directories.
    int openRc = sqlite3_open_v2(dbPath.c_str(), &outDb, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, nullptr);
    if (openRc != SQLITE_OK) {
        if (outDb) {
            sqlite3_close(outDb);
            outDb = nullptr;
        }
        openRc = sqlite3_open_v2(dbPath.c_str(), &outDb, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr);
    }
    if (openRc != SQLITE_OK) {
        if (errorMessage) *errorMessage = outDb ? sqlite3_errmsg(outDb) : "unknown sqlite open error";
        if (outDb) {
            sqlite3_close(outDb);
            outDb = nullptr;
        }
        return false;
    }
    char* err = nullptr;
    if (sqlite3_exec(outDb, "PRAGMA query_only = ON; PRAGMA busy_timeout = 3000;", nullptr, nullptr, &err) != SQLITE_OK) {
        if (errorMessage) *errorMessage = err ? err : sqlite3_errmsg(outDb);
        sqlite3_free(err);
        sqlite3_close(outDb);
        outDb = nullptr;
        return false;
    }
    return true;
}

struct StatementResetGuard {
    sqlite3_stmt* stmt;
    explicit StatementResetGuard(sqlite3_stmt* s) noexcept : stmt(s) {}
    ~StatementResetGuard() {
        if (stmt) {
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
        }
    }
};

} // namespace

struct VisualizationService::PooledConnection {
    sqlite3* db = nullptr;
    std::array<sqlite3_stmt*, kStmtCount> stmts{};

    ~PooledConnection() {
        for (auto*& s : stmts) {
            if (s) {
                sqlite3_finalize(s);
                s = nullptr;
            }
        }
        if (db) {
            sqlite3_close(db);
            db = nullptr;
        }
    }
};

namespace {

std::optional<std::string> executeApiQuery(
    const ValidatedApiRequest& req,
    const std::array<sqlite3_stmt*, kStmtCount>& stmts) {
    sqlite3_stmt* stmt = stmts[stmtIndexForRoute(req.kind)];
    StatementResetGuard guard(stmt);

    switch (req.kind) {
        case ApiRouteKind::Info: {
            if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
            std::string b = "{\"total_keys\":" + std::to_string(sqlite3_column_int64(stmt, 0)) + ",\"first_date\":";
            if (sqlite3_column_type(stmt, 1) == SQLITE_NULL) b += "null";
            else appendDayString(b, sqlite3_column_int(stmt, 1));
            b += ",\"last_date\":";
            if (sqlite3_column_type(stmt, 2) == SQLITE_NULL) b += "null";
            else appendDayString(b, sqlite3_column_int(stmt, 2));
            b += ",\"unique_keys\":" + std::to_string(sqlite3_column_int64(stmt, 3)) + "}";
            return sqlite3_step(stmt) == SQLITE_DONE ? std::optional<std::string>(std::move(b)) : std::nullopt;
        }
        case ApiRouteKind::DailyStats: {
            std::string b;
            b.reserve(4096);
            b.push_back('[');
            int rc = SQLITE_OK;
            for (bool first = true; (rc = sqlite3_step(stmt)) == SQLITE_ROW; first = false) {
                if (!first) b.push_back(',');
                b += "{\"date\":";
                appendDayString(b, sqlite3_column_int(stmt, 0));
                b += ",\"count\":";
                appendInt(b, sqlite3_column_int64(stmt, 1));
                b.push_back('}');
            }
            b.push_back(']');
            return rc == SQLITE_DONE ? std::optional<std::string>(std::move(b)) : std::nullopt;
        }
        case ApiRouteKind::HourlyStats: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK) return std::nullopt;
            std::string b;
            b.reserve(768);
            b.push_back('[');
            int rc = SQLITE_OK;
            for (bool first = true; (rc = sqlite3_step(stmt)) == SQLITE_ROW; first = false) {
                if (!first) b.push_back(',');
                b += "{\"hour\":";
                appendInt(b, sqlite3_column_int(stmt, 0));
                b += ",\"count\":";
                appendInt(b, sqlite3_column_int64(stmt, 1));
                b.push_back('}');
            }
            b.push_back(']');
            return rc == SQLITE_DONE ? std::optional<std::string>(std::move(b)) : std::nullopt;
        }
        case ApiRouteKind::Keys:
        case ApiRouteKind::Heatmap: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK ||
                sqlite3_bind_int(stmt, 2, req.endDay) != SQLITE_OK) return std::nullopt;
            std::array<std::int64_t, 256> counts{};
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const int vk = sqlite3_column_int(stmt, 0);
                if (vk >= 0 && vk < 256) {
                    counts[static_cast<std::size_t>(vk)] += sqlite3_column_int64(stmt, 1);
                }
            }
            if (rc != SQLITE_DONE) return std::nullopt;

            std::vector<std::pair<int, std::int64_t>> ordered;
            ordered.reserve(128);
            for (int vk = 0; vk < 256; ++vk) {
                const std::int64_t total = counts[static_cast<std::size_t>(vk)];
                if (total <= 0) continue;
                if (req.kind == ApiRouteKind::Heatmap && !getKeyMetadata(vk).hasPosition) continue;
                ordered.emplace_back(vk, total);
            }
            std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
                return a.second != b.second ? a.second > b.second : a.first < b.first;
            });
            if (req.kind == ApiRouteKind::Keys && req.paramInt > 0 &&
                static_cast<int>(ordered.size()) > req.paramInt) {
                ordered.resize(static_cast<std::size_t>(req.paramInt));
            }

            std::string b;
            b.reserve(ordered.size() * 64 + 4);
            b.push_back('[');
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                const int vk = ordered[i].first;
                const std::int64_t total = ordered[i].second;
                if (i > 0) b.push_back(',');
                if (req.kind == ApiRouteKind::Keys) {
                    b += "{\"key_name\":";
                    appendKeyNameJson(b, vk);
                    b += ",\"vk_code\":";
                    appendInt(b, vk);
                    b += ",\"count\":";
                    appendInt(b, total);
                    b.push_back('}');
                } else {
                    const auto& meta = getKeyMetadata(vk);
                    b += "{\"vk_code\":";
                    appendInt(b, vk);
                    b += ",\"key_name\":";
                    appendKeyNameJson(b, vk);
                    b += ",\"count\":";
                    appendInt(b, total);
                    b += ",\"x\":";
                    appendCoordNumber(b, meta.centerX);
                    b += ",\"y\":";
                    appendCoordNumber(b, meta.centerY);
                    b.push_back('}');
                }
            }
            b.push_back(']');
            return b;
        }
        case ApiRouteKind::HourlyHeatmap: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK ||
                sqlite3_bind_int(stmt, 2, req.endDay) != SQLITE_OK) return std::nullopt;
            std::array<std::array<std::int64_t, 24>, 7> counts{};
            std::array<std::array<bool, 24>, 7> seen{};
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const int day = sqlite3_column_int(stmt, 0);
                const int hr = sqlite3_column_int(stmt, 1);
                if (hr >= 0 && hr < 24) {
                    const int w = weekdayFromDayInt(day);
                    counts[w][hr] += sqlite3_column_int64(stmt, 2);
                    seen[w][hr] = true;
                }
            }
            if (rc != SQLITE_DONE) return std::nullopt;
            std::string b;
            b.reserve(7 * 24 * 40);
            b.push_back('[');
            bool first = true;
            for (int w = 0; w < 7; ++w) {
                for (int h = 0; h < 24; ++h) {
                    if (!seen[w][h]) continue;
                    if (!first) b.push_back(',');
                    first = false;
                    b += "{\"weekday\":";
                    appendInt(b, w);
                    b += ",\"hour\":";
                    appendInt(b, h);
                    b += ",\"count\":";
                    appendInt(b, counts[w][h]);
                    b.push_back('}');
                }
            }
            b.push_back(']');
            return b;
        }
        case ApiRouteKind::RegionStats:
        case ApiRouteKind::HandStats: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK ||
                sqlite3_bind_int(stmt, 2, req.endDay) != SQLITE_OK) return std::nullopt;
            if (req.kind == ApiRouteKind::RegionStats) {
                std::array<std::int64_t, 9> totals{};
                int rc = SQLITE_OK;
                while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                    totals[static_cast<std::size_t>(getKeyRegion(sqlite3_column_int(stmt, 0)))] +=
                        sqlite3_column_int64(stmt, 1);
                }
                if (rc != SQLITE_DONE) return std::nullopt;
                constexpr std::array<KeyRegion, 9> kOrder{
                    KeyRegion::Letters, KeyRegion::Digits, KeyRegion::Numpad,
                    KeyRegion::Function, KeyRegion::Navigation, KeyRegion::Modifiers,
                    KeyRegion::Control, KeyRegion::Punctuation, KeyRegion::Other};
                std::string b = "[";
                for (std::size_t i = 0; i < kOrder.size(); ++i) {
                    if (i > 0) b.push_back(',');
                    b += "{\"region\":";
                    appendJsonString(b, regionName(kOrder[i]));
                    b += ",\"count\":" + std::to_string(totals[static_cast<std::size_t>(kOrder[i])]) + "}";
                }
                b.push_back(']');
                return b;
            }
            std::array<std::int64_t, 4> totals{};
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                totals[static_cast<std::size_t>(getKeyHand(sqlite3_column_int(stmt, 0)))] +=
                    sqlite3_column_int64(stmt, 1);
            }
            if (rc != SQLITE_DONE) return std::nullopt;
            constexpr std::array<KeyHand, 4> kOrder{KeyHand::Left, KeyHand::Right, KeyHand::Both, KeyHand::Unknown};
            std::string b = "[";
            for (std::size_t i = 0; i < kOrder.size(); ++i) {
                if (i > 0) b.push_back(',');
                b += "{\"hand\":";
                appendJsonString(b, handName(kOrder[i]));
                b += ",\"count\":" + std::to_string(totals[static_cast<std::size_t>(kOrder[i])]) + "}";
            }
            b.push_back(']');
            return b;
        }
        case ApiRouteKind::Speed: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK) return std::nullopt;
            const int bucket = std::max(1, req.paramInt);
            std::string b;
            b.reserve((1440 / bucket + 2) * 32);
            b.push_back('[');
            bool first = true;
            int curBucket = -1;
            std::int64_t curCount = 0;
            int rc = SQLITE_OK;
            auto emitBucket = [&](int bk, std::int64_t cnt) {
                if (!first) b.push_back(',');
                first = false;
                b += "{\"minute\":";
                appendInt(b, bk);
                b += ",\"count\":";
                appendInt(b, cnt);
                b.push_back('}');
            };
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const int bk = (sqlite3_column_int(stmt, 0) / bucket) * bucket;
                const std::int64_t cnt = sqlite3_column_int64(stmt, 1);
                if (bk == curBucket) {
                    curCount += cnt;
                } else {
                    if (curBucket >= 0) emitBucket(curBucket, curCount);
                    curBucket = bk;
                    curCount = cnt;
                }
            }
            if (rc != SQLITE_DONE) return std::nullopt;
            if (curBucket >= 0) emitBucket(curBucket, curCount);
            b.push_back(']');
            return b;
        }
        case ApiRouteKind::Combos: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK ||
                sqlite3_bind_int(stmt, 2, req.endDay) != SQLITE_OK) return std::nullopt;
            std::array<std::int64_t, 4096> counts{};
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
                const int mods = sqlite3_column_int(stmt, 0);
                const int vk = sqlite3_column_int(stmt, 1);
                if (mods > 0 && mods <= 15 && vk >= 0 && vk <= 255) {
                    counts[static_cast<std::size_t>((mods << 8) | vk)] += sqlite3_column_int64(stmt, 2);
                }
            }
            if (rc != SQLITE_DONE) return std::nullopt;
            std::vector<std::pair<std::string, std::int64_t>> ordered;
            for (int mods = 1; mods <= 15; ++mods) {
                for (int vk = 0; vk < 256; ++vk) {
                    if (const auto cnt = counts[static_cast<std::size_t>((mods << 8) | vk)]; cnt > 0) {
                        ordered.emplace_back(formatComboName(static_cast<std::uint8_t>(mods), vk), cnt);
                    }
                }
            }
            std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
                return a.second != b.second ? a.second > b.second : a.first < b.first;
            });
            if (req.paramInt > 0 && static_cast<int>(ordered.size()) > req.paramInt) {
                ordered.resize(static_cast<std::size_t>(req.paramInt));
            }
            std::string b = "[";
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                if (i > 0) b.push_back(',');
                b += "{\"combo\":";
                appendJsonString(b, ordered[i].first);
                b += ",\"count\":" + std::to_string(ordered[i].second) + "}";
            }
            b.push_back(']');
            return b;
        }
        case ApiRouteKind::Timeline: {
            if (sqlite3_bind_int(stmt, 1, req.startDay) != SQLITE_OK ||
                sqlite3_bind_int(stmt, 2, req.paramInt) != SQLITE_OK) return std::nullopt;
            std::string b;
            b.reserve(static_cast<std::size_t>(std::min(req.paramInt, 4096)) * 48);
            b.push_back('[');
            int rc = SQLITE_OK;
            for (bool first = true; (rc = sqlite3_step(stmt)) == SQLITE_ROW; first = false) {
                const int vk = sqlite3_column_int(stmt, 1);
                if (!first) b.push_back(',');
                b += "{\"ts\":";
                appendTimelineTimestamp(b, sqlite3_column_int64(stmt, 0));
                b += ",\"vk_code\":";
                appendInt(b, vk);
                b += ",\"key_name\":";
                appendKeyNameJson(b, vk);
                b.push_back('}');
            }
            b.push_back(']');
            return rc == SQLITE_DONE ? std::optional<std::string>(std::move(b)) : std::nullopt;
        }
    }
    return std::nullopt;
}

} // namespace

VisualizationService::VisualizationService(
    std::string dbPath,
    std::size_t maxPoolSize,
    sqlite3* versionProbeDb,
    sqlite3_stmt* versionProbeStmt,
    std::unique_ptr<PooledConnection> initialConn)
    : dbPath_(std::move(dbPath)),
      maxPoolSize_(std::max<std::size_t>(1, maxPoolSize)),
      versionProbeDb_(versionProbeDb),
      versionProbeStmt_(versionProbeStmt) {
    if (initialConn) {
        totalConnections_ = 1;
        idleConnections_.push_back(std::move(initialConn));
    }
    cachedVersion_ = probeCurrentVersionLocked();
}

VisualizationService::~VisualizationService() {
    if (versionProbeStmt_) sqlite3_finalize(versionProbeStmt_);
    if (versionProbeDb_) sqlite3_close(versionProbeDb_);
}

std::unique_ptr<VisualizationService::PooledConnection> VisualizationService::acquireConnection(
    std::string* errorMessage) const {
    auto createConnection = [&](std::string* errOut) -> std::unique_ptr<PooledConnection> {
        auto conn = std::make_unique<PooledConnection>();
        if (!openReadOnlyHandle(dbPath_, conn->db, errOut)) return nullptr;

        int userVersion = -1;
        std::string pragmaErr;
        if (!queryScalarIntRo(conn->db, "PRAGMA user_version;", userVersion, &pragmaErr)) {
            if (errOut) {
                *errOut = "failed to inspect keyrecord database schema: " + pragmaErr;
            }
            return nullptr;
        }
        if (userVersion != 2) {
            int hasLegacyKeys = 0;
            queryScalarIntRo(conn->db, "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='keys';", hasLegacyKeys);
            if (errOut) {
                *errOut = hasLegacyKeys > 0
                    ? "legacy v1 keyrecord database detected; run scripts/migrate_v1_to_v2.py to upgrade to v2"
                    : "invalid keyrecord database schema: expected user_version = 2 (got " +
                          std::to_string(userVersion) + ")";
            }
            return nullptr;
        }

        for (std::size_t i = 0; i < kPrecompiledSql.size(); ++i) {
            if (sqlite3_prepare_v2(conn->db, kPrecompiledSql[i], -1, &conn->stmts[i], nullptr) != SQLITE_OK) {
                if (errOut) *errOut = "invalid keyrecord database schema: " + std::string(sqlite3_errmsg(conn->db));
                return nullptr;
            }
        }
        return conn;
    };

    std::unique_lock<std::mutex> lock(poolMutex_);
    if (!idleConnections_.empty()) {
        auto conn = std::move(idleConnections_.back());
        idleConnections_.pop_back();
        return conn;
    }
    if (totalConnections_ < maxPoolSize_) {
        ++totalConnections_;
        lock.unlock();
        auto conn = createConnection(errorMessage);
        if (!conn) {
            lock.lock();
            --totalConnections_;
            poolCv_.notify_one();
        }
        return conn;
    }
    poolCv_.wait(lock, [this] { return !idleConnections_.empty(); });
    auto conn = std::move(idleConnections_.back());
    idleConnections_.pop_back();
    return conn;
}

void VisualizationService::releaseConnection(std::unique_ptr<PooledConnection> conn) const {
    if (!conn) return;
    {
        std::lock_guard<std::mutex> lock(poolMutex_);
        idleConnections_.push_back(std::move(conn));
    }
    poolCv_.notify_one();
}

std::unique_ptr<VisualizationService> VisualizationService::open(
    const std::string& dbPath,
    std::string* errorMessage,
    std::size_t maxPoolSize) {
    if (errorMessage) errorMessage->clear();
    sqlite3* probeDb = nullptr;
    if (!openReadOnlyHandle(dbPath, probeDb, errorMessage)) return nullptr;

    sqlite3_stmt* probeStmt = nullptr;
    if (sqlite3_prepare_v2(probeDb, "PRAGMA data_version;", -1, &probeStmt, nullptr) != SQLITE_OK) {
        if (errorMessage) *errorMessage = sqlite3_errmsg(probeDb);
        sqlite3_close(probeDb);
        return nullptr;
    }

    auto service = std::unique_ptr<VisualizationService>(
        new VisualizationService(dbPath, maxPoolSize, probeDb, probeStmt, nullptr));
    auto initialConn = service->acquireConnection(errorMessage);
    if (!initialConn) return nullptr;
    service->releaseConnection(std::move(initialConn));
    return service;
}

VisualizationService::DbVersion VisualizationService::probeCurrentVersionLocked() const {
    std::int64_t dv = 0;
    if (versionProbeStmt_) {
        if (sqlite3_step(versionProbeStmt_) == SQLITE_ROW) dv = sqlite3_column_int64(versionProbeStmt_, 0);
        sqlite3_reset(versionProbeStmt_);
    }
    return DbVersion{getWriteEpoch(), dv};
}

HttpResponse VisualizationService::handleRequest(
    std::string_view method,
    std::string_view target,
    std::string_view ifNoneMatch) const {
    if (method == "OPTIONS") {
        return HttpResponse{204, "application/json; charset=utf-8", {}, {}, {{"Allow", "GET, HEAD, OPTIONS"}}, false, 0};
    }

    const bool isHead = (method == "HEAD");
    if (method != "GET" && !isHead) {
        return makeJsonResponse(405, "{\"error\":\"method not allowed\"}", {{"Allow", "GET, HEAD, OPTIONS"}});
    }

    const ParsedTarget parsed = parseTarget(target);
    if (parsed.path.rfind("/api/", 0) == 0) {
        ValidatedApiRequest validated{};
        std::optional<HttpResponse> validationError;
        if (!validateApiRequest(parsed, validated, validationError)) {
            return applyHeadFlag(std::move(*validationError), isHead);
        }

        const std::string cacheKey(target.substr(0, target.find('#')));
        DbVersion versionAtStart{};
        std::string etag;
        {
            std::lock_guard<std::mutex> lock(cacheMutex_);
            versionAtStart = probeCurrentVersionLocked();
            if (versionAtStart != cachedVersion_) {
                cachedVersion_ = versionAtStart;
                cacheRecency_.clear();
                apiCache_.clear();
            }
            etag = buildApiEtag(versionAtStart.writeEpoch, versionAtStart.dataVersion, cacheKey);
            if (!ifNoneMatch.empty() && ifNoneMatchMatches(ifNoneMatch, etag)) {
                return HttpResponse{
                    304, "application/json; charset=utf-8", {}, {},
                    {{"ETag", etag}, {"Cache-Control", "no-cache"}}, isHead, 0};
            }
            if (const auto it = apiCache_.find(cacheKey); it != apiCache_.end()) {
                cacheRecency_.splice(cacheRecency_.end(), cacheRecency_, it->second.recency);
                return applyHeadFlag(
                    makeJsonResponse(200, it->second.body, {{"ETag", it->second.etag}, {"Cache-Control", "no-cache"}}),
                    isHead);
            }
        }

        auto conn = acquireConnection();
        if (!conn) return applyHeadFlag(makeJsonResponse(500, "{\"error\":\"database query failed\"}"), isHead);
        auto jsonBody = executeApiQuery(validated, conn->stmts);
        if (!jsonBody) {
            std::cerr << "database query failed: " << (conn->db ? sqlite3_errmsg(conn->db) : "null") << "\n";
            releaseConnection(std::move(conn));
            return applyHeadFlag(makeJsonResponse(500, "{\"error\":\"database query failed\"}"), isHead);
        }
        releaseConnection(std::move(conn));

        {
            std::lock_guard<std::mutex> lock(cacheMutex_);
            if (getWriteEpoch() == versionAtStart.writeEpoch && cachedVersion_ == versionAtStart) {
                if (const auto existing = apiCache_.find(cacheKey); existing != apiCache_.end()) {
                    cacheRecency_.erase(existing->second.recency);
                    apiCache_.erase(existing);
                }
                if (apiCache_.size() >= MAX_API_CACHE_ENTRIES) {
                    apiCache_.erase(cacheRecency_.front());
                    cacheRecency_.pop_front();
                }
                cacheRecency_.push_back(cacheKey);
                apiCache_.emplace(cacheKey, CachedApiEntry{*jsonBody, etag, std::prev(cacheRecency_.end())});
            } else {
                const DbVersion versionNow = probeCurrentVersionLocked();
                cachedVersion_ = versionNow;
                cacheRecency_.clear();
                apiCache_.clear();
                etag = buildApiEtag(versionNow.writeEpoch, versionNow.dataVersion, cacheKey);
            }
        }
        return applyHeadFlag(
            makeJsonResponse(200, std::move(*jsonBody), {{"ETag", std::move(etag)}, {"Cache-Control", "no-cache"}}),
            isHead);
    }

    if (const auto resource = findEmbeddedResource(target)) {
        if (!ifNoneMatch.empty() && ifNoneMatchMatches(ifNoneMatch, resource->etag)) {
            return HttpResponse{
                304, std::string(resource->contentType), {}, {},
                {{"ETag", std::string(resource->etag)}, {"Cache-Control", "public, max-age=3600"}},
                isHead, 0};
        }
        return applyHeadFlag(
            HttpResponse{
                200, std::string(resource->contentType), resource->data, {},
                {{"ETag", std::string(resource->etag)}, {"Cache-Control", "public, max-age=3600"}},
                false, resource->data.size()},
            isHead);
    }

    return applyHeadFlag(makeJsonResponse(404, "{\"error\":\"not found\"}"), isHead);
}

std::optional<std::string> VisualizationService::explainQueryPlan(std::string_view target) const {
    const ParsedTarget parsed = parseTarget(target);
    ValidatedApiRequest validated{};
    std::optional<HttpResponse> err;
    if (!validateApiRequest(parsed, validated, err)) return std::nullopt;

    auto conn = acquireConnection();
    if (!conn) return std::nullopt;

    const std::string sql = std::string("EXPLAIN QUERY PLAN ") + kPrecompiledSql[stmtIndexForRoute(validated.kind)];
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(conn->db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        releaseConnection(std::move(conn));
        return std::nullopt;
    }

    const int nParams = sqlite3_bind_parameter_count(stmt);
    if (nParams >= 1) sqlite3_bind_int(stmt, 1, validated.startDay);
    if (nParams >= 2) sqlite3_bind_int(stmt, 2, validated.kind == ApiRouteKind::Timeline ? validated.paramInt : validated.endDay);
    if (nParams >= 3) sqlite3_bind_int(stmt, 3, validated.paramInt);

    std::string plan;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (const unsigned char* detail = sqlite3_column_text(stmt, 3)) {
            if (!plan.empty()) plan.push_back('\n');
            plan += reinterpret_cast<const char*>(detail);
        }
    }
    sqlite3_finalize(stmt);
    releaseConnection(std::move(conn));
    return plan;
}

std::size_t VisualizationService::cachedResponseCount() const {
    std::lock_guard<std::mutex> lock(cacheMutex_);
    return apiCache_.size();
}

} // namespace keyrecord
