#include "key_event_writer.h"

#include "key_metadata.h"
#include "platform/platform_util.h"
#include "platform/virtual_keys.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <exception>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace keyrecord {
namespace {

constexpr std::size_t RING_CAPACITY = 16384;
constexpr std::size_t RING_MASK = RING_CAPACITY - 1;
constexpr std::size_t BATCH_TRIGGER_SIZE = 100;
constexpr std::size_t MAX_BATCH_DRAIN = 512;
constexpr auto FLUSH_INTERVAL = std::chrono::seconds(1);
constexpr int MAX_WRITE_ATTEMPTS = 3;
constexpr auto WRITE_RETRY_DELAY = std::chrono::milliseconds(100);
constexpr std::int64_t IDLE_RESYNC_MS = 5000;

enum WaitMode : int { kWaitNone = 0, kWaitAny = 1, kWaitBatch = 2 };

struct PreparedEvent {
    std::int64_t tsMs = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    std::uint8_t vk = 0;
    std::uint8_t comboMods = 0;
};

class PhysicalKeyStateMachine {
public:
    struct RecordedKey {
        std::int64_t timestampMs;
        std::uint8_t vk;
        std::uint8_t comboMods;
    };

    void reset() noexcept {
        heldKeys_.reset();
        activeMods_ = 0;
        lastEventMs_ = 0;
        hasLastEvent_ = false;
    }

    std::optional<RecordedKey> transition(const RawKeyEvent& raw) noexcept {
        if (raw.vkCode == 0 || raw.vkCode > 255) return std::nullopt;
        const auto vk = static_cast<std::uint8_t>(raw.vkCode);

        if (!hasLastEvent_ ||
            (raw.timestampMs - lastEventMs_ > IDLE_RESYNC_MS) ||
            (raw.timestampMs < lastEventMs_ - IDLE_RESYNC_MS)) {
            heldKeys_.reset();
            activeMods_ = 0;
        }
        lastEventMs_ = raw.timestampMs;
        hasLastEvent_ = true;

        if (raw.osModsAuthoritative) {
            const auto snap = static_cast<std::uint8_t>(raw.osModsSnapshot & 0x0F);
            activeMods_ = snap;
            if ((snap & kModCtrl) == 0) {
                heldKeys_.reset(vk::Control);
                heldKeys_.reset(vk::LControl);
                heldKeys_.reset(vk::RControl);
            }
            if ((snap & kModShift) == 0) {
                heldKeys_.reset(vk::Shift);
                heldKeys_.reset(vk::LShift);
                heldKeys_.reset(vk::RShift);
            }
            if ((snap & kModAlt) == 0) {
                heldKeys_.reset(vk::Menu);
                heldKeys_.reset(vk::LMenu);
                heldKeys_.reset(vk::RMenu);
            }
            if ((snap & kModWin) == 0) {
                heldKeys_.reset(vk::LWin);
                heldKeys_.reset(vk::RWin);
            }
        }

        if (!raw.isDown) {
            heldKeys_.reset(vk);
            if (isModifierKey(vk) && !raw.osModsAuthoritative) {
                activeMods_ = recomputeMods();
            }
            return std::nullopt;
        }
        if (heldKeys_.test(vk)) return std::nullopt;

        heldKeys_.set(vk);
        if (const std::uint8_t modBit = getModifierMask(vk); modBit != kModNone) {
            if (!raw.osModsAuthoritative) activeMods_ |= modBit;
            return RecordedKey{raw.timestampMs, vk, 0};
        }
        return RecordedKey{raw.timestampMs, vk, activeMods_};
    }

private:
    std::uint8_t recomputeMods() const noexcept {
        std::uint8_t m = 0;
        if (heldKeys_.test(vk::Control) || heldKeys_.test(vk::LControl) || heldKeys_.test(vk::RControl)) m |= kModCtrl;
        if (heldKeys_.test(vk::Shift) || heldKeys_.test(vk::LShift) || heldKeys_.test(vk::RShift)) m |= kModShift;
        if (heldKeys_.test(vk::Menu) || heldKeys_.test(vk::LMenu) || heldKeys_.test(vk::RMenu)) m |= kModAlt;
        if (heldKeys_.test(vk::LWin) || heldKeys_.test(vk::RWin)) m |= kModWin;
        return m;
    }

    std::bitset<256> heldKeys_;
    std::uint8_t activeMods_ = 0;
    std::int64_t lastEventMs_ = 0;
    bool hasLastEvent_ = false;
};

alignas(64) std::atomic<std::uint64_t> ringHead{0};
alignas(64) std::atomic<std::uint64_t> ringTail{0};
std::array<RawKeyEvent, RING_CAPACITY> ringBuffer{};

std::atomic<bool> acceptingEvents{false};
std::atomic<bool> stopRequested{false};
std::atomic<int> waitMode{kWaitNone};
std::counting_semaphore<RING_CAPACITY> wakeSemaphore{0};
std::atomic<WriterState> currentWriterState{WriterState::Stopped};
std::atomic<std::uint64_t> globalWriteEpoch{1};

std::mutex lifecycleMutex;
std::thread writerThread;
WriterFailureCallback writerFailureCallback;
std::string lastWriterError;
std::string preservedBatchDbPath;
std::vector<PreparedEvent> preservedBatch;
PhysicalKeyStateMachine stateMachine;

sqlite3* db = nullptr;
std::array<sqlite3_stmt*, 5> writeStmts{};

void setWriterError(std::string message) {
    debugLog("KeyRecord: " + message + "\n");
    lastWriterError = std::move(message);
}

bool execSQL(const char* sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        std::string msg = error ? error : (db ? sqlite3_errmsg(db) : "sqlite exec error");
        sqlite3_free(error);
        setWriterError("SQL execution failed: " + msg);
        return false;
    }
    return true;
}

bool queryScalarInt(const char* sql, int& outValue) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    const bool ok = (sqlite3_step(stmt) == SQLITE_ROW);
    if (ok) outValue = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return ok;
}

void closeDB() {
    for (auto*& stmt : writeStmts) {
        if (stmt) {
            sqlite3_finalize(stmt);
            stmt = nullptr;
        }
    }
    if (db) {
        sqlite3_close(db);
        db = nullptr;
    }
}

bool initDB(const std::string& dbPath, std::string* errorMessage) {
    auto failWith = [&](std::string msg) {
        setWriterError(msg);
        if (errorMessage) *errorMessage = std::move(msg);
        return false;
    };

    std::string dirError;
    if (!ensureParentDirectoryExists(dbPath, &dirError)) {
        return failWith("Failed to prepare database directory: " + dirError);
    }

    if (sqlite3_open_v2(
            dbPath.c_str(), &db,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
            nullptr) != SQLITE_OK) {
        const std::string err = db ? sqlite3_errmsg(db) : "unknown error";
        closeDB();
        return failWith("Failed to open database: " + err);
    }

    if (!execSQL("PRAGMA busy_timeout = 3000;")) {
        if (errorMessage) *errorMessage = lastWriterError;
        return false;
    }

    int userVersion = -1;
    int tableCount = -1;
    if (!queryScalarInt("PRAGMA user_version;", userVersion) ||
        !queryScalarInt("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%';", tableCount)) {
        return failWith("Failed to inspect database metadata: " + std::string(sqlite3_errmsg(db)));
    }

    if (userVersion == 0 && tableCount == 0) {
        if (!execSQL("PRAGMA journal_mode = WAL;") ||
            !execSQL("PRAGMA synchronous = NORMAL;") ||
            !execSQL(
                "BEGIN IMMEDIATE TRANSACTION;"
                "CREATE TABLE events (id INTEGER PRIMARY KEY, day INTEGER NOT NULL, ts_ms INTEGER NOT NULL, vk INTEGER NOT NULL);"
                "CREATE INDEX idx_events_day ON events(day);"
                "CREATE TABLE daily_key (day INTEGER NOT NULL, vk INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, vk)) WITHOUT ROWID;"
                "CREATE TABLE daily_hour (day INTEGER NOT NULL, hour INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, hour)) WITHOUT ROWID;"
                "CREATE TABLE daily_minute (day INTEGER NOT NULL, minute INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, minute)) WITHOUT ROWID;"
                "CREATE TABLE daily_combo (day INTEGER NOT NULL, mods INTEGER NOT NULL, vk INTEGER NOT NULL, count INTEGER NOT NULL, PRIMARY KEY (day, mods, vk)) WITHOUT ROWID;"
                "PRAGMA user_version = 2;"
                "COMMIT;")) {
            execSQL("ROLLBACK;");
            if (errorMessage) *errorMessage = lastWriterError;
            return false;
        }
    } else if (userVersion != 2) {
        int hasLegacyKeys = 0;
        queryScalarInt("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='keys';", hasLegacyKeys);
        return failWith(hasLegacyKeys > 0
            ? "Legacy v1 database detected; run scripts/migrate_v1_to_v2.py before starting KeyRecord"
            : "Unsupported database schema version (expected user_version = 2)");
    } else if (!execSQL("PRAGMA journal_mode = WAL;") || !execSQL("PRAGMA synchronous = NORMAL;")) {
        if (errorMessage) *errorMessage = lastWriterError;
        return false;
    }

    constexpr std::array<const char*, 5> kSqls{
        "INSERT INTO events(day, ts_ms, vk) VALUES(?, ?, ?)",
        "INSERT INTO daily_key(day, vk, count) VALUES(?, ?, ?) ON CONFLICT(day, vk) DO UPDATE SET count = count + excluded.count",
        "INSERT INTO daily_hour(day, hour, count) VALUES(?, ?, ?) ON CONFLICT(day, hour) DO UPDATE SET count = count + excluded.count",
        "INSERT INTO daily_minute(day, minute, count) VALUES(?, ?, ?) ON CONFLICT(day, minute) DO UPDATE SET count = count + excluded.count",
        "INSERT INTO daily_combo(day, mods, vk, count) VALUES(?, ?, ?, ?) ON CONFLICT(day, mods, vk) DO UPDATE SET count = count + excluded.count",
    };
    for (std::size_t i = 0; i < kSqls.size(); ++i) {
        if (sqlite3_prepare_v2(db, kSqls[i], -1, &writeStmts[i], nullptr) != SQLITE_OK) {
            return failWith("Failed to prepare v2 writer statement: " + std::string(sqlite3_errmsg(db)));
        }
    }
    return true;
}

void mergePackedCounts(std::vector<std::pair<std::uint64_t, std::int64_t>>& items) {
    if (items.empty()) return;
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::size_t out = 0;
    for (std::size_t i = 1; i < items.size(); ++i) {
        if (items[out].first == items[i].first) {
            items[out].second += items[i].second;
        } else {
            items[++out] = items[i];
        }
    }
    items.resize(out + 1);
}

bool stepAndReset(sqlite3_stmt* stmt) {
    const int rc = sqlite3_step(stmt);
    sqlite3_reset(stmt);
    return rc == SQLITE_DONE;
}

bool writePreparedBatch(const std::vector<PreparedEvent>& events) {
    if (events.empty()) return true;

    std::vector<std::pair<std::uint64_t, std::int64_t>> keys, hours, mins, combos;
    keys.reserve(events.size());
    hours.reserve(events.size());
    mins.reserve(events.size());

    for (const auto& ev : events) {
        const auto d = static_cast<std::uint64_t>(static_cast<std::uint32_t>(ev.day));
        keys.emplace_back((d << 16) | ev.vk, 1);
        hours.emplace_back((d << 16) | static_cast<std::uint32_t>(ev.hour), 1);
        mins.emplace_back((d << 16) | static_cast<std::uint32_t>(ev.minute), 1);
        if (ev.comboMods != 0) {
            combos.emplace_back((d << 16) | (static_cast<std::uint64_t>(ev.comboMods) << 8) | ev.vk, 1);
        }
    }
    mergePackedCounts(keys);
    mergePackedCounts(hours);
    mergePackedCounts(mins);
    mergePackedCounts(combos);

    if (!execSQL("BEGIN IMMEDIATE TRANSACTION;")) return false;
    auto rollback = [&]() {
        setWriterError("Database batch write failed: " + std::string(sqlite3_errmsg(db)));
        execSQL("ROLLBACK;");
        return false;
    };

    for (const auto& ev : events) {
        sqlite3_reset(writeStmts[0]);
        if (sqlite3_bind_int(writeStmts[0], 1, ev.day) != SQLITE_OK ||
            sqlite3_bind_int64(writeStmts[0], 2, ev.tsMs) != SQLITE_OK ||
            sqlite3_bind_int(writeStmts[0], 3, ev.vk) != SQLITE_OK ||
            !stepAndReset(writeStmts[0])) {
            return rollback();
        }
    }

    auto upsert2Key = [&](sqlite3_stmt* stmt, const auto& vec) {
        for (const auto& [packed, delta] : vec) {
            sqlite3_reset(stmt);
            if (sqlite3_bind_int(stmt, 1, static_cast<int>(packed >> 16)) != SQLITE_OK ||
                sqlite3_bind_int(stmt, 2, static_cast<int>(packed & 0xFFFFU)) != SQLITE_OK ||
                sqlite3_bind_int64(stmt, 3, delta) != SQLITE_OK ||
                !stepAndReset(stmt)) {
                return false;
            }
        }
        return true;
    };

    if (!upsert2Key(writeStmts[1], keys) ||
        !upsert2Key(writeStmts[2], hours) ||
        !upsert2Key(writeStmts[3], mins)) {
        return rollback();
    }

    for (const auto& [packed, delta] : combos) {
        sqlite3_reset(writeStmts[4]);
        if (sqlite3_bind_int(writeStmts[4], 1, static_cast<int>(packed >> 16)) != SQLITE_OK ||
            sqlite3_bind_int(writeStmts[4], 2, static_cast<int>((packed >> 8) & 0xFFU)) != SQLITE_OK ||
            sqlite3_bind_int(writeStmts[4], 3, static_cast<int>(packed & 0xFFU)) != SQLITE_OK ||
            sqlite3_bind_int64(writeStmts[4], 4, delta) != SQLITE_OK ||
            !stepAndReset(writeStmts[4])) {
            return rollback();
        }
    }

    if (!execSQL("COMMIT;")) {
        execSQL("ROLLBACK;");
        return false;
    }
    globalWriteEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

bool writeBatchWithRetry(const std::vector<PreparedEvent>& events) {
    for (int attempt = 1; attempt <= MAX_WRITE_ATTEMPTS; ++attempt) {
        if (writePreparedBatch(events)) return true;
        const int code = db ? (sqlite3_extended_errcode(db) & 0xFF) : SQLITE_ERROR;
        if (code != SQLITE_BUSY && code != SQLITE_LOCKED) return false;
        if (attempt < MAX_WRITE_ATTEMPTS) std::this_thread::sleep_for(WRITE_RETRY_DELAY * attempt);
    }
    return false;
}

std::size_t ringAvailable() noexcept {
    return static_cast<std::size_t>(
        ringTail.load(std::memory_order_acquire) - ringHead.load(std::memory_order_relaxed));
}

void writerLoop(std::string activeDbPath) {
    std::time_t cachedSec = -1;
    int cachedDay = 0, cachedHour = 0, cachedMin = 0;

    auto drainRing = [&](std::vector<PreparedEvent>& batch, std::size_t maxRaw) {
        const auto head = ringHead.load(std::memory_order_relaxed);
        const auto tail = ringTail.load(std::memory_order_acquire);
        const std::size_t count = std::min(static_cast<std::size_t>(tail - head), maxRaw);
        for (std::size_t i = 0; i < count; ++i) {
            if (const auto rec = stateMachine.transition(ringBuffer[(head + i) & RING_MASK])) {
                const auto sec = static_cast<std::time_t>(
                    rec->timestampMs >= 0 ? (rec->timestampMs / 1000) : ((rec->timestampMs - 999) / 1000));
                if (sec != cachedSec) {
                    std::tm local = {};
                    if (!localTime(local, sec)) continue;
                    cachedSec = sec;
                    cachedDay = (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
                    cachedHour = local.tm_hour;
                    cachedMin = local.tm_hour * 60 + local.tm_min;
                }
                batch.push_back({rec->timestampMs, cachedDay, cachedHour, cachedMin, rec->vk, rec->comboMods});
            }
        }
        if (count > 0) ringHead.store(head + count, std::memory_order_release);
    };

    auto failWriter = [&](std::vector<PreparedEvent>&& failedBatch) {
        acceptingEvents.store(false, std::memory_order_release);
        drainRing(failedBatch, RING_CAPACITY);
        preservedBatch = std::move(failedBatch);
        preservedBatchDbPath = activeDbPath;
        currentWriterState.store(WriterState::Failed, std::memory_order_release);
        stopRequested.store(true, std::memory_order_release);
        debugLog("KeyRecord: Writer entered failed state; capture must stop\n");
        if (writerFailureCallback) writerFailureCallback();
    };

    std::vector<PreparedEvent> batch;
    batch.reserve(MAX_BATCH_DRAIN);

    if (!preservedBatch.empty() && preservedBatchDbPath == activeDbPath) {
        batch.swap(preservedBatch);
        preservedBatchDbPath.clear();
        if (!writeBatchWithRetry(batch)) {
            failWriter(std::move(batch));
            return;
        }
        batch.clear();
    }

    while (true) {
        if (ringAvailable() == 0) {
            if (stopRequested.load(std::memory_order_acquire)) break;
            waitMode.store(kWaitAny, std::memory_order_seq_cst);
            if (!stopRequested.load(std::memory_order_seq_cst) && ringAvailable() == 0) {
                wakeSemaphore.acquire();
            } else {
                waitMode.store(kWaitNone, std::memory_order_relaxed);
            }
            continue;
        }

        const auto deadline = std::chrono::steady_clock::now() + FLUSH_INTERVAL;
        while (!stopRequested.load(std::memory_order_acquire) && ringAvailable() < BATCH_TRIGGER_SIZE) {
            waitMode.store(kWaitBatch, std::memory_order_seq_cst);
            if (stopRequested.load(std::memory_order_seq_cst) || ringAvailable() >= BATCH_TRIGGER_SIZE) {
                waitMode.store(kWaitNone, std::memory_order_relaxed);
                break;
            }
            const bool woken = wakeSemaphore.try_acquire_until(deadline);
            waitMode.store(kWaitNone, std::memory_order_relaxed);
            if (!woken && std::chrono::steady_clock::now() >= deadline) break;
        }

        batch.clear();
        drainRing(batch, stopRequested.load(std::memory_order_acquire) ? RING_CAPACITY : MAX_BATCH_DRAIN);
        if (!batch.empty() && !writeBatchWithRetry(batch)) {
            failWriter(std::move(batch));
            break;
        }
    }
}

} // namespace

bool startWriter(const std::string& dbPath, WriterFailureCallback failureCallback, std::string* errorMessage) {
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    if (errorMessage) errorMessage->clear();
    if (writerThread.joinable()) {
        return currentWriterState.load(std::memory_order_acquire) == WriterState::Running;
    }

    lastWriterError.clear();
    if (preservedBatchDbPath != dbPath) {
        preservedBatch.clear();
        preservedBatchDbPath.clear();
    }
    ringHead.store(0, std::memory_order_relaxed);
    ringTail.store(0, std::memory_order_relaxed);
    while (wakeSemaphore.try_acquire()) {}
    waitMode.store(kWaitNone, std::memory_order_relaxed);
    stopRequested.store(false, std::memory_order_relaxed);
    stateMachine.reset();
    writerFailureCallback = std::move(failureCallback);

    if (!initDB(dbPath, errorMessage)) {
        closeDB();
        writerFailureCallback = {};
        if (currentWriterState.load(std::memory_order_relaxed) != WriterState::Failed) {
            currentWriterState.store(WriterState::Stopped, std::memory_order_release);
        }
        return false;
    }

    currentWriterState.store(WriterState::Running, std::memory_order_release);
    acceptingEvents.store(true, std::memory_order_release);
    try {
        writerThread = std::thread(writerLoop, dbPath);
    } catch (const std::exception& ex) {
        acceptingEvents.store(false, std::memory_order_release);
        currentWriterState.store(WriterState::Stopped, std::memory_order_release);
        setWriterError("Failed to start writer thread: " + std::string(ex.what()));
        if (errorMessage) *errorMessage = lastWriterError;
        writerFailureCallback = {};
        closeDB();
        return false;
    }
    return true;
}

bool enqueueRawKeyEvent(const RawKeyEvent& event) noexcept {
    if (!acceptingEvents.load(std::memory_order_acquire)) return false;

    const auto tail = ringTail.load(std::memory_order_relaxed);
    const auto head = ringHead.load(std::memory_order_acquire);
    if (tail - head >= RING_CAPACITY) {
        if (waitMode.exchange(kWaitNone, std::memory_order_acq_rel) != kWaitNone) {
            wakeSemaphore.release();
        }
        return true;
    }

    ringBuffer[tail & RING_MASK] = event;
    const auto nextTail = tail + 1;
    ringTail.store(nextTail, std::memory_order_release);

    const auto queued = static_cast<std::size_t>(nextTail - head);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    int mode = waitMode.load(std::memory_order_relaxed);
    if (mode == kWaitAny || (mode == kWaitBatch && queued >= BATCH_TRIGGER_SIZE)) {
        if (waitMode.compare_exchange_strong(mode, kWaitNone, std::memory_order_acq_rel)) {
            wakeSemaphore.release();
        }
    }
    return true;
}

bool enqueueKeyEvent(
    KeyCode vkCode,
    std::chrono::system_clock::time_point eventTime,
    bool isDown,
    bool osModsAuthoritative,
    std::uint8_t osModsSnapshot) noexcept {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(eventTime.time_since_epoch()).count();
    return enqueueRawKeyEvent(RawKeyEvent{ms, vkCode, isDown, osModsAuthoritative, osModsSnapshot});
}

void stopWriter() {
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    acceptingEvents.store(false, std::memory_order_release);
    stopRequested.store(true, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (waitMode.exchange(kWaitNone, std::memory_order_acq_rel) != kWaitNone) {
        wakeSemaphore.release();
    }
    if (writerThread.joinable()) writerThread.join();
    closeDB();
    if (currentWriterState.load(std::memory_order_acquire) == WriterState::Running) {
        currentWriterState.store(WriterState::Stopped, std::memory_order_release);
    }
    writerFailureCallback = {};
}

WriterState getWriterState() noexcept {
    return currentWriterState.load(std::memory_order_acquire);
}

std::string getLastWriterError() {
    std::lock_guard<std::mutex> lock(lifecycleMutex);
    return lastWriterError;
}

std::uint64_t getWriteEpoch() noexcept {
    return globalWriteEpoch.load(std::memory_order_acquire);
}

} // namespace keyrecord
