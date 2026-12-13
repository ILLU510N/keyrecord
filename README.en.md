# KeyRecord

## License

This project is licensed under the [MIT License](LICENSE). Third-party components retain their respective licenses and copyright notices.

English | [中文](README.md)

KeyRecord is a local, cross-platform keyboard-event recorder and analytics dashboard. It captures physical keystrokes on Windows 10/11, Linux, and macOS through a lock-free ring buffer and physical key state machine, persists them in a compact integer SQLite v2 engine, and serves an embedded zero-dependency web UI.

> This project records keyboard input. Run it only on devices and with data that you are authorized to use, and protect the database file appropriately.

## Highlights

- **Single executable**: Capture daemon and read-only HTTP visualization server live in one `keyrecord` binary (`--server [db_path]` runs headless standalone server mode)
- **Zero-blocking capture pipeline**: Lock-free SPSC ring buffer in global OS hook callbacks; dedicated hook message-pump thread decoupled from the Windows tray UI thread
- **Accurate physical key & combo state machine**: Filters OS auto-repeat events, tracks physical `KeyDown`/`KeyUp` with OS modifier snapshot resynchronization, and records single and multi-modifier shortcuts (`Ctrl+C`, `Ctrl+Shift+S`, `Ctrl+Alt+Delete`) without sticky modifiers after lock screens
- **Compact SQLite v2 storage & in-batch pre-aggregation**: Integer `events` table plus four `WITHOUT ROWID` summary tables (`daily_key`, `daily_hour`, `daily_minute`, `daily_combo`) deliver millisecond queries over multi-year histories
- **Async HTTP server & exact `ETag` caching**: Bounded read-only SQLite connection pool with cached prepared statements, zero-copy embedded assets, write-epoch + `PRAGMA data_version` `ETag` (`304 Not Modified`), and non-blocking Boost.Beast Keep-Alive sessions
- **Zero-dependency frontend**: Native SVG annual calendar heatmap, Pointer Events trend brush, and ETag-backed in-flight request deduplication with no third-party vendor libraries

## Platform Support

| Platform | Capture mechanism | Resident mode |
| --- | --- | --- |
| Windows 10/11 | `WH_KEYBOARD_LL` (dedicated hook thread) | System tray (in-process visualization + autostart toggle + single-instance guard) |
| Linux | `evdev` + `inotify` (`/dev/input` hotplug) | Headless / `systemd` user service |
| macOS | `CGEventTap` + zero-polling `CFRunLoopSource` | Menu bar (in-process visualization + exit) |

## Dependencies

- CMake 3.20+
- A C++20 compiler
- SQLite3
- Boost.Asio and Boost.Beast headers

```powershell
# Windows (vcpkg classic mode)
vcpkg install sqlite3:x64-windows boost-asio[core]:x64-windows boost-beast:x64-windows
```

```bash
# Linux (Debian/Ubuntu)
sudo apt-get install -y ninja-build libsqlite3-dev libboost-dev

# macOS
brew install ninja sqlite boost
```

## Build and Test

On Windows, build the Release package and run Debug tests:

```powershell
pwsh.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

Skip tests for a faster Release build:

```powershell
pwsh.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -SkipTests
```

Using CMake presets (`linux-x64`, `macos-arm64`, or `windows-x64`):

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64-release
cmake --build --preset linux-x64-tests
ctest --preset linux-x64
```

Release archives are generated in `build/`: `keyrecord-windows-x64.zip`, `keyrecord-linux-x64.tar.gz`, and `keyrecord-darwin-arm64.tar.gz`.

## Run

### Background Capture Mode (default)

```powershell
# Windows
.\build\Release\keyrecord.exe
```

```bash
# Linux / macOS
./build/Release/keyrecord
```

On Windows and macOS, choose **Open visualization** from the system tray or menu-bar icon to start the in-process HTTP server on demand and launch your default browser.

On Linux, grant read access to `/dev/input/event*` (for example `sudo usermod -aG input "$USER"`) and optionally install `packaging/keyrecord.service` as a `systemd` user service.

### Standalone Headless Visualization Server (`--server`)

```powershell
.\build\Release\keyrecord.exe --server
.\build\Release\keyrecord.exe --server D:\data\keyrecord.db
```

```bash
./build/Release/keyrecord --server
./build/Release/keyrecord --server ~/.config/keyrecord/keyrecord.db
```

The default listen address is `http://127.0.0.1:3000/`. Remote access must be explicitly configured in `~/.config/keyrecord/config.ini` behind a trusted network boundary.

## Configuration

KeyRecord reads `~/.config/keyrecord/config.ini` (`%USERPROFILE%\.config\keyrecord\config.ini` on Windows). Precedence is: **built-in defaults < `config.ini` < command-line arguments**. See [resources/config.example.ini](resources/config.example.ini).

## SQLite v2 Schema & v1 Migration

KeyRecord v2 (`PRAGMA user_version = 2`) stores compact integer raw rows in `events(id, day, ts_ms, vk)` alongside four `WITHOUT ROWID` pre-aggregated tables (`daily_key`, `daily_hour`, `daily_minute`, `daily_combo`). See [query.sql](query.sql) for SQL query examples.

To upgrade an existing v1 database (`keys` table), run the standalone Python 3 standard-library migration script before starting KeyRecord:

```powershell
# Windows (PowerShell)
# In-place migration (creates a <db>.v1.bak backup automatically)
py .\scripts\migrate_v1_to_v2.py --in-place "$env:USERPROFILE\.config\keyrecord\keyrecord.db"

# Or write to a separate target path
py .\scripts\migrate_v1_to_v2.py "$env:USERPROFILE\.config\keyrecord\old_v1.db" "$env:USERPROFILE\.config\keyrecord\keyrecord.db"
```

```bash
# Linux / macOS
# In-place migration (creates a <db>.v1.bak backup automatically)
python3 scripts/migrate_v1_to_v2.py --in-place ~/.config/keyrecord/keyrecord.db

# Or write to a separate target path
python3 scripts/migrate_v1_to_v2.py ~/.config/keyrecord/old_v1.db ~/.config/keyrecord/keyrecord.db
```
