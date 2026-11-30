# 架构

**概述：** gmpc-qt 的代码如何组织：分层、谁各自持有 MPD 连接、为什么队列与搜索
不在 GUI 线程里、在线电台目录如何被归约成同一个接口。

程序的功能清单在 [README.zh.md](../README.zh.md)；C++20/Qt6 的约定、测试规则与
构建方式在 [DEVELOPMENT.md](../DEVELOPMENT.md)（俄文）；套接字协议在
[IPC.md](../IPC.md)（俄文）；流媒体管理器的内部细节在
[streams.zh.md](streams.zh.md)。

代码库相对 gmpc 完全重写。架构原则是：「摆脱 gmpc 的内部架构，保留相似的界面」。

## 目录

- [分层](#分层)
- [关键决策](#关键决策)
- [谁各自持有连接](#谁各自持有连接)
- [技术栈](#技术栈)
- [已知的欠账](#已知的欠账)

## 分层

```
src/
├── core/          # 传输、模型、同步 —— 不含 Qt Widgets
│   ├── connection            # 与 MPD 的连接：重连、error-state、状态
│   ├── mpd-commands          # 所有 MPD 命令；供 mock 用的虚接口
│   ├── mpd-endpoint          # 建立连接（TCP / Unix 套接字）
│   ├── mpd-env               # MPD_HOST / MPD_PORT / MPD_PASSWORD / MPD_TIMEOUT
│   ├── mpd-error             # libmpdclient 错误分类
│   ├── mpd-server-reads      # 必须问服务器的读取（统计、outputs）
│   ├── idle-watcher          # idle 事件循环：自己的线程 + QSocketNotifier
│   ├── playlist-model        # 队列的 QAbstractTableModel
│   ├── queue-sync            # GUI 线程之外的队列镜像
│   ├── queue-diff            # plchanges 差分的纯函数合并（不依赖 libmpdclient）
│   ├── search-engine         # 数据库搜索：自己的线程、防抖、取消
│   ├── config                # QSettings：设置与连接方案
│   ├── server-info-loader    # 服务器统计
│   ├── stream-meta           # 识别「这是流」：从 URL/名称取编码与码率
│   ├── track-key             # 缓存用的曲目键（artist + album）
│   ├── media-source          # 曲目来自哪里：本机文件还是别人的机器
│   ├── player-locality       # 播放器是否在本机 —— 能否去旁边找文件
│   └── preflight             # 缺少就一定失败的前置检查
├── gui/           # 主界面的窗口与控件
│   ├── mainwindow            # 主窗口、菜单、状态栏、连接方案动作
│   ├── controlbar            # play/pause/stop/prev/next、repeat/random/single/consume
│   ├── statusbar             # 连接状态、audio 格式、消息
│   ├── browser-stack         # 浏览器栈 QStackedWidget + 生命周期
│   ├── preferences-dialog    # 设置窗口；写入前先校验
│   ├── server-menu           # 「Server」条目：同时挂到菜单栏和托盘
│   ├── trayicon              # QSystemTrayIcon：菜单、提示气泡、通知
│   ├── mini-player           # 无边框封面窗口
│   ├── track-info-window     # 所选曲目的元数据
│   ├── song-info-dialog      # 右键菜单唤出的元数据窗口
│   ├── server-info-dialog    # MPD 服务器统计
│   ├── column-chooser-dialog # 列的可见性与顺序
│   └── add-url-dialog        # 添加 URL / 流到队列
├── browsers/      # 各浏览器页面（BrowserWidget 的派生类）
│   ├── current-playlist      # 队列表格
│   ├── database-browser      # 资料库的 master-detail 视图
│   ├── music-database-model  # 分组节点模型
│   ├── database-track-model  # 所选节点的歌曲模型
│   ├── file-browser          # MPD 文件系统的双面板浏览器
│   ├── file-system-model     # 目录模型
│   ├── search-browser        # 带历史的搜索
│   ├── playlist-editor       # 已保存的播放列表
│   ├── now-playing           # 封面、元数据标签页、歌词
│   ├── browser-intent        # 行的意图：右键菜单由它拼装
│   └── browser-widget        # 公共基类
├── widgets/       # 可复用控件
│   ├── volume-widget、progress-slider（千分比 → 秒）、
│   ├── song-info、cover-widget、cover-viewer、track-info-panel
├── metadata/      # 元数据的缓存与获取
│   ├── metadata-manager      # 级联提供方，三级开关
│   ├── cover-provider        # 封面级联（DeezerProvider 也住在这里）
│   ├── cache-sqlite          # 封面、歌词、元数据的 SQLite 缓存
│   └── tag-reader            # 内嵌图片与歌词（含 Matroska）
├── providers/     # 外部服务：lastfm、discogs、musicbrainz、apple-music、
│                  # lyrdb (LrcLib)、lrc-red、lrcmux、unison、lyrics-ovh、
│                  # track-album-resolver（曲目 → 专辑名）
├── streams/       # 流媒体管理器 —— 见 docs/streams.zh.md
│   ├── station-source        # 在线目录的公共接口
│   ├── radio-browser-source、somafm-source、icecast-yp-source
│   ├── radio-browser-api、catalog-dump、local-m3u-catalog
│   ├── stream-cache          # 基于原生 sqlite3 的电台目录
│   ├── stream-cache-validator、stream-preflight
│   ├── stream-browser + stream-browser-model + stream-browser-station-model
│   ├── stream-services-panel # 来源判定标签页
│   └── stream-constants      # 来源注册表与各种阈值
├── mpris/         # mpris-player、metadata-map —— 不依赖 GUI 的 D-Bus
├── tools/         # async-download、ipc（QLocalServer）、log、mem
└── resources/     # Windows 构建用的图标与 RC
```

## 关键决策

- **`MpdCommands` 是虚传输层。** 测试一个也不起服务器：用 trompeloeil 做 mock。
  附带的好处是所有 MPD 命令集中一处、可枚举。
- **`server-menu.h` 是构建器，不是菜单。** 一个 `QMenu` 只能有一个父对象，
  所以同一份菜单无法同时挂到菜单栏和托盘；共享的是「把条目挂到任意菜单」的类，
  以及驱动它们启用的同一个 `Connection`。抄一份列表的话，状态一变两边就分叉了。
- **`PlaylistModel::setCurrentSong(songId, songPos)`** 是「当前曲目」的唯一事实
  来源：先按 `songid` 解析、失败退回位置，并发出 `currentSongChanged(int)`。
- **`QueueSync` 把队列搬到 GUI 线程之外。** 自己的连接、自己的线程、用
  `plchanges` 做差分；只在连接时取完整快照（6.5 万曲目 914 毫秒），之后增量同步。
  改标签不会重置模型。差分本身在 `queue-diff` 里，是不依赖 libmpdclient 的纯函数，
  所以能完全孤立地测。
- **`IdleWatcher` 负责 MPD 事件。** 独立线程 + 对 fd 的 `QSocketNotifier`，
  事件到达 <1 毫秒。掩码：`PLAYER|OPTIONS|MIXER|QUEUE|STORED_PLAYLIST|
  DATABASE|UPDATE|OUTPUT`。idle 不可用时退回轮询（空闲 10 秒、活跃 2 秒）。
- **`SearchEngine`** —— 带自己连接的工作线程，防抖 300 毫秒，any-tag 用一条约束，
  按请求号取消，所以上一条请求迟到的答复不会覆盖新的结果。
- **`BrowserStack` 管理浏览器生命周期。** 切标签、以及窗口藏进托盘时，页面会
  连接/断开：活着的是你看得见的那页，而不是「藏在不可见窗口里的当前页」。
- **右键菜单由 `BrowserIntent` 拼装**，而不是每个浏览器各抄一份；菜单内容在
  不需要服务器的单元测试里校验。
- **`IpcServer`** —— `QLocalServer`：第二个实例不会启动，而是把命令发给第一个。
  协议见 [IPC.md](../IPC.md)。
- **`StreamCache`** —— 电台目录直接用裸 `sqlite3`（每个工作线程一个连接，绕开
  `QSqlDatabase`）：WAL、批次写入合并进单个事务、分面计数用三次全表扫描重算，
  而不是每个分面一次查询。
- **`StationSource`** —— 在线目录的统一接口：提问 → 电台清单，失败 → 一段文字。
  注册表 `kOnlineServices`（`stream-constants.h`）是唯一的事实来源：搜索循环、
  Services 面板、预检都从它读取，所以公共代码里没有「万一这是 radio-browser」的
  容身之处。
- **MPRIS** 是不依赖 GUI 的独立层；元数据取自 `currentsong`，按 `songId` 缓存。
- **`AsyncDownload`** 是出网的唯一入口（Qt Network）；mock 通过 `setDownloader()`
  实现，而不是 `override`。

## 谁各自持有连接

四个 MPD 客户端同时活着，这是有意为之：GUI 线程不该等服务器回答，而事件通道
也不该看界面忙不忙。

| 持有者 | 线程 | 为什么要自己的 |
|--------|------|----------------|
| `Connection` | GUI | 界面要看到的命令与状态 |
| `IdleWatcher` | 自有 | `idle` 会占住 fd，不能与命令共用 |
| `QueueSync` | 自有 | 几万曲目的队列快照要花时间 |
| `SearchEngine` | 自有 | 搜索结果到达时，用户往往已经输入了下一个查询 |

## 技术栈

| 组件              | 版本 / 详情                              |
|-------------------|------------------------------------------|
| Qt6               | Core、Gui、Widgets、Network、Svg、Concurrent；DBus 仅非 Windows（MPRIS），Test 仅测试。开发环境里对应 qtbase、qtsvg、qttools（LinguistTools） |
| C++ 标准          | 20（Clang/GCC 未达成共识处使用 C++17）   |
| CMake             | ≥ 3.20                                   |
| libmpdclient      | 2.24 —— 实际验证所用的版本；CMake 未规定下限 |
| TagLib            | 提取内嵌封面和歌词                       |
| SQLite3           | 元数据缓存（`CacheSqlite`）、电台目录（`StreamCache`） |
| Qt Network        | `AsyncDownload`、元数据来源、电台目录 API、存活校验器 |
| libcurl           | 参与链接（`PkgConfig::CURL`），但 `src/` 里并不调用：全部 HTTP 走 Qt Network |
| git               | 克隆与更新 M3U 目录（经 `QProcess` 调用） |
| xcb-keysyms       | 多媒体按键用的 X11 原生事件过滤器        |
| Nix               | flake（nixos-unstable）                  |
| Doxygen           | 生成带 UML 的 API 文档                   |
| trompeloeil       | 测试中的 mock 框架（C++14/20）           |
| doctest           | 单元测试框架                             |

## 已知的欠账

写在这里而不是埋在代码注释里，因为它们是尚未兑现的承诺：

- **Unison 歌词署名。** 按 Unison 的服务条款，它把页面链接与作者姓名放在独立的
  `lyricsAttribution` 信号里送出；UI 目前谁也没连。文本下方署作者名 —— 这是欠账，
  不是功能。
- **`metadataOnline` 勾选框的文案** 没有列全受影响的服务：README 与代码里的
  提供方清单比设置窗口那句话长。
- **流媒体校验器的阈值是常量而不是设置**，「Validate interval」与「Purge dead
  after」对它们没有影响（细节见 [streams.zh.md](streams.zh.md#阈值)）。
- **`libcurl` 参与链接却不被调用。** 历史遗留依赖，没人去拔；全部 HTTP 都在
  Qt Network 上。
