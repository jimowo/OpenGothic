# 在 RG DS 上复测原生 640×480

适用于本仓库固定版本的 OpenGothic、Tempest 和装有 BananaOS 的 RG DS。需要可用的 SSH 密钥、Python 3.12 或更新版本、已部署的游戏和中文副屏资源。运行前让掌机停留在系统游戏列表。测试会占用两个屏幕，正常退出后由系统恢复 GPU 和调速器。

正式版 v0.3.1 默认使用 60 FPS 上限和垂直同步，无需安装测试程序。`build/native45` 和 `-QA45` 沿用最初优化计划的名称。普通构建写入 `stage`，测试程序默认解除限帧。

## 60 Hz 翻页短测

完成下方的构建准备后，使用 `--candidate --cap60` 按正式版的节奏检查翻页。以下命令会安装独立的测试入口并在结束后移除。

```powershell
$prefix = 'sync60-' + (Get-Date -Format yyyyMMddHHmmss)
python port/qa45.py --install --prefix $prefix --routes tower --candidate --cap60 --seconds 32 --finish
if ($LASTEXITCODE) { throw 'Replay or cleanup failed' }
python port/measure.py "build/qa45/$prefix-tower-0-1"
```

日志应含 `QA limit=60 vsync=on`。关注 `flip.fps`、`flip.cadence`、`flip.repeats` 和 `flip.skipped`。统计窗口小于 60 秒且回放未完整执行，不能用这个短测判定原计划的无锁性能门槛。`--cap60` 和 `--cap45` 互斥。

使用正式版排查时，可在独立工作目录中设置 `RGDS_FLIP_LOG=vsync.csv`，按需另设 `RGDS_PROFILE=trace.dat`。前者记录上屏 DRM 翻页完成事件，依次为提交编号、刷新序号、完成时间（微秒）、新旧缓冲区编号、是否为游玩帧、是否使用 PRIME。后者记录程序内部时间。用连续的游玩帧计算平均翻页率，间隔数除以首尾完成时间差（秒）。刷新序号相差 2 表示此前画面多显示了一次。复测时不要设置 `RGDS_UNCAPPED`。观察方法与限制见[市场转向记录](../../RESULTS-45FPS.md#市场转向)。

## 准备

使用仓库已有的构建环境。新环境先按[构建说明](../../README.md#构建和部署)准备 SDK 和子模块。应用过 da6b421 整套补丁的源码树可直接运行 `prepare.ps1` 更新。它会核对已有差异，遇到未识别的本地改动会停止。已应用当前补丁且 SDK 齐全时可从构建开始。

掌机的 `/data/roms/ports/gothic2/qa/perf` 需有基准用的 `Gothic.ini` 和三份测试档。赛达斯塔使用 `save_slot_1.sav`，矿坑谷用 `save_slot_3.sav`，NW_CITY_BALTRAM 市场用 `save_slot_4.sav`。三个回放的动作和游戏时刻见 [qa45.py](../qa45.py) 的 `CITY` 和 `MOTION`。

```powershell
$env:RGDS_DEVICE = 'root@192.168.10.61'
pwsh -File build.ps1 -QA45
python port/qa45.py --install
```

默认密钥为 `~/.ssh/rgds`。可使用 `--device` 和 `--key` 覆盖。QA 构建写入 `build/qa45`，部署到掌机 `gothic2/qa/native45`，临时入口为 `Gothic2QA45.sh`。每次运行都从基准档复制到独立目录，只改副本的 `vidResIndex`。首次安装记录正式程序、入口、配置、存档和基准档的校验值。启动器经过 BananaOS 的 Ports 运行路径，使用 QA 专属 Vulkan 管线缓存。

## 采样

每组使用新前缀。已有同名目录时程序停止，防止混入旧记录。命令在 `rgds` 目录运行。

```powershell
python port/qa45.py --prefix reference --indices 2 1 0 --shots 20000
python port/measure.py build/qa45/reference-city-0-1 --slowest 5
python port/measure.py build/city-adaptive3.dat --warmup 10
```

索引 2、1、0 依次为 320×240、480×360、640×480。省略 `--indices` 时只跑 640×480。默认上屏、双屏、无帧率上限、每路线 77 游戏秒、3 个在途帧槽。加载时间不计入回放。下列对照会改变工作负载，只用于诊断。

```powershell
python port/qa45.py --prefix before --routes city --pose 38800 --segments
python port/qa45.py --prefix middle --routes city --pose 40080 --segments
python port/qa45.py --prefix after --routes city --pose 40600 --segments
python port/qa45.py --prefix room --routes tower --pose 20500 --segments
python port/qa45.py --prefix mine --routes valley --pose 23000 --segments
python port/measure.py --matrix --json build/qa45/middle-city-0-1
python port/qa45.py --prefix water --routes city --pose 40080 --variants base repeat dry nowave clip edge stash
python port/qa45.py --prefix logic --routes city --mode logic --step 20 --seconds 62
python port/qa45.py --prefix empty --routes city --mode empty --step 20 --seconds 62
```

`--pose` 的单位是游戏毫秒。以固定步长推进到该时间，停止模拟与镜头，等待深度历史稳定，轮换首个变体。预热两轮再测 16 轮。每个变体每轮 10 帧，跳过前三帧。基线和重复基线之间的差异用于估计噪声。各项节省可能覆盖相同工作，不能相加。分段查询会干扰整帧时间。空渲染和空提交另用移动回放测量，保留模拟和助手。

## 画面与逻辑

```powershell
python port/qa45.py --prefix original --routes city --step 20 --seconds 51 --shots 5000 --opt audit,pixels
python port/qa45.py --prefix clipped --routes city --step 20 --seconds 51 --shots 5000 --opt audit,pixels,clip
python port/measure.py --pair build/qa45/original-city-0-1 build/qa45/clipped-city-0-1
python port/qa45.py --prefix shop --routes city --step 20 --seconds 32 --input port/qa45/zuris.txt --shots 1000 --opt audit,pixels,menus
python port/qa45.py --prefix fight --routes city --step 20 --seconds 25 --input port/qa45/combat.txt --shots 1000 --opt audit,pixels,menus
python port/qa45.py --prefix sea --routes city --step 20 --seconds 15 --input port/qa45/harbor.txt --point NW_CITY_HABOUR_05 --yaw 180 --shots 500 --opt audit,pixels,gestures
```

`audit` 记录所有 NPC 的状态摘要以及交互目标。第 2 版用浮点位模式记录位置和朝向，增加寻路点、姿态、目标和计时等状态。比较时两组须使用同版摘要。`gestures` 另核查对话手势的时刻、角色与动作顺序。固定步长回放隔离了音乐和环境声的随机源，实时验收保持原逻辑。`pixels` 记录每个游戏帧的 RGBA 校验值，截图用原始 640×480 RGBA 像素逐一比较。`menus` 使暂停菜单中也能按回放时间发送输入。加载和存档期间暂停计时。带存读档的追踪有多个游玩区间，单独统计时传 `--segment 1` 或其他序号。回放写入快存时，采集程序也会取回 QA 副本 `save_slot_0.sav`。`--pair` 会检查 v55 压缩存档内的每个条目，只有文件头中的 36 字节主机日历时间不参与比较。游戏内时钟、任务、世界数据和预览图都必须一致。旧记录缺少快存时，可以在掌机仍有该样本的前提下用 `--collect` 补取。任何逻辑、时钟、截图、输入或档案不一致都要先排查。校验本身会增加帧耗时。

单项计时使用同一步长、存档、输入和截图频率，关闭画面与状态校验。向 `measure.py --effect gpu --stat p95` 传入至少三组独立的目录，每组三个，依次为基线、重复基线、候选。每组只允许改变相同的一个开关、帧槽数或二进制。统计量也可以选 `--effect critical`、`--effect interval` 或 `--effect poll_flip`。每组以两个基线的均值减去候选值，所有组都为正且节省中位数超过重复基线绝对差的中位数才通过。还需另行通过逐帧校验。

三路指令录制只在索引重建帧启用。用 `--effect rebuild_opaque --stat p95` 比较这些帧的不透明录制。它会核对每次回放索引重建的游戏时刻和顺序，集合不同就停止。筛选还要检查整条回放的 P95 和完成间隔。

### 配对和倒序怎么读

假设同一个市场转身场景，原配置两次测出的 GPU P95 是 20.0 和 20.2 毫秒，改动后为 19.4 毫秒。原配置的波动是 0.2 毫秒，改动节省了 (20.0 + 20.2) ÷ 2 − 19.4 = 0.7 毫秒。这个例子只说明算法，单轮还不能决定取舍。

“倒序”指先测哪组配置。每轮的存档、路线、转身方向和动作时刻都相同。计时轮不做逐帧像素回读，另外跑带校验的回放。实机记录中的批量对照按下面的方式复用相邻配置，减少测试次数。

| 轮次 | 按启动顺序排列的前三种配置 | 单项比较时选用的候选 |
|---|---|---|
| 正序 | 00a → 00b → 01a → 01b → 02a → 02b | a |
| 倒序 | 02a → 02b → 01a → 01b → 00a → 00b | b |
| 交错 | 00a → 01a → 00b → 02a → 01b → 02b | a |

编号每增加 1 只改一项，a、b 表示同配置的两次独立启动。测第 02 项时，用 01a 和 01b 作基线。完整批次的倒序从最大编号开始。这个安排用于减小缓存预热和机身升温造成的先后偏差。测量值还要检查长帧、逐帧对照和实时结果，不能把各项节省相加。

下面的例子只切换水面裁剪，对比 GPU P95。三轮改变执行次序，统计时始终按基线、重复、候选排列。每轮启动新进程，三个目录互相独立。示例需要空闲掌机，完整执行约 20 分钟。

```powershell
$files = @()
foreach ($round in 1..3) {
  $order = switch ($round) {
    1 { 'a','b','c' }
    2 { 'c','b','a' }
    3 { 'a','c','b' }
  }
  foreach ($key in $order) {
    $extra = @()
    if ($key -eq 'c') { $extra = @('--opt','clip') }
    python port/qa45.py --prefix "water$round$key" --routes city --seconds 51 --step 20 --shots 5000 @extra
    if ($LASTEXITCODE) { throw 'QA run failed' }
  }
  foreach ($key in 'a','b','c') { $files += "build/qa45/water$round$key-city-0-1" }
}
python port/measure.py --effect gpu --stat p95 @files
```

用 `--stat max` 可以检查首次加载资源造成的单次长帧，应预先确定比较的阶段和统计量。输入轮询和提交、完成、翻页有不同的帧号关系。定位某个完成间隔的尖峰时，检查该时间窗内所有已提交和正在编码的帧。只查看同一行的阶段可能漏掉阻塞后处理的后续帧。

下面的补充对照覆盖近距离 NPC、持武器转身和真实可见的水面。用相同按键和时间分别运行参考与候选，测试时把候选开关添加到 `--opt`。正式上屏采样不用这些校验开关。内存导入路径的像素比对需要同时设置 `prime,mirror` 和非零的 `--shots`。

```powershell
python port/qa45.py --prefix shore_ref --routes city --point NW_CITY_HABOUR_05 --yaw 180 --input port/qa45/harbor.txt --step 20 --seconds 15 --shots 500 --opt audit,pixels,gestures,menus
python port/qa45.py --prefix shore_opt --routes city --point NW_CITY_HABOUR_05 --yaw 180 --input port/qa45/harbor.txt --step 20 --seconds 15 --shots 500 --opt audit,pixels,gestures,menus,clip,shift
python port/measure.py --pair build/qa45/shore_ref-city-0-1 build/qa45/shore_opt-city-0-1
```

## 本轮快测配置

本次按缩短后的计划，每条路线各跑一次。用同一份 QA 程序，保持 640×480 场景、深度和输出，视距 120 米，三个命令缓冲槽，最多两帧在途。下面的组合包括新一批只做过单次筛选的试验项。先按[准备](#准备)完成构建。以下命令会安装临时入口，执行结束后用 `--finish` 移除。已安装相同 QA 程序且临时入口仍在时可省略 `--install`。每次用当前时间生成一个新前缀。

```powershell
$prefix = 'quick-' + (Get-Date -Format yyyyMMddHHmmss)
python port/qa45.py --install --prefix $prefix --candidate --shots 20000 --finish
if ($LASTEXITCODE) { throw 'Replay or cleanup failed' }
$dirs = (Get-ChildItem -Directory "build/qa45/$prefix-*-0-1").FullName
python port/measure.py --quick @dirs
if ($LASTEXITCODE) { throw 'Single pass failed' }
```

`--quick` 只接受三条路线各一个不同的样本。它核对程序、存档、分辨率、输入和运行选项，逐次判定门槛。通过会显示 `Native 45 quick PASS`。`--suite` 仍要求九个不同的样本。

`--candidate` 自动选用两个在途槽和 [qa45.py](../qa45.py) 中的 `CANDIDATE`，包含本轮 53 个开关。`--opt` 可追加像素检查等诊断开关。两者均省略时使用参考路径。这个组合保留原贴图和过滤、角色与物理模拟、对话、武器和双屏助手。它启用保守水面裁剪、异步深度处理、按需上传、分批重建、碰撞候选缓存和副屏局部绘制。程序仍复查当前帧的可见性和碰撞。实机样本使用前缀 `rush`，[记录](../../RESULTS-45FPS.md)列出每条路线的帧率、长帧和实际翻页。

需要复测旧版 45 FPS 的显示节奏时，重装临时入口并使用同一组合。

```powershell
$prefix = 'limited-' + (Get-Date -Format yyyyMMddHHmmss)
python port/qa45.py --install --prefix $prefix --routes city --candidate --seconds 100 --shots 20000 --cap45 --finish
if ($LASTEXITCODE) { throw 'Replay or cleanup failed' }
python port/measure.py "build/qa45/$prefix-city-0-1"
```

`--cap45` 以单调时钟按 1/45 秒推进游玩帧截止时间，保留 PRIME 翻页。确认日志含 `QA limit=45`、`QA maxFpsInv=0` 和 `QA PRIME XB24`。不能与 `--paced`（原 30 FPS）、固定步长、定格、离屏、直接写屏或非基础模式同时使用。分析器会把限帧结果标为 `uncapped=false`，只用于观察节奏、重复刷新和温度。面板为 60.002 Hz，45 FPS 通常每三个独立画面占四次刷新。`flip.cadence_112` 逐个检查连续三个翻页间隔，只要刷新次数为 1、1、2 或其循环移位就算匹配。漏掉的游戏帧另计在 `flip.skipped`。100 秒样本无法验证持续 20 分钟的热稳定性。

下面的九轮方式用于完整验收。若已用 `--finish` 移除入口，要重新加上 `--install`。

## 上屏验收与退出

```powershell
python port/qa45.py --install --prefix gate --rounds 3 --candidate --shots 20000
$dirs = (Get-ChildItem -Directory build/qa45/gate-*-0-*).FullName
python port/measure.py --suite @dirs
python port/measure.py --suite --json @dirs > build/qa45/gate.json
python port/qa45.py --finish
```

比较 3 个在途槽时加 `--slots 3`，改用另一个前缀单独测量。验收不使用固定步长、定格、分段查询、镜像、直接写屏、离屏或降分辨率。三条路线各三次，逐次检查，不合并分位数。退出码 0 表示全部通过，1 表示至少一项未达标，2 表示参数或样本错误。运行 `--finish` 前无需验收通过。它移除临时入口并复核正式文件，保留测试记录。若取回文件时 SSH 中断，可用 `python port/qa45.py --collect gate-city-0-1` 重取。

每次运行的本地目录为 `build/qa45/<前缀>-<路线>-<分辨率索引>-<轮次>`。

| 文件 | 用途 |
|---|---|
| `options`、`Gothic.ini`、`input.txt`、`inputs.sha256` | 回放和程序、启动器、测试档校验 |
| `logs/start.log`、`restored.txt` | 实际附件、着色器、双屏、时钟、退出状态和正式文件检查 |
| `save_slot_0.sav` | 只有回放执行了快存才会产生，独立于正式存档 |
| `frames.csv` | 各阶段时间、GPU 查询、命令槽、批次、可见性、状态。绝对时间和耗时为微秒，模拟时间为毫秒，`gpu_ticks_start` 和 `gpu_ticks_end` 是 GPU 原始计数 |
| `flips.csv` | 由帧号关联的 DRM 翻页时刻与刷新序号。重复刷新由相邻序号差计算 |
| `sensors.csv` | 温度、频率、内存、换页、PSI、ALSA 状态、Vulkan 分配器和可用硬件计数器 |
| `trace.dat` | 原八列兼容格式 |
| `frame-*.rgba` | 由帧号关联的上屏图像，间隔截图最多 32 张，在退出时集中写出 |

`outstanding` 在每次提交时统计已提交且尚未完成软件上屏处理的帧数，包含刚提交的帧以及预热阶段仍未完成的帧。最大值超过配置的在途帧数时，该轮不能用于验收。命令缓冲槽编号按资源池轮换，即使限制两帧在途也可能出现编号 2。GPU 时钟只在设备内部作差，`gpu_activity` 记录相邻帧结束间隔、时间戳区间重叠、空隙和分槽耗时。输入延迟从应用轮询量到 DRM 翻页事件，未计物理按键或面板扫描时间。

查看最慢 1% 帧时，`completion_path` 按等待开始时间和提交后的等待开销反查刚提交的那一帧。两个在途槽时，完成帧通常比这帧早一个编号，三个槽时早两个编号。连续完成间隔分解为帧间处理 `between`、后续帧的开始到提交 `critical`、进入 fence 等待之前的 `presenter`、当前完成帧的 `wait` 和 `output`。GPU 时间存在重叠，不能再相加。报告同时给出匹配数和总数。退出时仍在途、找不到对应提交的间隔照常参加验收，只从这项分解中排除。

时间列以微秒为单位。不同版本可能缺少部分旁路列。`critical` 包含当前帧从主线程开始至提交返回的时间，`presenter` 是等待上次显示任务结束的时间，`wait` 包含等待命令槽 fence 的时间。主线程的 NPC、感知、交互、物理、相机和录制等子阶段存在嵌套。后台的 `index_work`、`depth_async` 和音频回调不能加到主线程上。`music` 为两次提交采样之间观测到的最长音乐回调，`queue_grows` 和 `queue_bytes` 记录指针数组扩容尝试次数和预计搬运字节数。核查偶发音频竞争时，同时对齐游戏时间、相对首个输入采样的墙钟和 `sensors.csv` 的欠载增量。

`vk_reserved_kb` 是 Tempest 实际向 Vulkan 申请且尚未释放的设备内存，包括分配器保留块，不包括 KMS 导入缓冲。该数字与进程 RSS 可能重叠，不能相加。`vk_alloc_fail` 按申请返回值统计。分析器的 `alsa_xruns`、`alsa_suspends`、`alsa_commit_errors` 和 `vk_alloc_fail` 均为有效时段内首末样本之差，后缀 `_total` 表示截至最后一个有效样本的进程累计值，包括启动和加载。采样间隔约 1 秒。`caps` 会采样由像素图创建的纹理所需空间，其中 `mip_kb` 是带多级 mip 的纹理占用，已含在 `texture_kb` 内。无数据时原始记录为 −1。如果硬件计数器没有随时间递增，分析器省略带宽。
