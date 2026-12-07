# Azur 插件（日服）

アズールプロミリア 日服 PC 版的 Cabbird 插件，功能移植自 [Kibo](https://github.com/CabbirdAP/Kibo)（AGPL-3.0-only）。

适用：游戏日服 1.0.2，Cabbird 1.2.0（插件 ABI v1）。

## 插件

### SS_路线捕捉（SS_RouteCapture）

奇波星结自动捕捉，基于 Kibo 的捕捉状态机。

- 四种模式：附近、全图、补充图鉴（只抓图鉴未满的）、路线（沿规划好的刷新点循环）。
- 捕捉名单与杀戮名单可同时指定，按物种 ID 匹配（名单里的名字经刷新点目录换成物种 ID，与客户端语言无关）；
  闪光和特殊个体始终捕捉，不会被击杀；稀有种（奇波阶别 8 以上，如 星云伊欧、绒心布里尼）同样按特殊个体处理。
- 凶兽（敌人表里没有对应奇波、客户端也判定不能星结的纯敌怪，如 谜狼）在所有模式下都不会被当成捕捉目标。
- 单次捕捉上限：从点「开始」算起抓满设定数量后自动停止（0 为不限）。
- 放生与制卡（默认关闭）：自动放生本次新捕捉到的、不是闪光/异色/星彩/稀有种且六项资质没有一项达到 S 的奇波
  （锁定、喂过果子、在岗、绑定角色的保留，走游戏自己的放生请求，不弹返还素材窗口）；星结卡少于设定数量时用快速生产自动补齐。
- 各模式抓什么：附近 / 全图 / 路线只抓捕捉名单里的（附近模式名单为空时只抓闪光和特殊个体）；
  补充图鉴抓图鉴未满 5 只的；杀戮名单里的奇波在所有模式下都只杀不抓。
- 路线规划：按族（可多选进化链）、系别或整张地图，从奇波刷新点目录生成本图站点；也可手动记录点。
- 一轮结束后按设置的刷新时间等待再开始下一轮（从每轮开始时计时）；连续多轮为空的站点自动跳过（击杀或捕捉过的站点不算空）；宝箱怪（ミミック）忽略。
- 到点后先等落地判断时间过去、奇波载入完再开始击杀，本站目标处理完立即前往下一站。
- 击杀：每次攻击的段数可调（1～64），正在死亡的奇波不会再被当成目标；运行时可隐藏伤害数字（停止后恢复）。
- 到点后等待加载的时间、落地判断时间、扫描耗时上限和间隔都可在设置里调整，适应不同性能的电脑。
- 日志写入 `<Cabbird 目录>\Cabbird\logs\cabbird-runtime.jsonl`（搜索 `SS_RouteCapture`），运行时每分钟记录一次耗时（`perf tick` / `perf lua`）。

### SS_自动采集（SS_AutoCollect）

依次贴地传送到宝箱、采集物、奇波蛋和星瞳，途中自动范围采集，并可开启杀戮光环。

- 目标：按类别勾选（宝箱、采集物、奇波蛋、星瞳等），每次前往最近的未访问目标，包括每日随机刷新的宝箱。
- 奇波蛋：使用服务器的动态对象列表判断哪些刷新位置当前有蛋，空位置直接跳过。
- 范围采集：到站后自动拾取范围内的采集物和宝箱。
- 杀戮光环：可调半径、每轮目标数、间隔和单个目标的最大伤害段数；闪光、特殊个体和稀有种（奇波阶别 8 以上）默认不打。
- 宝箱怪（ミミック）忽略。

> **已知问题**：奇波蛋和每日宝箱可能存在问题（可能前往已经没有蛋的位置、漏掉部分蛋，或无法打开每日随机宝箱）。

### SS_自动石磨（SS_AutoMill）

把背包里的农作物自动排进石磨，做成面粉、酱等石磨产物（不含矿石粉），队列全部完成后一次领取再继续下单。

- 两种模式：手动指定作物和数量；或按黑名单 / 白名单，把名单允许的作物全部做掉，可设每种作物保留数量。
- 家园物品页：列出背包里的家园物品名称与 ID。
- 检查间隔和下单确认等待时间可在设置里调整。

### SS_战斗（SS_Combat）

- 无敌：角色不受伤害。
- 隐身：敌人不主动发现角色。
- 倍攻：每次命中的总段数可调（1～1024），额外段与原伤害相同，不改单段数值（Hook 游戏自身的伤害执行，入口地址由 `profile/` 校验）。
- 技能无冷却：清除技能冷却，充能次数和能量保持满值。
- 杀戮光环：可调半径、每轮目标数、间隔和单个目标的最大伤害段数；闪光、特殊个体和稀有种（奇波阶别 8 以上）默认不打。

### SS_传送（SS_Teleport）

- 坐标传送（可贴地）、保存当前位置为传送点；贴地传送会等待地形加载后落地。
- 地图传送：打开大地图，鼠标指向目的地后按热键传送。
- 自动探索：依次前往传送点、星瞳、宝箱、解谜、书籍与语音，可只解锁传送点，完成后可领取探索奖励。
- 雷达：检索全图的野生奇波蛋和闪光/异色奇波，可传送到最近结果；传送巡查会依次经过本图的敌对奇波区域，让远处的特殊奇波同步后再检索。
- 奇波遍历：按族、系别或整张地图规划刷新点路线，手动或自动逐点传送，可定时重复。
- 任务传送：传送到当前追踪任务的位置。
- 采集目标：按宝箱、解谜与星瞳、采集物、奇波蛋、怪物、传送点等分类逐个传送，可自动遍历。
- 坐标轮询：按顺序循环传送到一组自定义坐标。

## 直接使用

仓库根目录的 `plugins/RouteCapture/`、`plugins/AutoCollect/`、`plugins/Combat/`、`plugins/Teleport/` 和 `plugins/AutoMill/` 是编译好的插件包（manifest、plugin.dll、locales、profile）。
把需要的文件夹复制到 `<Cabbird 目录>\Cabbird\plugins\` 下，在插件管理器里启用即可。

- SS_路线捕捉 请勿与 Kibo / RarityScan 的捕捉、其他奇波路线插件或杀戮光环同时运行。
- SS_传送 的自动探索、遍历、轮询会持续传送角色，请勿与 SS_路线捕捉、SS_自动采集 同时运行。
- SS_自动采集 和 SS_战斗 都带杀戮光环，同一时间只开其中一个，也不要与 Kibo、Cabbird KillAura 等其他杀戮光环同时开启。

## 源码目录（AzurPlugins/）

| 路径 | 内容 |
| --- | --- |
| `plugins/RouteCapture/` | 包：manifest、locales、profile、UI 需求文档；`plugin.cpp` 以 `AZUR_ROUTE_CAPTURE` 编译共享源码 `plugins/Capture/plugin.cpp` |
| `plugins/Capture/` | 捕捉共享源码与源文案目录 `locales/zh-CN.json` |
| `plugins/AutoCollect/` | 包：manifest、locales、profile、UI 需求文档；`plugin.cpp` 以 `AZUR_FARM_COLLECT` 编译共享源码 `plugins/Farm/farm.inc` |
| `plugins/Farm/` | 采集共享源码与源文案目录 `locales/zh-CN.json` |
| `plugins/Combat/` | 包与源码：无敌、隐身、倍攻、技能无冷却、杀戮光环；倍攻的 Hook 入口在 `profile/compatibility.profile.json` |
| `plugins/Teleport/` | 包与源码：坐标/传送点/地图传送、自动探索、雷达与巡查、奇波遍历、任务传送、采集目标、坐标轮询 |
| `plugins/AutoMill/` | 包与源码：石磨自动制作与领取、家园物品列表 |
| `common/` | 公共静态库：Lua 桥（经游戏 xLua 执行）、IL2CPP 托管调用、贴地传送、刷新点目录 |
| `common/lua/` | 嵌入插件的 Lua 模块：`capture.lua`、`capture_points.lua`（捕捉），`collect.lua`、`egg_points.lua`、`pickup.lua`（采集），`aura.lua`（杀戮光环，采集与战斗共用），`exploration.lua`、`tasks.lua`、`utilities.lua`（传送），`mill.lua`（石磨） |
| `common/data/kibo_points.tsv` | 奇波刷新点目录，由 `tools/gen_kibo_points.py` 从解包的游戏数据生成 |
| `common/data/home_items.tsv` | 家园物品名称与 ID，由 `tools/gen_home_items.py` 从解包的游戏数据生成 |
| `tools/` | 文案同步、文案键检查、Lua 语法检查、刷新点与奇波蛋位置生成脚本 |

## 构建

需要 Windows x64、Visual Studio 2022（MSVC）、CMake 3.25+。SDK 头文件直接取自本仓库（`CABBIRD_ROOT` 默认为上级目录）。

```powershell
cmake -S AzurPlugins -B AzurPlugins/.build
cmake --build AzurPlugins/.build --config RelWithDebInfo --target azur_route_capture azur_auto_collect azur_combat azur_teleport azur_auto_mill
```

产物在 `AzurPlugins/.build/packages/<包名>/`，使用时不需要 `plugin.lib`、`plugin.exp`、`.pdb`。

修改 `plugins/Capture/locales/zh-CN.json` 或 `plugins/Farm/locales/zh-CN.json` 后，运行 `python -I AzurPlugins/tools/sync_variant_locales.py` 生成包内文案。

## 注意

- 插件不得使用 `thread_local`：Cabbird 拒绝带静态 TLS 的插件映像（unsupported-static-tls）。
- 文案不使用中文句号「。」（Cabbird i18n 检查规则）。
- 游戏版本更新后可能需要同步更新。

## 许可

AGPL-3.0-only，与 Cabbird、Kibo 相同。
