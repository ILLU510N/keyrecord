#include "app_config.h"
#include "key_metadata.h"
#include "platform/platform_util.h"
#include "platform/virtual_keys.h"
#include "visualization_service.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

bool expect(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << "\n";
        return false;
    }
    return true;
}

bool expectEqual(std::string_view actual, std::string_view expected, const char* message) {
    if (actual != expected) {
        std::cerr << "FAIL: " << message << "\n  expected: " << expected << "\n  actual:   " << actual << "\n";
        return false;
    }
    return true;
}

bool expectContains(std::string_view text, std::string_view needle, const char* message) {
    if (text.find(needle) == std::string_view::npos) {
        std::cerr << "FAIL: " << message << " (missing '" << needle << "' in '" << text << "')\n";
        return false;
    }
    return true;
}

bool expectNotContains(std::string_view text, std::string_view needle, const char* message) {
    if (text.find(needle) != std::string_view::npos) {
        std::cerr << "FAIL: " << message << " (unexpected '" << needle << "' in '" << text << "')\n";
        return false;
    }
    return true;
}

std::time_t makeLocalSec(int year, int month, int day, int hour, int minute, int second) {
    std::tm tmValue = {};
    tmValue.tm_year = year - 1900;
    tmValue.tm_mon = month - 1;
    tmValue.tm_mday = day;
    tmValue.tm_hour = hour;
    tmValue.tm_min = minute;
    tmValue.tm_sec = second;
    tmValue.tm_isdst = -1;
    return std::mktime(&tmValue);
}

bool execSql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::cerr << "SQL failed: " << (err ? err : sqlite3_errmsg(db)) << "\n";
        sqlite3_free(err);
        return false;
    }
    return true;
}

// 旧版 v1 查询模型（用于同数据集、同硬件环境下实测对比延迟提升倍数）：
// 每次请求探测两次 sqlite_master、不复用预编译语句、在 keys 原始表上执行扫描。
bool legacyProbeTables(sqlite3* db) {
    for (const char* table : {"daily_key_stats", "daily_hour_stats"}) {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(
                db,
                "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ? LIMIT 1",
                -1,
                &stmt,
                nullptr) != SQLITE_OK) {
            return false;
        }
        sqlite3_bind_text(stmt, 1, table, -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    return true;
}

std::string legacyQueryCombos(sqlite3* db, const char* startDate, const char* endDate, int limit) {
    legacyProbeTables(db);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT timestamp, vk_code, key_name FROM keys WHERE date BETWEEN ? AND ? ORDER BY id";
    sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, startDate, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, endDate, -1, SQLITE_TRANSIENT);

    std::unordered_map<std::string, std::int64_t> comboCounts;
    bool haveMod = false;
    std::string_view modName;
    std::int64_t modTs = 0;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const std::int64_t ts = sqlite3_column_int64(stmt, 0);
        const int vk = sqlite3_column_int(stmt, 1);
        if (keyrecord::isModifierKey(vk)) {
            const auto mask = keyrecord::getModifierMask(vk);
            if (mask == keyrecord::kModCtrl) modName = "Ctrl";
            else if (mask == keyrecord::kModShift) modName = "Shift";
            else if (mask == keyrecord::kModAlt) modName = "Alt";
            else modName = "Win";
            haveMod = true;
            modTs = ts;
            continue;
        }
        if (!haveMod) continue;
        const std::int64_t elapsed = ts - modTs;
        if (elapsed < 0 || elapsed > 1) {
            haveMod = false;
            continue;
        }
        const unsigned char* txt = sqlite3_column_text(stmt, 2);
        std::string combo(modName);
        combo.push_back('+');
        if (txt) combo += reinterpret_cast<const char*>(txt);
        ++comboCounts[combo];
    }
    sqlite3_finalize(stmt);

    std::vector<std::pair<std::string, std::int64_t>> ordered(comboCounts.begin(), comboCounts.end());
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    if (static_cast<int>(ordered.size()) > limit) {
        ordered.resize(static_cast<std::size_t>(limit));
    }
    std::string out = "[";
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += "{\"combo\":\"" + ordered[i].first + "\",\"count\":" + std::to_string(ordered[i].second) + "}";
    }
    out.push_back(']');
    return out;
}

std::string legacyQuerySpeed(sqlite3* db, const char* dateStr, int bucket) {
    legacyProbeTables(db);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT ((hour * 60 + CAST(strftime('%M', timestamp, 'unixepoch', 'localtime') AS INTEGER)) / ?) * ? AS bucket, "
        "COUNT(*) AS count FROM keys WHERE date = ? GROUP BY bucket ORDER BY bucket";
    sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    sqlite3_bind_int(stmt, 1, bucket);
    sqlite3_bind_int(stmt, 2, bucket);
    sqlite3_bind_text(stmt, 3, dateStr, -1, SQLITE_TRANSIENT);

    std::string out = "[";
    bool first = true;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (!first) out.push_back(',');
        first = false;
        out += "{\"minute\":" + std::to_string(sqlite3_column_int(stmt, 0)) +
               ",\"count\":" + std::to_string(sqlite3_column_int64(stmt, 1)) + "}";
    }
    out.push_back(']');
    sqlite3_finalize(stmt);
    return out;
}

std::string legacyQueryHeatmapFullScan(sqlite3* db, const char* startDate, const char* endDate) {
    legacyProbeTables(db);
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        "SELECT vk_code, key_name, COUNT(*) AS count FROM keys "
        "WHERE date BETWEEN ? AND ? GROUP BY vk_code, key_name ORDER BY count DESC";
    sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    sqlite3_bind_text(stmt, 1, startDate, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, endDate, -1, SQLITE_TRANSIENT);

    std::string out = "[";
    bool first = true;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const int vk = sqlite3_column_int(stmt, 0);
        const auto pos = keyrecord::getKeyPosition(vk);
        if (!pos) continue;
        if (!first) out.push_back(',');
        first = false;
        const unsigned char* txt = sqlite3_column_text(stmt, 1);
        out += "{\"vk_code\":" + std::to_string(vk) + ",\"key_name\":\"" +
               (txt ? reinterpret_cast<const char*>(txt) : "") +
               "\",\"count\":" + std::to_string(sqlite3_column_int64(stmt, 2)) + "}";
    }
    out.push_back(']');
    sqlite3_finalize(stmt);
    return out;
}

bool testQueryPlansAnd100xBenchmark(const std::filesystem::path& tempDir) {
    using namespace keyrecord;
    bool ok = true;

    const auto v1Path = tempDir / "bench_legacy_v1.db";
    const auto v2Path = tempDir / "bench_compact_v2.db";
    const std::string v1Utf8 = pathToUtf8(v1Path);
    const std::string v2Utf8 = pathToUtf8(v2Path);

    sqlite3* v1Db = nullptr;
    sqlite3* v2Db = nullptr;
    if (sqlite3_open(v1Utf8.c_str(), &v1Db) != SQLITE_OK ||
        sqlite3_open(v2Utf8.c_str(), &v2Db) != SQLITE_OK) {
        if (v1Db) sqlite3_close(v1Db);
        if (v2Db) sqlite3_close(v2Db);
        return expect(false, "Failed to open benchmark databases");
    }

    // 合成数据写入阶段关闭同步刷盘，加速测试夹具生成；生成完毕后切回 WAL 实测查询。
    execSql(v1Db, "PRAGMA journal_mode = MEMORY; PRAGMA synchronous = OFF;");
    execSql(v2Db, "PRAGMA journal_mode = MEMORY; PRAGMA synchronous = OFF;");

    execSql(v1Db,
            "CREATE TABLE keys("
            "id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "timestamp INTEGER, date TEXT, hour INTEGER, vk_code INTEGER, key_name TEXT);");
    execSql(v2Db,
            "CREATE TABLE events (id INTEGER PRIMARY KEY, day INTEGER NOT NULL, ts_ms INTEGER NOT NULL, vk INTEGER NOT NULL);"
            "CREATE TABLE daily_key (day INTEGER NOT NULL, vk INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, vk)) WITHOUT ROWID;"
            "CREATE TABLE daily_hour (day INTEGER NOT NULL, hour INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, hour)) WITHOUT ROWID;"
            "CREATE TABLE daily_minute (day INTEGER NOT NULL, minute INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, minute)) WITHOUT ROWID;"
            "CREATE TABLE daily_combo (day INTEGER NOT NULL, mods INTEGER NOT NULL, vk INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, mods, vk)) WITHOUT ROWID;");

    constexpr std::array<int, 24> kSampleVks{
        'A', 'S', 'D', 'F', 'J', 'K', 'L', 'E', 'R', 'T', 'I', 'O',
        'N', 'C', 'V', '1', '2', 32, 13, 8, 9, 116, 36, 39};

    sqlite3_stmt* v1Ins = nullptr;
    sqlite3_stmt* v2EvIns = nullptr;
    sqlite3_stmt* v2KeyUp = nullptr;
    sqlite3_stmt* v2HourUp = nullptr;
    sqlite3_stmt* v2MinUp = nullptr;
    sqlite3_stmt* v2ComboUp = nullptr;

    sqlite3_prepare_v2(v1Db, "INSERT INTO keys(timestamp,date,hour,vk_code,key_name) VALUES(?,?,?,?,?)", -1, &v1Ins, nullptr);
    sqlite3_prepare_v2(v2Db, "INSERT INTO events(day,ts_ms,vk) VALUES(?,?,?)", -1, &v2EvIns, nullptr);
    sqlite3_prepare_v2(v2Db, "INSERT INTO daily_key(day,vk,count) VALUES(?,?,?) ON CONFLICT(day,vk) DO UPDATE SET count=count+excluded.count", -1, &v2KeyUp, nullptr);
    sqlite3_prepare_v2(v2Db, "INSERT INTO daily_hour(day,hour,count) VALUES(?,?,?) ON CONFLICT(day,hour) DO UPDATE SET count=count+excluded.count", -1, &v2HourUp, nullptr);
    sqlite3_prepare_v2(v2Db, "INSERT INTO daily_minute(day,minute,count) VALUES(?,?,?) ON CONFLICT(day,minute) DO UPDATE SET count=count+excluded.count", -1, &v2MinUp, nullptr);
    sqlite3_prepare_v2(v2Db, "INSERT INTO daily_combo(day,mods,vk,count) VALUES(?,?,?,?) ON CONFLICT(day,mods,vk) DO UPDATE SET count=count+excluded.count", -1, &v2ComboUp, nullptr);

    execSql(v1Db, "BEGIN;");
    execSql(v2Db, "BEGIN;");

    // 跨多月高基数真实日活强度合成数据集（150 天 × 日均 5,800 次击键，其中 2026-05-15 为 65,000 次高强度编码日，总计近百万条记录）。
    const std::time_t baseEpoch = makeLocalSec(2026, 1, 1, 0, 0, 0);
    for (int dayIdx = 0; dayIdx < 150; ++dayIdx) {
        const std::time_t dayStart = baseEpoch + static_cast<std::time_t>(dayIdx) * 86400;
        std::tm dayTm = {};
        localTime(dayTm, dayStart);

        const int year = dayTm.tm_year + 1900;
        const int month = dayTm.tm_mon + 1;
        const int mday = dayTm.tm_mday;
        const int dayInt = year * 10000 + month * 100 + mday;
        char dateStr[16];
        std::snprintf(dateStr, sizeof(dateStr), "%04d-%02d-%02d", year, month, mday);

        const bool isFocusBusyDay = (dayInt == 20260515);
        const int eventsToday = isFocusBusyDay ? 65000 : 5800;

        std::array<int, 256> dayKeyTotals{};
        std::array<int, 24> dayHourTotals{};
        std::array<int, 1440> dayMinTotals{};
        int ctrlCCount = 0;
        int ctrlShiftSCount = 0;

        for (int e = 0; e < eventsToday; ++e) {
            const int minuteOfDay = (e * 7 + dayIdx * 3) % 1440;
            const int hour = minuteOfDay / 60;
            const std::int64_t tsSec = static_cast<std::int64_t>(dayStart) + minuteOfDay * 60 + (e % 60);
            int vk = kSampleVks[static_cast<std::size_t>((e + dayIdx) % kSampleVks.size())];

            if (e % 50 == 0) {
                vk = vk::LControl;
            } else if (e % 50 == 1) {
                vk = 'C';
                ++ctrlCCount;
            } else if (e % 125 == 2) {
                vk = 'S';
                ++ctrlShiftSCount;
            }

            const std::string_view kName = getKeyMetadata(vk).name;

            sqlite3_reset(v1Ins);
            sqlite3_bind_int64(v1Ins, 1, tsSec);
            sqlite3_bind_text(v1Ins, 2, dateStr, 10, SQLITE_STATIC);
            sqlite3_bind_int(v1Ins, 3, hour);
            sqlite3_bind_int(v1Ins, 4, vk);
            sqlite3_bind_text(v1Ins, 5, kName.data(), static_cast<int>(kName.size()), SQLITE_STATIC);
            sqlite3_step(v1Ins);

            sqlite3_reset(v2EvIns);
            sqlite3_bind_int(v2EvIns, 1, dayInt);
            sqlite3_bind_int64(v2EvIns, 2, tsSec * 1000);
            sqlite3_bind_int(v2EvIns, 3, vk);
            sqlite3_step(v2EvIns);

            ++dayKeyTotals[static_cast<std::size_t>(vk)];
            ++dayHourTotals[static_cast<std::size_t>(hour)];
            ++dayMinTotals[static_cast<std::size_t>(minuteOfDay)];
        }

        for (int vk = 0; vk < 256; ++vk) {
            if (dayKeyTotals[static_cast<std::size_t>(vk)] > 0) {
                sqlite3_reset(v2KeyUp);
                sqlite3_bind_int(v2KeyUp, 1, dayInt);
                sqlite3_bind_int(v2KeyUp, 2, vk);
                sqlite3_bind_int(v2KeyUp, 3, dayKeyTotals[static_cast<std::size_t>(vk)]);
                sqlite3_step(v2KeyUp);
            }
        }
        for (int h = 0; h < 24; ++h) {
            if (dayHourTotals[static_cast<std::size_t>(h)] > 0) {
                sqlite3_reset(v2HourUp);
                sqlite3_bind_int(v2HourUp, 1, dayInt);
                sqlite3_bind_int(v2HourUp, 2, h);
                sqlite3_bind_int(v2HourUp, 3, dayHourTotals[static_cast<std::size_t>(h)]);
                sqlite3_step(v2HourUp);
            }
        }
        for (int m = 0; m < 1440; ++m) {
            if (dayMinTotals[static_cast<std::size_t>(m)] > 0) {
                sqlite3_reset(v2MinUp);
                sqlite3_bind_int(v2MinUp, 1, dayInt);
                sqlite3_bind_int(v2MinUp, 2, m);
                sqlite3_bind_int(v2MinUp, 3, dayMinTotals[static_cast<std::size_t>(m)]);
                sqlite3_step(v2MinUp);
            }
        }
        if (ctrlCCount > 0) {
            sqlite3_reset(v2ComboUp);
            sqlite3_bind_int(v2ComboUp, 1, dayInt);
            sqlite3_bind_int(v2ComboUp, 2, kModCtrl);
            sqlite3_bind_int(v2ComboUp, 3, 'C');
            sqlite3_bind_int(v2ComboUp, 4, ctrlCCount);
            sqlite3_step(v2ComboUp);
        }
        if (ctrlShiftSCount > 0) {
            sqlite3_reset(v2ComboUp);
            sqlite3_bind_int(v2ComboUp, 1, dayInt);
            sqlite3_bind_int(v2ComboUp, 2, kModCtrl | kModShift);
            sqlite3_bind_int(v2ComboUp, 3, 'S');
            sqlite3_bind_int(v2ComboUp, 4, ctrlShiftSCount);
            sqlite3_step(v2ComboUp);
        }
    }

    execSql(v1Db,
            "CREATE INDEX idx_keys_date ON keys(date);"
            "CREATE INDEX idx_keys_date_vk_name ON keys(date, vk_code, key_name);"
            "CREATE INDEX idx_keys_key_name_vk_code ON keys(key_name, vk_code);"
            "COMMIT;");
    execSql(v2Db,
            "CREATE INDEX idx_events_day ON events(day);"
            "PRAGMA user_version = 2;"
            "COMMIT;");

    sqlite3_finalize(v1Ins);
    sqlite3_finalize(v2EvIns);
    sqlite3_finalize(v2KeyUp);
    sqlite3_finalize(v2HourUp);
    sqlite3_finalize(v2MinUp);
    sqlite3_finalize(v2ComboUp);

    execSql(v1Db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;");
    execSql(v2Db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;");
    sqlite3_close(v1Db);
    sqlite3_close(v2Db);

    // 打开只读服务验证 10 个聚合接口零 SCAN events 查询计划
    std::string openErr;
    auto v2Service = VisualizationService::open(v2Utf8, &openErr);
    if (!expect(v2Service != nullptr, "Failed to open benchmark v2 service")) {
        std::cerr << "  error: " << openErr << "\n";
        return false;
    }

    const char* kAggRoutes[] = {
        "/api/info",
        "/api/daily-stats",
        "/api/hourly-stats?date=2026-06-15",
        "/api/keys?start=2025-01-01&end=2026-12-31&limit=20",
        "/api/heatmap?start=2025-01-01&end=2026-12-31",
        "/api/hourly-heatmap?start=2025-01-01&end=2026-12-31",
        "/api/region-stats?start=2025-01-01&end=2026-12-31",
        "/api/hand-stats?start=2025-01-01&end=2026-12-31",
        "/api/speed?date=2026-06-15&bucket=5",
        "/api/combos?start=2025-01-01&end=2026-12-31&limit=8",
    };

    for (const char* route : kAggRoutes) {
        const auto plan = v2Service->explainQueryPlan(route);
        ok = expect(plan.has_value() && !plan->empty(), "EXPLAIN QUERY PLAN must succeed for route") && ok;
        if (plan) {
            ok = expectNotContains(*plan, "SCAN events", "Aggregation route must never full-scan events") && ok;
            ok = expectNotContains(*plan, "events", "Aggregation route must not touch events table") && ok;
            ok = expectContains(*plan, "PRIMARY KEY", "Aggregation route must use WITHOUT ROWID PRIMARY KEY") && ok;
        }
    }

    {
        const auto timelinePlan = v2Service->explainQueryPlan("/api/timeline?date=2026-06-15&limit=2000");
        ok = expect(timelinePlan.has_value(), "EXPLAIN QUERY PLAN for /api/timeline must succeed") && ok;
        if (timelinePlan) {
            ok = expectNotContains(*timelinePlan, "SCAN events", "/api/timeline must not full-scan events") && ok;
            ok = expectContains(*timelinePlan, "idx_events_day", "/api/timeline must use idx_events_day") && ok;
        }
    }

    // 实测性能基准（v2 每次附加递增 _bench 参数绕过内存 LRU 缓存，实测真实 SQLite v2 查询引擎延迟！）
    sqlite3* v1Ro = nullptr;
    if (!expect(
            sqlite3_open_v2(v1Utf8.c_str(), &v1Ro, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) == SQLITE_OK &&
                execSql(v1Ro, "PRAGMA query_only = ON;"),
            "Failed to open benchmark v1 database for read-only queries")) {
        if (v1Ro) sqlite3_close(v1Ro);
        return false;
    }

    // 预热页缓存
    legacyQueryCombos(v1Ro, "2026-01-01", "2026-05-30", 8);
    v2Service->handleRequest("GET", "/api/combos?start=2026-01-01&end=2026-05-30&limit=8&_warm=1");

    auto measureUs = [](int iterations, auto&& fn) -> double {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < iterations; ++i) {
            fn(i);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double totalUs = std::chrono::duration<double, std::micro>(t1 - t0).count();
        return totalUs / iterations;
    };

    const double v1CombosUs = measureUs(2, [&](int) {
        const auto res = legacyQueryCombos(v1Ro, "2026-01-01", "2026-05-30", 8);
        if (res.empty()) std::abort();
    });
    const double v2CombosUs = measureUs(30, [&](int i) {
        const auto res = v2Service->handleRequest(
            "GET",
            "/api/combos?start=2026-01-01&end=2026-05-30&limit=8&_bench=" + std::to_string(i));
        if (res.status != 200) std::abort();
    });

    const double v1SpeedUs = measureUs(3, [&](int) {
        const auto res = legacyQuerySpeed(v1Ro, "2026-05-15", 5);
        if (res.empty()) std::abort();
    });
    const double v2SpeedUs = measureUs(40, [&](int i) {
        const auto res = v2Service->handleRequest(
            "GET",
            "/api/speed?date=2026-05-15&bucket=5&_bench=" + std::to_string(i));
        if (res.status != 200) std::abort();
    });

    // 热力图全量范围对比旧版 keys 全表扫描模型
    const double v1HeatmapUs = measureUs(2, [&](int) {
        const auto res = legacyQueryHeatmapFullScan(v1Ro, "2026-01-01", "2026-05-30");
        if (res.empty()) std::abort();
    });
    const double v2HeatmapUs = measureUs(30, [&](int i) {
        const auto res = v2Service->handleRequest(
            "GET",
            "/api/heatmap?start=2026-01-01&end=2026-05-30&_bench=" + std::to_string(i));
        if (res.status != 200) std::abort();
    });

    sqlite3_close(v1Ro);
    v2Service.reset();

    const double combosSpeedup = v1CombosUs / std::max(0.1, v2CombosUs);
    const double speedSpeedup = v1SpeedUs / std::max(0.1, v2SpeedUs);
    const double heatmapSpeedup = v1HeatmapUs / std::max(0.1, v2HeatmapUs);

    std::cout << "[Benchmark] /api/combos  v1=" << v1CombosUs << " us, v2(uncached)=" << v2CombosUs
              << " us -> " << combosSpeedup << "x speedup\n";
    std::cout << "[Benchmark] /api/speed   v1=" << v1SpeedUs << " us, v2(uncached)=" << v2SpeedUs
              << " us -> " << speedSpeedup << "x speedup\n";
    std::cout << "[Benchmark] /api/heatmap v1=" << v1HeatmapUs << " us, v2(uncached)=" << v2HeatmapUs
              << " us -> " << heatmapSpeedup << "x speedup\n";

    ok = expect(combosSpeedup >= 100.0, "/api/combos uncached v2 query must achieve >= 100x speedup") && ok;
    ok = expect(speedSpeedup >= 100.0, "/api/speed uncached v2 query must achieve >= 100x speedup") && ok;
    ok = expect(heatmapSpeedup >= 100.0, "/api/heatmap uncached v2 query must achieve >= 100x speedup") && ok;

    return ok;
}

std::optional<std::string> findPythonCommand() {
    std::vector<std::string> candidates;
#ifdef KEYRECORD_PYTHON_EXECUTABLE
    candidates.emplace_back(KEYRECORD_PYTHON_EXECUTABLE);
#endif
#ifdef _WIN32
    candidates.emplace_back("py");
    candidates.emplace_back("python");
#else
    candidates.emplace_back("python3");
    candidates.emplace_back("python");
#endif

    for (const auto& cmd : candidates) {
        if (cmd.empty()) continue;
        const std::string inner = "\"" + cmd + "\" -c \"import sqlite3\" > "
#ifdef _WIN32
            "NUL 2>&1";
        const std::string probe = "\"" + inner + "\"";
#else
            "/dev/null 2>&1";
        const std::string& probe = inner;
#endif
        if (std::system(probe.c_str()) == 0) {
            return cmd;
        }
    }
    return std::nullopt;
}

int runPythonScript(const std::string& pythonCmd, const std::vector<std::string>& args) {
    std::string inner = "\"" + pythonCmd + "\"";
    for (const auto& arg : args) {
        inner += " \"" + arg + "\"";
    }
#ifdef _WIN32
    // Windows cmd.exe /c 在命令首尾同时为引号时需外包一层引号防剥离
    const std::string fullCmd = "\"" + inner + "\"";
    return std::system(fullCmd.c_str());
#else
    return std::system(inner.c_str());
#endif
}

bool testV1ToV2MigrationScript(const std::filesystem::path& tempDir) {
    using namespace keyrecord;
    bool ok = true;

    const auto pythonCmd = findPythonCommand();
    if (!pythonCmd) {
        std::cerr << "FAIL: No Python 3 interpreter with sqlite3 module found to test migrate_v1_to_v2.py\n";
        return false;
    }

    const std::string scriptPath = KEYRECORD_MIGRATE_SCRIPT_PATH;
    if (!expect(std::filesystem::exists(utf8ToPath(scriptPath)), "Migration script file missing")) {
        return false;
    }

    const auto srcV1 = tempDir / "legacy_user_v1.db";
    const auto dstV2 = tempDir / "migrated_v2.db";
    const std::string srcUtf8 = pathToUtf8(srcV1);
    const std::string dstUtf8 = pathToUtf8(dstV2);

    sqlite3* db = nullptr;
    if (sqlite3_open(srcUtf8.c_str(), &db) != SQLITE_OK) {
        return expect(false, "Failed to create migration v1 fixture");
    }

    const std::int64_t t_day1_a = static_cast<std::int64_t>(makeLocalSec(2026, 3, 1, 9, 4, 10));
    const std::int64_t t_day1_q = static_cast<std::int64_t>(makeLocalSec(2026, 3, 1, 13, 12, 0));
    const std::int64_t t_day2_c = static_cast<std::int64_t>(makeLocalSec(2026, 3, 2, 10, 0, 0));
    const std::int64_t t_day2_s = static_cast<std::int64_t>(makeLocalSec(2026, 3, 2, 10, 5, 0));

    const std::string seedSql =
        "CREATE TABLE keys("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "timestamp INTEGER, date TEXT, hour INTEGER, vk_code INTEGER, key_name TEXT);"
        "INSERT INTO keys(timestamp, date, hour, vk_code, key_name) VALUES"
        "(" + std::to_string(t_day1_a) + ", '2026-03-01', 9, 65, 'A'),"
        "(" + std::to_string(t_day1_a + 1) + ", '2026-03-01', 9, 65, 'A'),"
        "(" + std::to_string(t_day1_q) + ", '2026-03-01', 13, 222, ''''),"
        "(" + std::to_string(t_day2_c) + ", '2026-03-02', 10, 162, 'LeftCtrl'),"
        "(" + std::to_string(t_day2_c) + ", '2026-03-02', 10, 67, 'C'),"
        "(" + std::to_string(t_day2_c + 1) + ", '2026-03-02', 10, 86, 'V'),"
        "(" + std::to_string(t_day2_s) + ", '2026-03-02', 10, 162, 'LeftCtrl'),"
        "(" + std::to_string(t_day2_s) + ", '2026-03-02', 10, 160, 'LeftShift'),"
        "(" + std::to_string(t_day2_s) + ", '2026-03-02', 10, 83, 'S');";
    ok = expect(execSql(db, seedSql.c_str()), "Failed to seed migration v1 fixture") && ok;
    sqlite3_close(db);

    // 1) 独立目标路径迁移
    const int rcOut = runPythonScript(*pythonCmd, {scriptPath, srcUtf8, dstUtf8});
    ok = expect(rcOut == 0, "migrate_v1_to_v2.py (source -> target) exited with non-zero status") && ok;

    std::string openErr;
    auto service = VisualizationService::open(dstUtf8, &openErr);
    if (!expect(service != nullptr, "VisualizationService must open migrated v2 database")) {
        std::cerr << "  error: " << openErr << "\n";
        ok = false;
    }
    if (service) {
        ok = expectEqual(
                 service->handleRequest("GET", "/api/info").bodyView(),
                 "{\"total_keys\":9,\"first_date\":\"2026-03-01\",\"last_date\":\"2026-03-02\",\"unique_keys\":7}",
                 "Migrated /api/info mismatch") && ok;
        ok = expectEqual(
                 service->handleRequest("GET", "/api/daily-stats").bodyView(),
                 "[{\"date\":\"2026-03-01\",\"count\":3},{\"date\":\"2026-03-02\",\"count\":6}]",
                 "Migrated /api/daily-stats mismatch") && ok;
        ok = expectEqual(
                 service->handleRequest("GET", "/api/hourly-stats?date=2026-03-01").bodyView(),
                 "[{\"hour\":9,\"count\":2},{\"hour\":13,\"count\":1}]",
                 "Migrated /api/hourly-stats mismatch") && ok;
        ok = expectEqual(
                 service->handleRequest("GET", "/api/speed?date=2026-03-01&bucket=5").bodyView(),
                 "[{\"minute\":540,\"count\":2},{\"minute\":790,\"count\":1}]",
                 "Migrated /api/speed mismatch") && ok;
        ok = expectEqual(
                 service->handleRequest("GET", "/api/combos").bodyView(),
                 "[{\"combo\":\"Ctrl+C\",\"count\":1},{\"combo\":\"Ctrl+Shift+S\",\"count\":1}]",
                 "Migrated /api/combos mismatch") && ok;
        ok = expectEqual(
                 service->handleRequest("GET", "/api/timeline?date=2026-03-01").bodyView(),
                 "[{\"ts\":" + std::to_string(t_day1_a) + ",\"vk_code\":65,\"key_name\":\"A\"},"
                 "{\"ts\":" + std::to_string(t_day1_a + 1) + ",\"vk_code\":65,\"key_name\":\"A\"},"
                 "{\"ts\":" + std::to_string(t_day1_q) + ",\"vk_code\":222,\"key_name\":\"'\"}]",
                 "Migrated /api/timeline mismatch") && ok;
    }
    service.reset();

    // 2) --in-place 原地安全升级与 .v1.bak 备份校验
    const int rcInPlace = runPythonScript(*pythonCmd, {scriptPath, "--in-place", srcUtf8});
    ok = expect(rcInPlace == 0, "migrate_v1_to_v2.py --in-place exited with non-zero status") && ok;
    const auto backupPath = std::filesystem::path(srcV1.native() + std::filesystem::path(".v1.bak").native());
    ok = expect(std::filesystem::exists(backupPath), "--in-place migration must create .v1.bak backup") && ok;

    auto inPlaceService = VisualizationService::open(srcUtf8, &openErr);
    if (!expect(inPlaceService != nullptr, "In-place migrated DB must open cleanly in VisualizationService")) {
        std::cerr << "  error: " << openErr << "\n";
        ok = false;
    }
    if (inPlaceService) {
        ok = expectEqual(
                 inPlaceService->handleRequest("GET", "/api/info").bodyView(),
                 "{\"total_keys\":9,\"first_date\":\"2026-03-01\",\"last_date\":\"2026-03-02\",\"unique_keys\":7}",
                 "In-place migrated /api/info mismatch") && ok;
    }
    inPlaceService.reset();

    return ok;
}

} // namespace

int main() {
    const auto nowCount = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tempDir = std::filesystem::temp_directory_path() /
        ("keyrecord_bench_migrate_tests_" + std::to_string(nowCount));
    std::filesystem::remove_all(tempDir);
    std::filesystem::create_directories(tempDir);

    bool ok = true;
    ok = testQueryPlansAnd100xBenchmark(tempDir) && ok;
    ok = testV1ToV2MigrationScript(tempDir) && ok;

    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    return ok ? 0 : 1;
}
