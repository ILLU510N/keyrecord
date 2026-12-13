# Visualize 静态资源目录

当前 `visualize/` 目录只保留会被 C++ 单一可执行文件 `keyrecord` 内嵌的零外部依赖原生前端资源。

## 当前目录职责

- `public/`
  - `index.html`、`css/style.css` 与 `js/` 下的原生前端脚本（无任何第三方 `vendor/` 依赖）。

## 运行方式

在桌面端可直接通过 Windows 系统托盘或 macOS 状态栏菜单点击 **Open visualization** 按需启动进程内可视化服务；也可在命令行以无头模式独立启动：

```powershell
pwsh.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File .\build.ps1
.\build\Release\keyrecord.exe --server
```

默认访问地址为 `http://127.0.0.1:3000/`，默认读取 `%USERPROFILE%\.config\keyrecord\keyrecord.db`。

## 归档位置

旧的 Node.js 可视化服务端及其历史文档已移到：

```text
archive/node-server/visualize/
```
