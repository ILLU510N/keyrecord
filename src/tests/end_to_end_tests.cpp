#include "app_config.h"
#include "embedded_resources.h"
#include "key_event_writer.h"
#include "key_metadata.h"
#include "platform/virtual_keys.h"
#include "server.h"
#include "visualization_service.h"

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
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
        std::cerr << "FAIL: " << message << " (missing '" << needle << "')\n";
        return false;
    }
    return true;
}

bool expectNotContains(std::string_view text, std::string_view needle, const char* message) {
    if (text.find(needle) != std::string_view::npos) {
        std::cerr << "FAIL: " << message << " (unexpected '" << needle << "')\n";
        return false;
    }
    return true;
}

// 构造与宿主机时区无关的确定性本地毫秒时间戳。
std::int64_t makeLocalMs(int year, int month, int day, int hour, int minute, int second, int millis = 0) {
    std::tm tmValue = {};
    tmValue.tm_year = year - 1900;
    tmValue.tm_mon = month - 1;
    tmValue.tm_mday = day;
    tmValue.tm_hour = hour;
    tmValue.tm_min = minute;
    tmValue.tm_sec = second;
    tmValue.tm_isdst = -1;
    const std::time_t sec = std::mktime(&tmValue);
    return static_cast<std::int64_t>(sec) * 1000LL + millis;
}

std::string findHeader(const keyrecord::HttpResponse& resp, std::string_view name) {
    for (const auto& hdr : resp.headers) {
        if (hdr.name == name) {
            return hdr.value;
        }
    }
    return {};
}

bool hasHeader(const keyrecord::HttpResponse& resp, std::string_view name, std::string_view value) {
    for (const auto& hdr : resp.headers) {
        if (hdr.name == name && hdr.value == value) {
            return true;
        }
    }
    return false;
}

void removeDbFiles(const std::filesystem::path& dbPath) {
    std::error_code ec;
    std::filesystem::remove(dbPath, ec);
    std::filesystem::remove(std::filesystem::path(dbPath.native() + std::filesystem::path("-wal").native()), ec);
    std::filesystem::remove(std::filesystem::path(dbPath.native() + std::filesystem::path("-shm").native()), ec);
}

bool testLegacyV1Rejection(const std::filesystem::path& tempDir) {
    bool ok = true;
    const auto v1Path = tempDir / "unmigrated_v1.db";
    const auto missingPath = tempDir / "does_not_exist.db";
    removeDbFiles(v1Path);
    removeDbFiles(missingPath);

    sqlite3* db = nullptr;
    const std::string v1Utf8 = keyrecord::pathToUtf8(v1Path);
    if (!expect(sqlite3_open(v1Utf8.c_str(), &db) == SQLITE_OK, "Failed to create v1 fixture")) {
        return false;
    }
    char* errSql = nullptr;
    const int rc = sqlite3_exec(
        db,
        "CREATE TABLE keys("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "timestamp INTEGER, date TEXT, hour INTEGER, vk_code INTEGER, key_name TEXT);"
        "INSERT INTO keys(timestamp, date, hour, vk_code, key_name) "
        "VALUES(1767225600, '2026-01-01', 9, 65, 'A');",
        nullptr,
        nullptr,
        &errSql);
    sqlite3_free(errSql);
    sqlite3_close(db);
    ok = expect(rc == SQLITE_OK, "Failed to seed v1 fixture") && ok;

    std::string writerErr;
    ok = expect(!keyrecord::startWriter(v1Utf8, {}, &writerErr),
                "Writer must refuse to open unmigrated v1 database") && ok;
    ok = expectContains(writerErr, "migrate_v1_to_v2.py",
                        "Writer v1 rejection must guide user to migration script") && ok;

    std::string serviceErr;
    auto roService = keyrecord::VisualizationService::open(v1Utf8, &serviceErr);
    ok = expect(roService == nullptr,
                "VisualizationService must refuse to open unmigrated v1 database") && ok;
    ok = expectContains(serviceErr, "migrate_v1_to_v2.py",
                        "VisualizationService v1 rejection must guide user to migration script") && ok;

    // 确认旧库未被破坏或混入 v2 表
    if (sqlite3_open(v1Utf8.c_str(), &db) == SQLITE_OK) {
        sqlite3_stmt* stmt = nullptr;
        int eventsTableExists = -1;
        if (sqlite3_prepare_v2(
                db,
                "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='events'",
                -1,
                &stmt,
                nullptr) == SQLITE_OK &&
            sqlite3_step(stmt) == SQLITE_ROW) {
            eventsTableExists = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db);
        ok = expect(eventsTableExists == 0, "Rejected v1 database must remain untouched") && ok;
    }

    std::string missingErr;
    const std::string missingUtf8 = keyrecord::pathToUtf8(missingPath);
    ok = expect(keyrecord::VisualizationService::open(missingUtf8, &missingErr) == nullptr,
                "Read-only open on missing database must fail") && ok;
    ok = expect(!std::filesystem::exists(missingPath),
                "Read-only open on missing database must not create file") && ok;

    removeDbFiles(v1Path);
    return ok;
}

bool testCaptureToHttpEndToEnd(const std::filesystem::path& tempDir) {
    using namespace keyrecord;
    bool ok = true;

    // 含中文字符的 UTF-8 数据库路径端到端验证
    const auto chineseDir = tempDir / utf8ToPath("\xE4\xB8\xAD\xE6\x96\x87\xE6\x95\xB0\xE6\x8D\xAE\xE7\x9B\xAE\xE5\xBD\x95");
    const auto dbFsPath = chineseDir / "keyrecord.db";
    removeDbFiles(dbFsPath);
    const std::string dbPath = pathToUtf8(dbFsPath);

    std::string err;
    if (!expect(startWriter(dbPath, {}, &err), "startWriter failed on UTF-8 Chinese path")) {
        std::cerr << "  error: " << err << "\n";
        return false;
    }

    // 空库阶段先打开可视化服务，校验空库响应与初始 ETag
    auto service = VisualizationService::open(dbPath, &err);
    if (!expect(service != nullptr, "VisualizationService::open failed on UTF-8 Chinese path")) {
        stopWriter();
        return false;
    }

    {
        const auto emptyInfo = service->handleRequest("GET", "/api/info");
        ok = expect(emptyInfo.status == 200, "Empty DB /api/info status mismatch") && ok;
        ok = expectEqual(
                 emptyInfo.bodyView(),
                 "{\"total_keys\":0,\"first_date\":null,\"last_date\":null,\"unique_keys\":0}",
                 "Empty DB /api/info body mismatch") && ok;
    }

    auto push = [](std::int64_t tsMs, KeyCode vk, bool isDown, bool auth = false, std::uint8_t snap = 0) {
        return enqueueRawKeyEvent(RawKeyEvent{tsMs, vk, isDown, auth, snap});
    };

    // Day 1: 2026-01-01（周四 weekday=4）
    // 验证：长按自动连发过滤、亚秒级毫秒时序、单引号特殊字符键
    const std::int64_t d1_a1 = makeLocalMs(2026, 1, 1, 9, 2, 10, 0);
    push(d1_a1, 'A', true);
    push(d1_a1 + 40, 'A', true);  // 自动连发：应被状态机过滤
    push(d1_a1 + 80, 'A', true);  // 自动连发：应被状态机过滤
    push(d1_a1 + 120, 'A', false);
    push(d1_a1 + 250, 'A', true); // 第二次真实按下（带 .25 秒小数）
    push(d1_a1 + 300, 'A', false);

    const std::int64_t d1_quote = makeLocalMs(2026, 1, 1, 13, 7, 0, 0);
    push(d1_quote, vk::Oem7, true);
    push(d1_quote + 30, vk::Oem7, false);

    // Day 2: 2026-01-02（周五 weekday=5）
    // 1) 单修饰键 Ctrl+C，随后立即释放 Ctrl 并在 20ms 内快速输入 V、X（绝不应误判为快捷键！）
    const std::int64_t d2_t1 = makeLocalMs(2026, 1, 2, 10, 0, 0, 0);
    push(d2_t1, vk::LControl, true);
    push(d2_t1 + 30, 'C', true);
    push(d2_t1 + 60, 'C', false);
    push(d2_t1 + 80, vk::LControl, false);
    push(d2_t1 + 100, 'V', true);
    push(d2_t1 + 120, 'V', false);
    push(d2_t1 + 140, 'X', true);
    push(d2_t1 + 160, 'X', false);

    // 2) 多修饰键组合 Ctrl+Shift+S
    const std::int64_t d2_t2 = makeLocalMs(2026, 1, 2, 10, 1, 0, 0);
    push(d2_t2, vk::LControl, true);
    push(d2_t2 + 20, vk::LShift, true);
    push(d2_t2 + 40, 'S', true);
    push(d2_t2 + 70, 'S', false);
    push(d2_t2 + 90, vk::LShift, false);
    push(d2_t2 + 110, vk::LControl, false);

    // 3) 系统锁屏防粘滞：Win+L 丢失 KeyUp，2 秒后解锁并携带权威快照 osModsSnapshot=0 按下 B，再按 LeftWin
    const std::int64_t d2_t3 = makeLocalMs(2026, 1, 2, 10, 2, 0, 0);
    push(d2_t3, vk::LWin, true, true, kModWin);
    push(d2_t3 + 30, 'L', true, true, kModWin);
    // Win+L 触发锁屏，LWin 与 L 的 KeyUp 丢失！2 秒后（<5000ms）回到桌面按 B：
    push(d2_t3 + 2000, 'B', true, true, 0);
    push(d2_t3 + 2040, 'B', false, true, 0);
    // 再次单独按 LWin，不应被当作残留连发吞掉：
    push(d2_t3 + 2100, vk::LWin, true, true, kModWin);
    push(d2_t3 + 2150, vk::LWin, false, true, 0);

    // 4) 空闲超时（>5000ms）防粘滞（无系统快照的 Linux 模式）：LeftAlt 丢失 KeyUp，6 秒后按 D
    const std::int64_t d2_t4 = makeLocalMs(2026, 1, 2, 10, 3, 0, 0);
    push(d2_t4, vk::LMenu, true, false, 0);
    push(d2_t4 + 6000, 'D', true, false, 0);
    push(d2_t4 + 6040, 'D', false, false, 0);

    // Day 3: 2026-01-03（周六 weekday=6）
    // 覆盖功能键、导航键、方向键、小键盘、双手空格
    const std::int64_t d3_t1 = makeLocalMs(2026, 1, 3, 0, 0, 1, 0);
    std::int64_t offset = 0;
    auto tap = [&](KeyCode vk, int times) {
        for (int i = 0; i < times; ++i) {
            push(d3_t1 + offset, vk, true);
            push(d3_t1 + offset + 10, vk, false);
            offset += 25;
        }
    };
    tap(vk::F5, 4);
    tap(vk::Home, 3);
    tap(vk::Right, 2);
    tap(vk::Numpad2, 1);
    tap(vk::Space, 1);

    stopWriter();
    ok = expect(getWriterState() == WriterState::Stopped, "Writer should stop cleanly") && ok;
    ok = expect(!enqueueRawKeyEvent(RawKeyEvent{d3_t1, 'A', true, false, 0}),
                "Stopped writer must reject new events") && ok;

    // 统计核对：
    // Day 1: A(2) + '(1) = 3
    // Day 2: LCtrl(1)+C(1)+V(1)+X(1) + LCtrl(1)+LShift(1)+S(1) + LWin(1)+L(1)+B(1)+LWin(1) + LAlt(1)+D(1) = 13
    // Day 3: F5(4)+Home(3)+Right(2)+Numpad2(1)+Space(1) = 11
    // Total = 27
    const auto info = service->handleRequest("GET", "/api/info");
    ok = expect(info.status == 200, "/api/info status mismatch") && ok;
    ok = expectEqual(
             info.bodyView(),
             "{\"total_keys\":27,\"first_date\":\"2026-01-01\",\"last_date\":\"2026-01-03\",\"unique_keys\":18}",
             "/api/info JSON mismatch") && ok;
    const std::string infoEtag1 = findHeader(info, "ETag");
    ok = expect(!infoEtag1.empty(), "/api/info must return a strong ETag") && ok;
    ok = expect(hasHeader(info, "Cache-Control", "no-cache"), "/api/info must return Cache-Control: no-cache") && ok;

    // ETag 精确命中 304 Not Modified
    const auto info304 = service->handleRequest("GET", "/api/info", infoEtag1);
    ok = expect(info304.status == 304 && info304.bodyView().empty(),
                "Matching If-None-Match must return 304 with empty body") && ok;

    const auto daily = service->handleRequest("GET", "/api/daily-stats");
    ok = expectEqual(
             daily.bodyView(),
             "[{\"date\":\"2026-01-01\",\"count\":3},"
             "{\"date\":\"2026-01-02\",\"count\":13},"
             "{\"date\":\"2026-01-03\",\"count\":11}]",
             "/api/daily-stats JSON mismatch") && ok;

    const auto hourly = service->handleRequest("GET", "/api/hourly-stats?date=2026-01-01");
    ok = expectEqual(
             hourly.bodyView(),
             "[{\"hour\":9,\"count\":2},{\"hour\":13,\"count\":1}]",
             "/api/hourly-stats JSON mismatch") && ok;

    const auto keysDay1 = service->handleRequest("GET", "/api/keys?start=2026-01-01&end=2026-01-01&limit=10");
    ok = expectEqual(
             keysDay1.bodyView(),
             "[{\"key_name\":\"A\",\"vk_code\":65,\"count\":2},"
             "{\"key_name\":\"'\",\"vk_code\":222,\"count\":1}]",
             "/api/keys Day 1 JSON mismatch") && ok;

    const auto heatmapDay1 = service->handleRequest("GET", "/api/heatmap?date=2026-01-01");
    ok = expectEqual(
             heatmapDay1.bodyView(),
             "[{\"vk_code\":65,\"key_name\":\"A\",\"count\":2,\"x\":175,\"y\":225},"
             "{\"vk_code\":222,\"key_name\":\"'\",\"count\":1,\"x\":775,\"y\":225}]",
             "/api/heatmap Day 1 JSON mismatch") && ok;

    const auto heatmapDay3 = service->handleRequest("GET", "/api/heatmap?date=2026-01-03");
    ok = expectEqual(
             heatmapDay3.bodyView(),
             "[{\"vk_code\":116,\"key_name\":\"F5\",\"count\":4,\"x\":425,\"y\":45},"
             "{\"vk_code\":36,\"key_name\":\"Home\",\"count\":3,\"x\":1055,\"y\":105},"
             "{\"vk_code\":39,\"key_name\":\"Right\",\"count\":2,\"x\":1115,\"y\":345},"
             "{\"vk_code\":32,\"key_name\":\"Space\",\"count\":1,\"x\":440,\"y\":345},"
             "{\"vk_code\":98,\"key_name\":\"Numpad2\",\"count\":1,\"x\":1225,\"y\":285}]",
             "/api/heatmap Day 3 JSON mismatch") && ok;

    const auto hourlyHeatmap = service->handleRequest("GET", "/api/hourly-heatmap?start=2026-01-01&end=2026-01-01");
    ok = expectEqual(
             hourlyHeatmap.bodyView(),
             "[{\"weekday\":4,\"hour\":9,\"count\":2},{\"weekday\":4,\"hour\":13,\"count\":1}]",
             "/api/hourly-heatmap JSON mismatch") && ok;

    const auto regionDay3 = service->handleRequest("GET", "/api/region-stats?start=2026-01-03&end=2026-01-03");
    ok = expectEqual(
             regionDay3.bodyView(),
             "[{\"region\":\"letters\",\"count\":0},{\"region\":\"digits\",\"count\":0},"
             "{\"region\":\"numpad\",\"count\":1},{\"region\":\"function\",\"count\":4},"
             "{\"region\":\"navigation\",\"count\":5},{\"region\":\"modifiers\",\"count\":0},"
             "{\"region\":\"control\",\"count\":1},{\"region\":\"punctuation\",\"count\":0},"
             "{\"region\":\"other\",\"count\":0}]",
             "/api/region-stats JSON mismatch") && ok;

    const auto handDay3 = service->handleRequest("GET", "/api/hand-stats?start=2026-01-03&end=2026-01-03");
    ok = expectEqual(
             handDay3.bodyView(),
             "[{\"hand\":\"left\",\"count\":4},{\"hand\":\"right\",\"count\":6},"
             "{\"hand\":\"both\",\"count\":1},{\"hand\":\"unknown\",\"count\":0}]",
             "/api/hand-stats JSON mismatch") && ok;

    // 9:02 -> minute=542 -> 5分钟桶 540；13:07 -> minute=787 -> 5分钟桶 785
    const auto speedDay1 = service->handleRequest("GET", "/api/speed?date=2026-01-01&bucket=5");
    ok = expectEqual(
             speedDay1.bodyView(),
             "[{\"minute\":540,\"count\":2},{\"minute\":785,\"count\":1}]",
             "/api/speed JSON mismatch") && ok;

    // 组合键断言：仅记录真实按住的 Ctrl+C、Ctrl+Shift+S、Win+L，绝不包含释放后的 V/X 或防粘滞纠偏后的 B/D！
    const auto combosDay2 = service->handleRequest("GET", "/api/combos?date=2026-01-02");
    ok = expectEqual(
             combosDay2.bodyView(),
             "[{\"combo\":\"Ctrl+C\",\"count\":1},"
             "{\"combo\":\"Ctrl+Shift+S\",\"count\":1},"
             "{\"combo\":\"Win+L\",\"count\":1}]",
             "/api/combos state machine accuracy mismatch") && ok;

    const auto timelineDay1 = service->handleRequest("GET", "/api/timeline?date=2026-01-01");
    const std::string expectedTimeline =
        "[{\"ts\":" + std::to_string(d1_a1 / 1000) + ",\"vk_code\":65,\"key_name\":\"A\"},"
        "{\"ts\":" + std::to_string(d1_a1 / 1000) + ".25,\"vk_code\":65,\"key_name\":\"A\"},"
        "{\"ts\":" + std::to_string(d1_quote / 1000) + ",\"vk_code\":222,\"key_name\":\"'\"}]";
    ok = expectEqual(timelineDay1.bodyView(), expectedTimeline, "/api/timeline JSON mismatch") && ok;

    // 新写入落盘后 ETag 零延迟即时演进（消除旧版 TTL 过期读）
    ok = expect(startWriter(dbPath, {}, &err), "Failed to restart writer on existing v2 DB") && ok;
    push(makeLocalMs(2026, 1, 4, 8, 0, 0, 0), 'Z', true);
    push(makeLocalMs(2026, 1, 4, 8, 0, 0, 30), 'Z', false);
    stopWriter();

    const auto infoAfterWrite = service->handleRequest("GET", "/api/info", infoEtag1);
    ok = expect(infoAfterWrite.status == 200,
                "Stale ETag after a new batch commit must immediately return 200 fresh data") && ok;
    ok = expectContains(infoAfterWrite.bodyView(), "\"total_keys\":28",
                        "Fresh /api/info must immediately reflect newly written keystroke") && ok;
    const std::string infoEtag2 = findHeader(infoAfterWrite, "ETag");
    ok = expect(!infoEtag2.empty() && infoEtag2 != infoEtag1,
                "ETag must advance immediately after write") && ok;
    ok = expect(service->handleRequest("GET", "/api/info", infoEtag2).status == 304,
                "Updated ETag must hit 304 Not Modified") && ok;

    // 独立外部 SQLite 连接写入（模拟独立 --server 模式观察跨进程写入）：不经过 globalWriteEpoch，仍须通过 PRAGMA data_version 立即失效缓存与 ETag
    {
        sqlite3* extDb = nullptr;
        if (expect(sqlite3_open(dbPath.c_str(), &extDb) == SQLITE_OK,
                   "Failed to open external connection for data_version ETag test")) {
            const std::int64_t extTs = makeLocalMs(2026, 1, 5, 9, 0, 0, 0);
            const std::string extSql =
                "BEGIN IMMEDIATE;"
                "INSERT INTO events(day, ts_ms, vk) VALUES(20260105, " + std::to_string(extTs) + ", 66);"
                "INSERT INTO daily_key(day, vk, count) VALUES(20260105, 66, 1) "
                "ON CONFLICT(day, vk) DO UPDATE SET count = count + 1;"
                "INSERT INTO daily_hour(day, hour, count) VALUES(20260105, 9, 1) "
                "ON CONFLICT(day, hour) DO UPDATE SET count = count + 1;"
                "INSERT INTO daily_minute(day, minute, count) VALUES(20260105, 540, 1) "
                "ON CONFLICT(day, minute) DO UPDATE SET count = count + 1;"
                "COMMIT;";
            ok = expect(sqlite3_exec(extDb, extSql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
                        "External SQLite commit must succeed") && ok;
            sqlite3_close(extDb);
        }
        const auto infoAfterExternal = service->handleRequest("GET", "/api/info", infoEtag2);
        ok = expect(infoAfterExternal.status == 200,
                    "External DB commit must invalidate stale ETag via PRAGMA data_version") && ok;
        ok = expectContains(infoAfterExternal.bodyView(), "\"total_keys\":29",
                            "External DB commit must be immediately visible in /api/info") && ok;
        const std::string infoEtag3 = findHeader(infoAfterExternal, "ETag");
        ok = expect(!infoEtag3.empty() && infoEtag3 != infoEtag2,
                    "ETag must advance on external DB commit") && ok;
    }

    // 参数边界、HTTP 方法与安全头契约校验
    ok = expect(service->handleRequest("GET", "/api/hourly-stats").status == 400, "Missing required date -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/timeline").status == 400, "Missing timeline date -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/speed").status == 400, "Missing speed date -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/keys?start=2026-01-01").status == 400, "Unpaired start -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/heatmap?date=2026-02-30").status == 400, "Invalid calendar date -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/heatmap?start=2026-01-03&end=2026-01-01").status == 400, "Reversed range -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/heatmap?date=2026-01-01&start=2026-01-01&end=2026-01-02").status == 400,
                "Mutually exclusive date and start/end -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/combos?date=2026-01-01&start=2026-01-01&end=2026-01-02").status == 400,
                "Mutually exclusive date and start/end on combos -> 400") && ok;
    ok = expect(service->handleRequest("GET", "/api/unknown").status == 404, "Unknown API route -> 404") && ok;

    const auto optResp = service->handleRequest("OPTIONS", "/api/info");
    ok = expect(optResp.status == 204 && optResp.bodyView().empty(), "OPTIONS -> 204 empty") && ok;
    ok = expect(hasHeader(optResp, "Allow", "GET, HEAD, OPTIONS"), "OPTIONS Allow header mismatch") && ok;
    ok = expect(findHeader(optResp, "Access-Control-Allow-Origin").empty(), "Must not emit wildcard CORS") && ok;

    const auto postResp = service->handleRequest("POST", "/api/info");
    ok = expect(postResp.status == 405 && hasHeader(postResp, "Allow", "GET, HEAD, OPTIONS"),
                "POST -> 405 with Allow: GET, HEAD, OPTIONS") && ok;

    const auto headResp = service->handleRequest("HEAD", "/api/info");
    ok = expect(headResp.status == 200 && headResp.headOnly && headResp.bodyView().empty() &&
                headResp.contentLength == infoAfterWrite.bodyView().size(),
                "HEAD /api/info must preserve Content-Length with empty wire body") && ok;

    // 静态内嵌资源零拷贝、零第三方 vendor 引用、路径穿越拒绝与 ETag 校验
    ok = expect(embeddedResourceIndexIsSorted(), "Embedded resources must be sorted") && ok;
    ok = expect(!findEmbeddedResource("/vendor/d3.v7.min.js").has_value(), "d3 vendor must be removed") && ok;
    ok = expect(!findEmbeddedResource("/vendor/heatmap.min.js").has_value(), "heatmap.js vendor must be removed") && ok;
    ok = expect(service->handleRequest("GET", "/../CMakeLists.txt").status == 404, "Path traversal -> 404") && ok;

    const auto indexResp = service->handleRequest("GET", "/");
    ok = expect(indexResp.status == 200 && !indexResp.staticBody.empty() && indexResp.dynamicBody.empty(),
                "Static index.html response must use zero-copy staticBody span") && ok;
    ok = expect(indexResp.contentType == "text/html; charset=utf-8", "index.html MIME mismatch") && ok;
    ok = expectNotContains(indexResp.bodyView(), "vendor/", "index.html must contain zero vendor script references") && ok;
    ok = expectNotContains(indexResp.bodyView(), "d3.v7", "index.html must not reference D3") && ok;
    ok = expectNotContains(indexResp.bodyView(), "heatmap.min.js", "index.html must not reference heatmap.min.js") && ok;
    ok = expectContains(indexResp.bodyView(), "health-care-banner", "index.html must keep health care banner") && ok;
    ok = expectContains(indexResp.bodyView(), "date-brush", "index.html must keep date brush container") && ok;

    const std::string staticEtag = findHeader(indexResp, "ETag");
    ok = expect(!staticEtag.empty() && hasHeader(indexResp, "Cache-Control", "public, max-age=3600"),
                "Static asset must carry ETag and Cache-Control: public, max-age=3600") && ok;
    ok = expect(service->handleRequest("GET", "/", staticEtag).status == 304,
                "Static asset matching If-None-Match must return 304") && ok;

    const auto calendarJs = service->handleRequest("GET", "/js/calendar.js");
    ok = expect(calendarJs.status == 200, "calendar.js should resolve") && ok;
    ok = expectNotContains(calendarJs.bodyView(), "d3.", "calendar.js must have zero D3 calls") && ok;
    ok = expectContains(calendarJs.bodyView(), "http://www.w3.org/2000/svg", "calendar.js must use native SVG") && ok;
    ok = expectContains(calendarJs.bodyView(), "pointerdown", "calendar.js brush must use native Pointer Events") && ok;

    const auto apiCacheJs = service->handleRequest("GET", "/js/api_cache.js");
    ok = expect(apiCacheJs.status == 200, "api_cache.js should resolve") && ok;
    ok = expectNotContains(apiCacheJs.bodyView(), "localStorage.setItem",
                           "api_cache.js must not cache API responses in localStorage") && ok;

    // LRU 容量上限验证
    for (int i = 0; i < 200; ++i) {
        service->handleRequest("GET", "/api/info?nonce=" + std::to_string(i));
    }
    ok = expect(service->cachedResponseCount() <= 128, "LRU cache must enforce 128-entry bound") && ok;

    // 真实本地回环 TCP/HTTP 并发压测 + 24 条空闲 Keep-Alive 连接无饥饿验证
    auto sharedService = std::shared_ptr<VisualizationService>(std::move(service));
    AsyncHttpServer httpServer;
    ServerConfig serverCfg{"127.0.0.1", 0, dbPath};
    if (!expect(httpServer.start(serverCfg, sharedService, &err, 4), "Failed to start AsyncHttpServer")) {
        std::cerr << "  server error: " << err << "\n";
        removeDbFiles(dbFsPath);
        return false;
    }

    const unsigned short port = httpServer.boundPort();
    ok = expect(port > 0, "Ephemeral bound port must be non-zero") && ok;

    namespace beast = boost::beast;
    namespace http = beast::http;
    namespace net = boost::asio;
    using tcp = net::ip::tcp;

    net::io_context clientIo;
    const tcp::endpoint serverEp(net::ip::make_address("127.0.0.1"), port);

    // 保持 24 条长连接处于空闲打开状态（超过旧版 16 信号量上限）
    std::vector<std::unique_ptr<tcp::socket>> idleKeepAliveSockets;
    idleKeepAliveSockets.reserve(24);
    for (int i = 0; i < 24; ++i) {
        auto sock = std::make_unique<tcp::socket>(clientIo);
        sock->connect(serverEp);
        http::request<http::empty_body> req{http::verb::get, "/api/info", 11};
        req.set(http::field::host, "127.0.0.1");
        req.keep_alive(true);
        http::write(*sock, req);

        beast::flat_buffer buf;
        http::response<http::string_body> res;
        http::read(*sock, buf, res);
        ok = expect(res.result_int() == 200, "Initial Keep-Alive request must return 200") && ok;
        idleKeepAliveSockets.push_back(std::move(sock));
    }

    // 在 24 条空闲连接同时挂着的情况下，启动 8 个并发客户端线程混合请求静态资源、API、304 与 HEAD
    std::atomic<int> concurrentFailures{0};
    std::vector<std::thread> clientThreads;
    for (int t = 0; t < 8; ++t) {
        clientThreads.emplace_back([&, t] {
            try {
                net::io_context threadIo;
                tcp::socket sock(threadIo);
                sock.connect(serverEp);
                beast::flat_buffer buf;

                for (int iter = 0; iter < 15; ++iter) {
                    const bool checkStatic = ((iter + t) % 3 == 0);
                    const bool checkHead = ((iter + t) % 5 == 0);
                    http::request<http::empty_body> req{
                        checkHead ? http::verb::head : http::verb::get,
                        checkStatic ? "/" : "/api/combos?date=2026-01-02",
                        11};
                    req.set(http::field::host, "127.0.0.1");
                    req.keep_alive(true);
                    http::write(sock, req);

                    http::response_parser<http::string_body> parser;
                    if (checkHead) {
                        parser.skip(true);
                    }
                    http::read(sock, buf, parser);
                    auto res = parser.release();
                    if (res.result_int() != 200) {
                        concurrentFailures.fetch_add(1, std::memory_order_relaxed);
                    }
                }
                beast::error_code closeEc;
                sock.shutdown(tcp::socket::shutdown_both, closeEc);
                sock.close(closeEc);
            } catch (...) {
                concurrentFailures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : clientThreads) {
        th.join();
    }
    ok = expect(concurrentFailures.load() == 0,
                "Concurrent HTTP requests with 24 open Keep-Alive sockets must experience zero failures") && ok;

    // 即使仍有 24 条空闲 Keep-Alive 连接未主动断开，server.stop() 也必须毫秒级优雅回收
    httpServer.stop();
    idleKeepAliveSockets.clear();
    sharedService.reset();

    removeDbFiles(dbFsPath);
    return ok;
}

bool testWriterFailureBatchPreservation(const std::filesystem::path& tempDir) {
    using namespace keyrecord;
    bool ok = true;

    const auto dbFsPath = tempDir / "writer_failure_recovery.db";
    removeDbFiles(dbFsPath);
    const std::string dbPath = pathToUtf8(dbFsPath);

    std::mutex failMutex;
    std::condition_variable failCv;
    bool failureSignaled = false;

    if (!expect(startWriter(dbPath, [&] {
            std::lock_guard<std::mutex> lock(failMutex);
            failureSignaled = true;
            failCv.notify_one();
        }), "startWriter for failure recovery test failed")) {
        return false;
    }

    sqlite3* controlDb = nullptr;
    if (sqlite3_open(dbPath.c_str(), &controlDb) != SQLITE_OK ||
        sqlite3_exec(
            controlDb,
            "CREATE TRIGGER force_events_fail BEFORE INSERT ON events "
            "BEGIN SELECT RAISE(FAIL, 'simulated disk error'); END;",
            nullptr,
            nullptr,
            nullptr) != SQLITE_OK) {
        if (controlDb) sqlite3_close(controlDb);
        stopWriter();
        return expect(false, "Failed to install failure trigger");
    }

    const std::int64_t ts = makeLocalMs(2026, 2, 10, 14, 30, 0, 0);
    const bool accepted = enqueueRawKeyEvent(RawKeyEvent{ts, vk::Oem7, true, false, 0}) &&
                          enqueueRawKeyEvent(RawKeyEvent{ts + 20, vk::Oem7, false, false, 0});
    {
        std::unique_lock<std::mutex> lock(failMutex);
        failCv.wait_for(lock, std::chrono::seconds(5), [&] { return failureSignaled; });
    }

    stopWriter();
    const bool triggerDropped =
        sqlite3_exec(controlDb, "DROP TRIGGER force_events_fail;", nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(controlDb);

    ok = expect(accepted && failureSignaled && triggerDropped &&
                getWriterState() == WriterState::Failed,
                "Writer must enter Failed state and invoke failure callback on unrecoverable SQL failure") && ok;

    // 修复故障后在同一路径重启 writer，未落盘批次必须自动重放落库
    ok = expect(startWriter(dbPath), "Restarting writer after fixing DB trigger must succeed") && ok;
    stopWriter();

    auto service = VisualizationService::open(dbPath);
    ok = expect(service != nullptr, "VisualizationService must open recovered DB") && ok;
    if (service) {
        const auto info = service->handleRequest("GET", "/api/info");
        ok = expectEqual(
                 info.bodyView(),
                 "{\"total_keys\":1,\"first_date\":\"2026-02-10\",\"last_date\":\"2026-02-10\",\"unique_keys\":1}",
                 "Preserved batch must be persisted cleanly upon writer recovery") && ok;
    }

    service.reset();
    removeDbFiles(dbFsPath);
    return ok;
}

} // namespace

int main() {
    const auto nowCount = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tempDir = std::filesystem::temp_directory_path() /
        ("keyrecord_e2e_tests_" + std::to_string(nowCount));
    std::filesystem::remove_all(tempDir);
    std::filesystem::create_directories(tempDir);

    bool ok = true;
    ok = testLegacyV1Rejection(tempDir) && ok;
    ok = testCaptureToHttpEndToEnd(tempDir) && ok;
    ok = testWriterFailureBatchPreservation(tempDir) && ok;

    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    return ok ? 0 : 1;
}
