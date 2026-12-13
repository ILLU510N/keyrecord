# KeyRecord - 跨平台键盘按键记录与可视化工具

## 开源协议

本项目采用 [MIT 协议](LICENSE)。第三方组件保留各自的协议和版权声明。

[English](README.en.md) | 中文

在 Windows 10/11、Linux 和 macOS 上本地记录键盘事件，通过无锁环形队列与物理按键状态机写入紧凑整型 SQLite v2 数据库，并通过内嵌的零第三方依赖 Web 页面展示按键统计与键盘热力图。

![KeyRecord 前端展示](doc/frontend.png)

> 本项目会记录键盘输入。请仅在你拥有设备和数据使用权限的环境中运行，并妥善保护数据库文件。

## 功能特性

- **单一可执行文件**：采集端与只读可视化 HTTP 服务合并为单一 `keyrecord` 二进制，无跨进程守护负担
- **零阻塞采集链路**：操作系统钩子回调仅通过无锁单生产者单消费者（SPSC）定长环形缓冲区入队原始事件；Windows 独立高优先级钩子线程与托盘 UI 线程解耦
- **精确物理按键与组合键状态机**：统一过滤操作系统长按自动连发（Auto-Repeat），基于真实按下/释放与系统修饰键快照精确识别单修饰键与多修饰键组合（如 `Ctrl+C`、`Ctrl+Shift+S`），免疫锁屏导致的修饰键粘滞
- **紧凑 SQLite v2 预聚合引擎**：批内内存合并更新紧凑 `events` 流水表与 4 张 `WITHOUT ROWID` 整数主键预聚合表（`daily_key`、`daily_hour`、`daily_minute`、`daily_combo`），千万级历史记录查询数毫秒返回
- **高并发异步可视化服务**：有界只读连接池 + 预编译语句复用 + 写入代数/SQLite `data_version` 精确强 `ETag`（`304 Not Modified`）+ 全异步非阻塞 Boost.Beast 会话 + 零拷贝内嵌静态资源
- **零外部依赖原生前端**：移除全部第三方 vendor 脚本，原生 SVG 实现年度日历热力图、趋势水平刷选与输入速度折线图
- **多端原生适配**：
  - Windows：`WH_KEYBOARD_LL`、系统托盘菜单（按需打开可视化、开机自启动开关）、单实例互斥与宽字符 UTF-8 中文路径支持
  - Linux：`evdev` + `inotify` `/dev/input` 热插拔自动发现与断连守护、自管道零轮询唤醒、`systemd` 用户服务
  - macOS：`CGEventTap`、`CFRunLoopSource` + GCD 信号源零轮询低功耗驻留、菜单栏一键打开可视化

## 依赖

- CMake 3.20+
- 支持 C++20 的编译器
- SQLite3
- Boost.Asio 与 Boost.Beast 头文件

```powershell
# Windows（vcpkg classic 模式）
vcpkg install sqlite3:x64-windows boost-asio[core]:x64-windows boost-beast:x64-windows
```

```bash
# Linux (Debian/Ubuntu)
sudo apt-get install -y ninja-build libsqlite3-dev libboost-dev

# macOS
brew install ninja sqlite boost
```

## 项目结构

```text
src/
  main.cpp                    # 单一可执行入口（默认采集常驻 / --server 独立可视化服务）
  tray_app.*                  # 采集常驻生命周期与 Windows 单实例互斥保护
  app_config.*                # UTF-8 路径互转、INI 配置解析、CLI 参数优先级与 URL 构造
  key_metadata.*              # 单一 256 项编译期键位元数据表（键名、分区、手别、修饰位、坐标）
  key_event_writer.*          # 无锁 SPSC 环形缓冲区、256 位物理按键状态机与 SQLite v2 批内预聚合写入
  embedded_resources.*        # 编译期静态资源索引、固定 ETag 与 MIME 识别
  visualization_service.*     # 只读连接池、11 个 /api/* 预编译查询、版本化 ETag/LRU 与 HTTP 路由
  server.*                    # 全异步 Boost.Asio/Beast HTTP 服务与进程内按需可视化控制器
  platform/                   # Windows / Linux / macOS 原生采集、托盘/菜单栏、键码归一化与自启动
  tests/                      # 高层行为测试与百倍性能基准测试
scripts/
  migrate_v1_to_v2.py         # 离线 v1 (keys 表) -> v2 紧凑数据库无损迁移脚本
cmake/
  GenerateEmbeddedResources.cmake
  PackageRelease.cmake
visualize/public/
  index.html css/ js/         # 零第三方依赖原生前端静态资源
```

## 编译与测试

Windows 一键构建发布归档并运行 Debug 测试：

```powershell
pwsh.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
```

仅构建发布包、跳过测试：

```powershell
pwsh.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -SkipTests
```

显式指定 Boost 头文件根目录：

```powershell
pwsh.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -BoostIncludeDir C:\path\to\boost
```

使用 CMake Presets（Linux 示例，macOS 将 `linux-x64` 替换为 `macos-arm64`，Windows 替换为 `windows-x64`）：

```bash
cmake --preset linux-x64
cmake --build --preset linux-x64-release   # 生成 build/keyrecord-linux-x64.tar.gz
cmake --build --preset linux-x64-tests
ctest --preset linux-x64
```

生成产物位于 `build/`：`keyrecord-windows-x64.zip`、`keyrecord-linux-x64.tar.gz`、`keyrecord-darwin-arm64.tar.gz`（均包含单一 `keyrecord` 可执行文件、`config.example.ini` 与 `migrate_v1_to_v2.py`）。

## 运行

### 1. 后台采集与桌面常驻模式（默认无参数）

```powershell
# Windows（静默后台系统托盘，或双击 start.vbs）
.\build\Release\keyrecord.exe
```

```bash
# Linux / macOS
./build/Release/keyrecord
```

- **Windows / macOS**：在系统托盘或菜单栏点击 **Open visualization**，当前进程会在独立后台管理线程按需启动只读 HTTP 服务并异步唤起默认浏览器。
- **Linux**：采集端读取 `/dev/input/event*` 并通过 `inotify` 自动监听外接/蓝牙键盘热插拔。将运行用户加入 `input` 组并可注册为 `systemd` 用户服务：

```bash
sudo usermod -aG input "$USER"
install -Dm755 build/Release/keyrecord ~/.local/bin/keyrecord
install -Dm644 packaging/keyrecord.service ~/.config/systemd/user/keyrecord.service
systemctl --user daemon-reload
systemctl --user enable --now keyrecord.service
```

- **macOS**：首次运行需在“系统设置 > 隐私与安全性 > 输入监控”中授权 `keyrecord` 并重启进程。

### 2. 独立无头可视化服务模式（`--server`）

在 Linux 无桌面环境、远程服务器或命令行脚本中，可通过 `--server [db_path]` 以前台只读模式独立托管可视化 HTTP 服务（支持 `SIGINT`/`SIGTERM` 优雅停机）：

```powershell
# Windows
.\build\Release\keyrecord.exe --server
.\build\Release\keyrecord.exe --server D:\data\keyrecord.db
```

```bash
# Linux / macOS
./build/Release/keyrecord --server
./build/Release/keyrecord --server ~/.config/keyrecord/keyrecord.db
```

默认监听 `http://127.0.0.1:3000/`。远程访问必须在 `config.ini` 中显式修改监听地址并提供可信网络边界。

## 配置文件（可选）

程序自动读取 `~/.config/keyrecord/config.ini`（Windows 下为 `%USERPROFILE%\.config\keyrecord\config.ini`）。优先级为：**内置默认值 < `config.ini` < 命令行参数**。

```ini
[server]
address = 127.0.0.1
port    = 3000

[storage]
db_path = D:/data/keyrecord/keyrecord.db
# db_dir = D:/data/keyrecord
```

## 开机自启动（Windows）

右键 Windows 系统托盘图标，点击 **Start with Windows** 即可切换当前用户 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` 下的 `KeyRecord` 自启动项。当注册表状态异常时菜单项会自动置灰防止误覆盖。

## SQLite v2 数据库结构与 v1 数据迁移

### 紧凑整型 v2 Schema（`PRAGMA user_version = 2`）

```sql
CREATE TABLE events (
    id    INTEGER PRIMARY KEY,
    day   INTEGER NOT NULL, -- 本地日期整型 YYYYMMDD，如 20261212
    ts_ms INTEGER NOT NULL, -- Unix 毫秒时间戳
    vk    INTEGER NOT NULL  -- 归一化 Windows VK (0..255)
);
CREATE INDEX idx_events_day ON events(day);

CREATE TABLE daily_key (
    day   INTEGER NOT NULL,
    vk    INTEGER NOT NULL,
    count INTEGER NOT NULL,
    PRIMARY KEY (day, vk)
) WITHOUT ROWID;

CREATE TABLE daily_hour (
    day   INTEGER NOT NULL,
    hour  INTEGER NOT NULL, -- 0..23
    count INTEGER NOT NULL,
    PRIMARY KEY (day, hour)
) WITHOUT ROWID;

CREATE TABLE daily_minute (
    day    INTEGER NOT NULL,
    minute INTEGER NOT NULL, -- 0..1439
    count  INTEGER NOT NULL,
    PRIMARY KEY (day, minute)
) WITHOUT ROWID;

CREATE TABLE daily_combo (
    day   INTEGER NOT NULL,
    mods  INTEGER NOT NULL, -- 1=Ctrl, 2=Shift, 4=Alt, 8=Win
    vk    INTEGER NOT NULL,
    count INTEGER NOT NULL,
    PRIMARY KEY (day, mods, vk)
) WITHOUT ROWID;
```

常用 SQL 示例参见 [query.sql](query.sql)。

### 从旧版 v1（`keys` 表）迁移

为保护历史数据，新版程序检测到未迁移的 v1 数据库时会拒绝直接混写并提示运行离线迁移脚本（仅依赖 Python 3 标准库）：

```powershell
# Windows（PowerShell）
# 原地安全升级（自动生成 keyrecord.db.v1.bak 备份）
py .\scripts\migrate_v1_to_v2.py --in-place "$env:USERPROFILE\.config\keyrecord\keyrecord.db"

# 或输出到新文件
py .\scripts\migrate_v1_to_v2.py "$env:USERPROFILE\.config\keyrecord\old_v1.db" "$env:USERPROFILE\.config\keyrecord\keyrecord.db"
```

```bash
# Linux / macOS
# 原地安全升级（自动生成 keyrecord.db.v1.bak 备份）
python3 scripts/migrate_v1_to_v2.py --in-place ~/.config/keyrecord/keyrecord.db

# 或输出到新文件
python3 scripts/migrate_v1_to_v2.py ~/.config/keyrecord/old_v1.db ~/.config/keyrecord/keyrecord.db
```
