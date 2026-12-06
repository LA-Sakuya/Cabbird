# SS_路线捕捉（SS_RouteCapture）

アズールプロミリア 日服 PC 版的 Cabbird 插件：奇波星结自动捕捉，移植自 [Kibo](https://github.com/CabbirdAP/Kibo)（AGPL-3.0-only）的捕捉状态机。

- 四种模式：附近、全图、补充图鉴（只抓图鉴未满的）、路线（沿规划好的刷新点循环）。
- 捕捉名单与杀戮名单可同时指定；闪光和特殊个体始终捕捉，不会被击杀。
- 路线规划：按族（可多选进化链）、系别或整张地图，从奇波刷新点目录生成本图站点；也可手动记录点。
- 一轮结束后按设置的刷新时间等待再开始下一轮；连续多轮为空的站点自动跳过；宝箱怪（ミミック）忽略。

适用：游戏日服 1.0.2，Cabbird 1.2.0（插件 ABI v1）。

## 目录

| 路径 | 内容 |
| --- | --- |
| `plugins/RouteCapture/` | 包：manifest、locales、profile、UI 需求文档；`plugin.cpp` 以 `AZUR_ROUTE_CAPTURE` 编译共享源码 |
| `plugins/Capture/` | 共享源码 `plugin.cpp` 与源文案目录 `locales/zh-CN.json` |
| `common/` | 公共静态库：Lua 桥（经游戏 xLua 执行）、IL2CPP 托管调用、贴地传送、刷新点目录 |
| `common/lua/` | 嵌入插件的 Lua 模块：`capture.lua`（捕捉状态机）、`capture_points.lua` |
| `common/data/kibo_points.tsv` | 奇波刷新点目录，由 `tools/gen_kibo_points.py` 从解包的游戏数据生成 |
| `tools/` | 文案同步、文案键检查、Lua 语法检查、刷新点生成脚本 |

## 构建

需要 Windows x64、Visual Studio 2022（MSVC）、CMake 3.25+。SDK 头文件直接取自本仓库根目录（`CABBIRD_ROOT` 默认为上级目录）。

```powershell
cmake -S AzurPlugins -B AzurPlugins/.build
cmake --build AzurPlugins/.build --config RelWithDebInfo --target azur_route_capture
```

产物在 `AzurPlugins/.build/packages/RouteCapture/`。把该文件夹复制到 `<Cabbird 目录>\Cabbird\plugins\RouteCapture\`（不需要 `plugin.lib`、`plugin.exp`、`.pdb`），在插件管理器里启用「SS_路线捕捉」。

修改 `plugins/Capture/locales/zh-CN.json` 后运行 `python -I AzurPlugins/tools/sync_variant_locales.py` 生成包内文案。

## 注意

- 插件不得使用 `thread_local`：Cabbird 拒绝带静态 TLS 的插件映像（unsupported-static-tls）。
- 请勿与 Kibo / RarityScan 的捕捉、其他奇波路线插件或杀戮光环同时运行。
- 文案不使用中文句号「。」（Cabbird i18n 检查规则）。

## 许可

AGPL-3.0-only，与 Cabbird、Kibo 相同。
