#!/usr/bin/env python3
"""Offline migration tool from KeyRecord SQLite v1 (keys table) to compact v2 schema."""

from __future__ import annotations

import argparse
import datetime
import os
import shutil
import sqlite3
import sys
from collections import defaultdict
from pathlib import Path

MODIFIER_BITS = {
    17: 1,   # Ctrl
    162: 1,  # LeftCtrl
    163: 1,  # RightCtrl
    16: 2,   # Shift
    160: 2,  # LeftShift
    161: 2,  # RightShift
    18: 4,   # Alt
    164: 4,  # LeftAlt
    165: 4,  # RightAlt
    91: 8,   # LeftWin
    92: 8,   # RightWin
}

V2_SCHEMA_SQL = """
CREATE TABLE events (
    id    INTEGER PRIMARY KEY,
    day   INTEGER NOT NULL,
    ts_ms INTEGER NOT NULL,
    vk    INTEGER NOT NULL
);

CREATE TABLE daily_key (
    day   INTEGER NOT NULL,
    vk    INTEGER NOT NULL,
    count INTEGER NOT NULL,
    PRIMARY KEY (day, vk)
) WITHOUT ROWID;

CREATE TABLE daily_hour (
    day   INTEGER NOT NULL,
    hour  INTEGER NOT NULL,
    count INTEGER NOT NULL,
    PRIMARY KEY (day, hour)
) WITHOUT ROWID;

CREATE TABLE daily_minute (
    day    INTEGER NOT NULL,
    minute INTEGER NOT NULL,
    count  INTEGER NOT NULL,
    PRIMARY KEY (day, minute)
) WITHOUT ROWID;

CREATE TABLE daily_combo (
    day   INTEGER NOT NULL,
    mods  INTEGER NOT NULL,
    vk    INTEGER NOT NULL,
    count INTEGER NOT NULL,
    PRIMARY KEY (day, mods, vk)
) WITHOUT ROWID;
"""


def parse_day_int(date_text: str | None, local_dt: datetime.datetime) -> int:
    if isinstance(date_text, str) and len(date_text) == 10 and date_text[4] == "-" and date_text[7] == "-":
        try:
            year = int(date_text[0:4])
            month = int(date_text[5:7])
            day = int(date_text[8:10])
            if 1 <= year <= 9999 and 1 <= month <= 12 and 1 <= day <= 31:
                return year * 10000 + month * 100 + day
        except ValueError:
            pass
    return local_dt.year * 10000 + local_dt.month * 100 + local_dt.day


def table_exists(conn: sqlite3.Connection, name: str) -> bool:
    row = conn.execute(
        "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ? LIMIT 1",
        (name,),
    ).fetchone()
    return row is not None


def migrate_database(source_path: Path, target_path: Path) -> int:
    if not source_path.is_file():
        raise RuntimeError(f"Source database does not exist: {source_path}")

    src_conn = sqlite3.connect(str(source_path))
    try:
        user_version = src_conn.execute("PRAGMA user_version;").fetchone()[0]
        has_keys = table_exists(src_conn, "keys")
        if user_version == 2 and not has_keys:
            raise RuntimeError(f"Source database is already v2 (user_version = 2): {source_path}")
        if not has_keys:
            raise RuntimeError(f"Source database does not contain legacy v1 'keys' table: {source_path}")

        target_path.parent.mkdir(parents=True, exist_ok=True)
        if target_path.exists():
            target_path.unlink()

        dst_conn = sqlite3.connect(str(target_path))
        try:
            dst_conn.execute("PRAGMA journal_mode = OFF;")
            dst_conn.execute("PRAGMA synchronous = OFF;")
            dst_conn.executescript(V2_SCHEMA_SQL)

            daily_key: dict[tuple[int, int], int] = defaultdict(int)
            daily_hour: dict[tuple[int, int], int] = defaultdict(int)
            daily_minute: dict[tuple[int, int], int] = defaultdict(int)
            daily_combo: dict[tuple[int, int, int], int] = defaultdict(int)

            pending_mods = 0
            last_mod_sec: int | None = None
            migrated_events = 0

            cursor = src_conn.execute(
                "SELECT timestamp, date, hour, vk_code FROM keys "
                "WHERE timestamp IS NOT NULL AND vk_code IS NOT NULL "
                "ORDER BY id"
            )

            with dst_conn:
                while True:
                    rows = cursor.fetchmany(10000)
                    if not rows:
                        break

                    event_batch: list[tuple[int, int, int]] = []
                    for raw_ts, raw_date, raw_hour, raw_vk in rows:
                        ts_val = int(raw_ts)
                        if abs(ts_val) >= 10**12:
                            ts_ms = ts_val
                            ts_sec = ts_val // 1000
                        else:
                            ts_sec = ts_val
                            ts_ms = ts_val * 1000

                        vk = int(raw_vk)
                        local_dt = datetime.datetime.fromtimestamp(ts_sec)
                        day_int = parse_day_int(raw_date, local_dt)

                        if raw_hour is not None and 0 <= int(raw_hour) <= 23:
                            hour_int = int(raw_hour)
                        else:
                            hour_int = local_dt.hour
                        minute_int = hour_int * 60 + local_dt.minute

                        event_batch.append((day_int, ts_ms, vk))
                        daily_key[(day_int, vk)] += 1
                        daily_hour[(day_int, hour_int)] += 1
                        daily_minute[(day_int, minute_int)] += 1

                        mod_bit = MODIFIER_BITS.get(vk, 0)
                        if mod_bit != 0:
                            if last_mod_sec is not None and 0 <= (ts_sec - last_mod_sec) <= 1:
                                pending_mods |= mod_bit
                            else:
                                pending_mods = mod_bit
                            last_mod_sec = ts_sec
                        else:
                            if (
                                pending_mods != 0
                                and last_mod_sec is not None
                                and 0 <= (ts_sec - last_mod_sec) <= 1
                                and 0 <= vk <= 255
                            ):
                                daily_combo[(day_int, pending_mods, vk)] += 1
                            pending_mods = 0
                            last_mod_sec = None

                    dst_conn.executemany(
                        "INSERT INTO events(day, ts_ms, vk) VALUES(?, ?, ?)",
                        event_batch,
                    )
                    migrated_events += len(event_batch)

                dst_conn.executemany(
                    "INSERT INTO daily_key(day, vk, count) VALUES(?, ?, ?)",
                    ((day, vk, cnt) for (day, vk), cnt in sorted(daily_key.items())),
                )
                dst_conn.executemany(
                    "INSERT INTO daily_hour(day, hour, count) VALUES(?, ?, ?)",
                    ((day, hr, cnt) for (day, hr), cnt in sorted(daily_hour.items())),
                )
                dst_conn.executemany(
                    "INSERT INTO daily_minute(day, minute, count) VALUES(?, ?, ?)",
                    ((day, mn, cnt) for (day, mn), cnt in sorted(daily_minute.items())),
                )
                dst_conn.executemany(
                    "INSERT INTO daily_combo(day, mods, vk, count) VALUES(?, ?, ?, ?)",
                    ((day, md, vk, cnt) for (day, md, vk), cnt in sorted(daily_combo.items())),
                )
                dst_conn.execute("CREATE INDEX idx_events_day ON events(day);")

            events_total = dst_conn.execute("SELECT COUNT(*) FROM events").fetchone()[0]
            keys_total = dst_conn.execute("SELECT COALESCE(SUM(count), 0) FROM daily_key").fetchone()[0]
            hours_total = dst_conn.execute("SELECT COALESCE(SUM(count), 0) FROM daily_hour").fetchone()[0]
            minutes_total = dst_conn.execute("SELECT COALESCE(SUM(count), 0) FROM daily_minute").fetchone()[0]

            if not (events_total == keys_total == hours_total == minutes_total == migrated_events):
                raise RuntimeError(
                    f"Migration consistency check failed: events={events_total}, "
                    f"daily_key={keys_total}, daily_hour={hours_total}, daily_minute={minutes_total}"
                )

            dst_conn.execute("PRAGMA user_version = 2;")
            dst_conn.execute("PRAGMA journal_mode = WAL;")
            dst_conn.execute("PRAGMA synchronous = NORMAL;")
            dst_conn.commit()
        except Exception:
            dst_conn.close()
            if target_path.exists():
                target_path.unlink()
            raise
        dst_conn.close()
        return migrated_events
    finally:
        src_conn.close()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Migrate a legacy KeyRecord v1 SQLite database (keys table) to v2 compact schema."
    )
    parser.add_argument("source", help="Path to the existing v1 SQLite database")
    parser.add_argument(
        "target",
        nargs="?",
        help="Output path for the v2 database (omit with --in-place to replace source safely)",
    )
    parser.add_argument(
        "--in-place",
        action="store_true",
        help="Replace source database in place after creating a <source>.v1.bak backup",
    )
    parser.add_argument(
        "--force",
        action="store_true",
        help="Overwrite target database if it already exists",
    )
    args = parser.parse_args(argv)

    source_path = Path(args.source).resolve()
    in_place = args.in_place or (args.target is None)

    try:
        if in_place:
            if args.target is not None and Path(args.target).resolve() != source_path:
                parser.error("Do not pass a separate target path together with --in-place")
            temp_target = source_path.with_name(source_path.name + ".v2.tmp")
            backup_path = source_path.with_name(source_path.name + ".v1.bak")
            if backup_path.exists() and not args.force:
                raise RuntimeError(
                    f"Backup file already exists: {backup_path} (pass --force to overwrite backup)"
                )
            migrated = migrate_database(source_path, temp_target)
            shutil.copy2(source_path, backup_path)
            for suffix in ("-wal", "-shm"):
                sidecar = Path(str(source_path) + suffix)
                if sidecar.exists():
                    sidecar.unlink()
            os.replace(temp_target, source_path)
            print(
                f"Migrated {migrated} key events in place: {source_path} (backup: {backup_path})"
            )
        else:
            target_path = Path(args.target).resolve()
            if target_path == source_path:
                raise RuntimeError("Target path equals source path; pass --in-place to replace source")
            if target_path.exists() and not args.force:
                raise RuntimeError(
                    f"Target database already exists: {target_path} (pass --force to overwrite)"
                )
            migrated = migrate_database(source_path, target_path)
            print(f"Migrated {migrated} key events: {source_path} -> {target_path}")
        return 0
    except Exception as exc:
        print(f"Migration failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
