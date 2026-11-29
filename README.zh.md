# gmpc-qt

**G**nome **M**usic **P**layer **C**lient —— 重生在 Qt 之上。

[🪟 Windows 上手指南（从零到出声）](./docs/windows.zh.md)

![gmpc-qt](scr.png)

[gmpc](https://github.com/nicklan/gmpc)（GNOME Music Player Client，最后一个稳定版发布于 2011 年）的 **Qt6** 和 **C++20** 移植版本。代码大部分由 LLM 生成，在键盘前的人类（不总是）敏锐的指导下完成。

## 为什么会有这个项目

原版 gmpc 堪称完美：轻量、快速、拥有完美的 MPD 客户端界面。但 GTK2 已死，libglade 无人问津，针对现代 MPD 协议的补丁在各发行版的分支中积压，无望合并回主线。与其哀叹逝去的时代，我们（我和我的 LLM 同事）决定在现代技术栈上复活这个项目。

我们已经远远超越了原始的 gmpc：代码库完全重写，架构通过信号/槽和依赖注入解耦，增加了许多原版没有的功能。

## 功能特性

### 主窗口

- **6 个浏览器**，通过侧边栏导航（BrowserStack）：
  - **当前播放列表** — 表格形式队列（12 列，排序，拖拽 DnD，右键菜单）
  - **音乐数据库** — 主从视图资料库：左边按任意标签分组（艺术家/风格/年份…）显示群组与专辑，含服务器端曲目计数与时长，延迟加载专辑，名称过滤；右边始终显示选中节点的歌曲表，配有封面、统计信息、过滤器和可自定义列
  - **文件浏览** — MPD 文件系统的双面板浏览器：左侧为目录树，
    含虚拟根节点「/」和递归过滤器；右侧显示选中目录的内容，
    支持名称过滤（回车或实时可选）并保持浏览根不因输入而重置。
    两面板列宽均可配置，右侧列宽持久化保存。导航与右键菜单
    （播放/添加/替换/打开文件夹…）在两侧面板皆可工作
  - **搜索** — 全文搜索，带历史记录（Ctrl+↑/↓），实时搜索（回车或随输入即时搜索），结果窗口与排序
  - **播放列表编辑** — 管理已保存的播放列表（新建/重命名/删除，拖拽排序，双击播放）
  - **流媒体（Streams）** — 流媒体管理器：本地 SQLite 电台目录、分面导航、搜索、
    刷新与存活校验。详见「流媒体管理器」一节
  - **正在播放** — 独立页面，大尺寸封面，元数据标签页（信息/艺术家/专辑/技术信息）和歌词

### 流媒体管理器

**Streams** 标签页是建立在 MPD 之上的本地 SQLite 电台目录：客户端只负责查找电台
并把 URL 交给服务器，声音由 MPD 播放和解码，本程序不做任何代理转发。

- **左侧分面树** — 流派、国家、语言三类分面，带电台计数、分面名称过滤与按名称排序。
  计数是写入完成后由电台表重新统计出来的（`recountFacets`），而不是从网络单独请求。
  电台数少于 5 的分面，以及「纯音乐」黑名单里的流派（talk、news、sports、
  religion…）都不会进入树中。
- **右侧电台表** — Name / Codec / Bitrate / Country / Language / Clicks /
  Status（`ok` / `?` / `dead`，带图标）。任意列可排序，支持多选，工具提示显示主页与
  标签；只有名称列自适应拉伸，其余列宽手动调整。
- **电台搜索** — 在选中分面内按名称做 `LIKE` 查询，范围是整个分面，而不只是已加载到
  屏幕上的那 5000 行。回车触发，也可开启边输入边搜索。超过约 5000 家电台的分面以
  随机抽样显示：若按 `clickcount` 排序，只会偏向少数在线电台 —— 本地 M3U 电台的点击
  计数永远为零。
- **播放** — 双击某一行激活 `url_resolved`（没有解析结果时退回 `url`）；右键菜单
  与其他浏览器共用（Play / Add to Queue / Replace Queue）。
- **↻ 刷新** — 重建缓存：分页拉取 radio-browser.info 的完整电台索引（每页 5000，上限
  200000，请求间隔 200 毫秒 —— 服务器自己要求的），并重新扫描本地 M3U 目录
  （`git clone --depth=1` / `pull --ff-only`，约 2.4 GB）。git HEAD 哈希存进数据库，
  仓库没变就完全不重新解析。全部在后台线程完成（解析在 `QThreadPool`，写入按批次放进
  单个事务），因此下载要跑几分钟而界面绝不卡死；进度与错误同时显示在标签页状态行和
  主窗口状态栏。首次克隆会明确征求同意 —— 悄悄吃掉 2.4 GB 磁盘实在失礼。
- **✓ 校验** — 用 HEAD 探测检查缓存地址是否还活着（最多 5 个并发，一轮最多 500 家
  电台），且只挑超过时限的那些。连续 3 次 HTTP 失败即标记为 dead，dead 电台到期后
  清除。405/501 会用 GET 重发一次 —— 拒绝该方法的服务器并不等于电台已死（此前连续三
  个这样的回答会活埋在线电台）。网络层错误不计入电台的失败次数：断网时本轮暂停，
  按钮变成「✓ 重试」，每 30 秒自动探测一次网络，约 5 分钟后放弃。完全无法按 HTTP
  解析的回答（裸 ICY）记为「已探测、无结论」：既不起死回生，也不落井下石。
- **✕ 清空** — 彻底清空缓存（电台、分面、元数据），DDL 与 VACUUM 同样在后台线程。
- **流媒体在其他界面的表现** — MPD 对电台既不给总时长也不能拖动进度，因此播放流时
  进度条与倒计时按钮被禁用，时间只显示已播放时长，状态栏写成「Streaming — 128kbps
  MP3」并且不显示位深：`status.audio` 报告的是 MPD 自己解码输出的格式（网络电台几乎
  总是 float），并非电台的属性。ICY 的 `StreamTitle` 会整体塞进 `Title` 一个标签，
  所以按第一个分隔符把它拆成 Artist/Title —— 否则缓存和在线提供方什么都搜不到，封面
  和歌词都没有。`status` 里没有编码器名字，于是从 URL 里取（`/aac-128`、`radio.mp3`、
  `;type=audio/ogg`），再不行从电台名里取（「Radio Paradise (128k aac)」）。
- **低内存模式** — 切到其他标签页时会释放电台表：最多 5000 行连同各自的 QString 是
  本页唯一的大块内存。选中的分面与搜索词都会保留，回到页面时从 SQLite 重新读取，
  只需几毫秒。
- **存放位置与设置**：缓存位于 `~/.cache/gmpc-qt/streams/streams.db`，M3U 克隆位于
  `~/.cache/gmpc-qt/streams/m3u`。真正生效的设置只有 `streams/m3uPath`（偏好设置 →
  Streams，留空即用默认路径）；校验器的阈值 —— 复检间隔 6 小时、失败 3 次、每批 500
  台、dead 电台 30 天后清除 —— 是 `src/streams/stream-constants.h` 里的常量，
  偏好设置中的「Validate interval」和「Purge dead after」目前对它们没有任何影响。
- **这里刻意不写的部分** — 目录的数据来源：有几个、分别是什么、如何选择、过滤与
  合并。这部分即将重构，现在把它写进 README，等于保证一周之后这里就是错的。

### 播放控制

- **ControlBar** — 播放/暂停/停止/上一首/下一首，重复/随机/单曲/消费模式，音量滑块，进度条（拖拽不受轮询影响）
- **StatusBar** — 连接状态，编解码器/格式（FLAC、OPUS、MP3…），采样率，位深度，比特率，应用消息
- **MPRIS v2** — D-Bus 接口（busctl），源自 currentsong 的元数据

### 封面与元数据

- **级联封面获取**：SQLite 缓存 → 本地文件（cover.jpg、folder.jpg、album.jpg…）→ TagLib 内嵌标签（含 Matroska）→ MusicBrainz/CAA → Last.FM → Deezer → Discogs
- **歌词**：SQLite 缓存 → 内嵌标签（USLT/LYRICS）→ LrcLib → LyricsOvh（后备）
- **缓存**：所有数据（封面、歌词、元数据）都经过 CacheSqlite —— 重复请求相同 artist/album 时不再发起网络调用
- **灵活开关**（偏好设置中的三级控制）：
  - `metadataEnabled` — 总开关：关闭则完全不加载元数据（无缓存、本地文件、网络）
  - `metadataLocal` — 允许本地来源（TagLib 内嵌标签、曲目目录中的 cover.jpg 等）
  - `metadataOnline` — 允许网络来源（MusicBrainz、Last.FM、Deezer、Discogs、LrcLib、LyricsOvh）。不勾选则仅使用缓存和本地文件
- **CoverViewer** — 点击封面进入全屏查看
- **TagReader** — 从音频文件中提取内嵌图片和歌词（含 Matroska MKV/MKA）
- **Track Info** — 选中曲目的详细元数据窗口，含封面、标签页（详情/制作/ID与排序/技术信息）和歌词 — 与 Now Playing 页面相同的视觉体验
- **Server Info** — MPD 服务器信息与统计

### 队列

- **QueueSync** — GUI 线程外独立的队列镜像（独立线程、独立连接），请求合并，通过 `plchanges` 做差异同步，标签编辑不重置模型
- **12 列队列**：标题、艺术家、专辑、时长、音轨、光盘、日期、流派、作曲、演奏者、厂牌、注释
- 通过表头右键菜单自定义列的可见性和顺序（设置跨启动持久保存）
- 拖拽重排行，右键菜单（播放/移除/上移/下移/清空/另存为…/打开文件夹/复制路径/编辑列…）

### 浏览器右键菜单

- **Play** — 播放选中项（不清空队列）
- **Add to Queue** — 添加到队列末尾
- **Replace Queue** — clearqueue + add + play
- **Add to Playlist ▸ 名称** — 添加到已保存的播放列表（名称列表实时取自 `listplaylists`）
- **Open folder / Copy path** — 文件系统导航
- **Info** — 曲目元数据窗口
- **Edit columns…** — 列设置（当前播放列表）

### 激活（双击 / Enter）

- 队列中的音轨 → `playid`；不在队列中 → `addid` + `playid`（不清空队列，不创建重复项）
- Database 中的分组/专辑 → 精确条件 `findadd`
- FileBrowser 中的目录 → 进入；`.m3u` → 加载到队列
- PlaylistEditor 中的位置 → 播放该位置（而非「加载整个列表」）

### IPC 与单实例

- **QLocalServer** — 第二个实例不会启动，而是通过 Unix 套接字向第一个实例发送命令（`$XDG_RUNTIME_DIR/gmpc-qt.sock`）
- CLI 参数：`--toggle`、`--hide`、`--show`、`--quit`、`--preferences`、`--stream <url>`、`--url <address>`、`--show-notification`、`--easycommand <text>`
- 无标志的位置参数是 `--stream <url>` 的简写
- 配置中的 `allowMultiple` 选项（用于调试）

### 迷你播放器

- 独立无边框窗口，显示封面和基本控制
- 灵活屏幕定位
- 可选拖拽（默认关闭）
- 在偏好设置中配置

### 其他

- **关闭到托盘** — 关闭窗口时折叠到系统托盘的选项
- **低内存模式** — 窗口最小化时释放资源
- **边输入边搜索** — 可选（默认回车搜索）。支持队列、搜索、
  文件浏览器、音乐资料库和流媒体管理器
- **搜索历史** — Ctrl+↑/↓ 在搜索框中（会话内）
- **添加 URL / 流** — 添加 URL 到队列的对话框
- 通过系统托盘的内置通知

## 构建 / 开发

```bash
# 进入开发环境（Nix flake, nixos-unstable）
nix develop

# 构建
cmake -B build && cmake --build build

# 构建文档
cmake --build build --target doc
# 结果：build/docs/doxygen/html/index.html

# 安装
nix build
# 或 cmake --install build --prefix /usr/local
```

## 测试

```bash
# 全部测试（无需服务器，37 个套件）
cd build-tests && ctest

# 单个套件
./build-tests/tests/test-playlist-model

# 使用真实 MPD
GMPC_QT_TEST_MPD=/path/to/mpd.sock ctest

# 变异测试（仅在一次性 MPD 上！）
GMPC_QT_TEST_MPD_MUTATE=1 GMPC_QT_TEST_MPD=/tmp/scratch/mpd/sock ctest
```

2026-11 状态：**37 个测试套件，无需服务器 —— 全部通过**。
集成测试（激活、队列、浏览器）在真实 MPD 上通过 `GMPC_QT_TEST_MPD` 运行；变异部分仅在一次性服务器上执行（会添加和删除曲目）。

流媒体模块共 5 个套件（`test-stream-meta`、`test-m3u-parser`、`test-stream-cache-leak`、
`test-stream-cache-sync`、`test-stream-cache-validator`），全部不依赖真实网络：校验器
对着本地 `QTcpServer` 跑。

## 架构

代码库相对于 gmpc 完全重写。架构原则：「摆脱 gmpc 内部架构，保留相似的界面」。

```
src/
├── core/          # Connection, MpdCommands, PlaylistModel, QueueSync,
│                  # Config, IdleWatcher, SearchEngine, MpdEndpoint,
│                  # StreamMeta, queue-diff
├── gui/           # MainWindow, ControlBar, StatusBar, TrayIcon,
│                  # MiniPlayer, BrowserStack, PreferencesDialog,
│                  # AddUrlDialog, ColumnChooserDialog,
│                  # SongInfoDialog, TrackInfoWindow,
│                  # ServerInfoDialog
├── browsers/      # CurrentPlaylist, DatabaseBrowser, FileBrowser,
│                  # SearchBrowser, PlaylistEditor, NowPlaying,
│                  # BrowserIntent, MusicDatabaseModel, FileSystemModel
├── widgets/       # VolumeWidget, ProgressSlider, SongInfo,
│                  # CoverWidget, CoverViewer,
│                  # TrackInfoPanel
├── metadata/      # MetadataManager, CoverProvider, CacheSqlite, TagReader
├── providers/     # LastFM, Discogs, Deezer, LrcLib, LyricsOvh, MusicBrainz
├── streams/       # StreamCache, StreamCacheValidator, RadioBrowserApi,
│                  # LocalM3uCatalog, StreamBrowser + 分面树与电台表模型
├── mpris/         # MprisPlayer, MetadataMap
└── tools/         # AsyncDownload, IpcServer, Log
```

关键架构决策：

- **MpdCommands** — 虚拟传输层（测试中通过 trompeloeil 使用 mock）
- **QueueSync** — 后台线程中的队列同步，`queue-diff` 差异算法不依赖 libmpdclient（可独立测试）
- **IdleWatcher** — 独立线程 + `QSocketNotifier`，MPD 事件到达时间 <1 毫秒；不可用时回退到轮询（空闲 10 秒，活跃 2 秒）
- **SearchEngine** — 工作线程 + 独立连接，防抖 300 毫秒，按请求号取消
- **BrowserStack** — 浏览器生命周期管理（切换标签时连接/断开）
- **IpcServer** — QLocalServer 实现单实例和 CLI 命令
- **StreamCache** — 电台目录直接用裸 `sqlite3`（每个工作线程一个连接，绕开
  QSqlDatabase）：WAL、批次写入合并进单个事务、分面计数用三次全表扫描重算，而不是
  每个分面一次查询

## 技术栈

| 组件              | 版本 / 详情                              |
|-------------------|------------------------------------------|
| Qt6               | qtbase, qtsvg, qttools, qtwayland        |
| C++ 标准          | 20（Clang/GCC 未达成共识处使用 C++17）   |
| CMake             | ≥ 3.20                                   |
| libmpdclient      | ≥ 2.24                                   |
| TagLib            | 提取内嵌封面和歌词                       |
| SQLite3           | 元数据缓存（CacheSqlite）、电台目录（StreamCache） |
| libcurl           | HTTP 下载（AsyncDownload）               |
| Qt Network        | 电台目录 API 与电台存活校验器            |
| git               | 克隆与更新 M3U 目录（经 QProcess 调用）  |
| Nix               | flake (nixos-unstable)                   |
| Doxygen           | 生成带 UML 的 API 文档                   |
| trompeloeil       | 测试中的 mock 框架（C++14/20）           |
| doctest           | 单元测试框架                             |

## 许可证

GPLv2（与原始 gmpc 相同）。参见 `COPYING` 文件。

## 致谢

- **Qball Cow** —— 感谢原始 gmpc，它仍然是 MPD 客户端的典范
- **Qwen Code** —— 本项目的代码由此生成：约 93% 的代码、10% 的耐心和 0% 的睡眠；使用 Qwen 与 DeepSeek 模型
- **смаке** 和 **трастпонт** —— 感谢提供算力资源
