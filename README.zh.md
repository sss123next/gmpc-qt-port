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

- **8 个页面**，通过侧边栏切换（BrowserStack）：
  - **当前播放列表** — 表格形式队列（12 列，排序，拖拽 DnD，右键菜单）
  - **音乐数据库** — 主从视图资料库：左边按任意标签分组（艺术家/风格/年份…）显示群组与专辑，含服务器端曲目计数与时长，延迟加载专辑，名称过滤；右边始终显示选中节点的歌曲表，配有封面、统计信息、过滤器和可自定义列
  - **文件浏览** — MPD 文件系统的双面板浏览器：左侧为目录树，
    含虚拟根节点「/」和递归过滤器；右侧显示选中目录的内容，
    支持名称过滤（回车或实时可选）并保持浏览根不因输入而重置。
    两面板列宽均可配置，右侧列宽持久化保存。导航与右键菜单
    （播放/添加/替换/打开文件夹…）在两侧面板皆可工作
  - **搜索** — 全文搜索，带历史记录（Ctrl+↑/↓），实时搜索（回车或随输入即时搜索），结果窗口与排序
  - **播放列表编辑** — 管理已保存的播放列表（新建/重命名/删除，拖拽排序，双击播放）
  - **流媒体（Streams）** — 流媒体管理器：本地 SQLite 电台目录、分面导航、可保存的
    多目录在线搜索、多个 M3U 来源、刷新与存活校验。详见「流媒体管理器」一节
  - **正在播放** — 独立页面，大尺寸封面，元数据标签页（信息/艺术家/专辑/技术信息）和歌词
  - **Services** — 同一浏览器栈里的第八个页面：在线目录、M3U 仓库与 `git` 的可用性
    判定。详见「流媒体管理器」一节

### 流媒体管理器

**Streams** 标签页是建立在 MPD 之上的本地 SQLite 电台目录：客户端只负责查找电台
并把 URL 交给服务器，声音由 MPD 播放和解码，本程序不做任何代理转发。

- **左侧树** — 四个根：**Online**（已保存的在线搜索）与三类分面（流派、国家、语言），
  依旧带节点名称过滤与按名称排序。根和已保存的搜索都有 freedesktop 主题图标
  （`applications-internet`、`audio-x-generic`、`flag`、`preferences-desktop-locale`、
  `edit-find`），而不是 emoji：emoji 会落进节点文本里，树就不再跟随主题了。整个在线
  分支用 `QPalette::Link` 着色 —— 它的内容来自网络并且会过期，躺在缓存里的分面不会；
  超过 `kStreamSearchStaleHours`（24 小时）没刷新的已保存搜索会变灰，工具提示说明原因。
  计数是写入完成后由电台表重新统计出来的（`recountFacets`），而不是从网络单独请求。
  电台数少于 5 的分面，以及「纯音乐」黑名单里的流派（talk、news、sports、
  religion…）都不会进入树中。
- **右侧电台表** — Name / Codec / Bitrate / Country / Language / Clicks /
  Status（`ok` / `?` / `dead`，带图标）。任意列可排序，支持多选，工具提示显示主页与
  标签；只有名称列自适应拉伸，其余列宽手动调整。
- **电台搜索** — 行为取决于光标位置。在分面下：按名称做 `LIKE` 查询，范围是整个分面，
  而不只是已加载到屏幕上的那 5000 行；回车触发，也可开启边输入边搜索。超过约 5000 家
  电台的分面以随机抽样显示：若按 `clickcount` 排序，只会偏向少数在线电台 —— 本地 M3U
  电台的点击计数永远为零。在 `Online` 根下：这行只负责把请求发往网络，且只在回车时触发 ——
  输入的文本是查询而不是过滤器，用它切快照没有意义。
- **快照过滤框** — 在已保存搜索的节点下会多出另一个独立输入框（“Filter these results…”）：
  只在客户端切分已经载入表格的内容，一个请求也不发。输入方式与其他输入框共用
  search-as-you-type 设置，回车永远有效。状态栏显示「n / m」；离开节点即清空。
- **在线搜索与已保存的搜索** — `Online > <查询>` 节点不是「输入历史」，而是数据库里的
  一行：**所有启用的目录**的应答快照存放在 `searches` / `search_stations` 两张表里，带
  `ON DELETE CASCADE`，所以搜索跨重启保留、离线也能打开。问题发给每个启用的目录，应答
  拼接在一起，重复的 URL 会被合并 —— 既合并同一次应答里的，也合并不同目录之间的：
  两个目录都声称拥有的电台只占一行。请求根本不带 `limit`
  （`kStreamApiNoLimit`），快照就是每个服务单次应答能给出的全部（radio-browser 为 10000
  行）。对问过的文本再按回车只会从 SQLite 读快照，一个请求也不花；要上网的只有节点上的
  `↻ Update` 与根上的 `↻ Update all`，别无其他。
  重复查询整体替换快照。
  节点的右键菜单是「↻ Update」和「✕ Delete」（级联，连同快照一起）；`Online` 根上还有
  「↻ Update all」，各请求按 `kStreamApiMinDelayMs`（200 毫秒）间隔顺序发出。只要有一个
  目录给出不空的应答，快照就会写入：一个目录失败不抹掉其余的答复；全都沉默时既不新建
  节点也不动旧快照 —— 刷新不会让情况比原来更糟。
- **播放** — 双击某一行激活 `url_resolved`（没有解析结果时退回 `url`）；右键菜单
  与其他浏览器共用（Play / Add to Queue / Replace Queue）。
- **↻ 刷新** — 重建缓存：分页拉取 radio-browser.info 的完整电台索引（每页 5000，上限
  200000，请求间隔 200 毫秒 —— 服务器自己要求的），并重新扫描本地 M3U 目录，每个仓库
  各自 `git clone --depth=1` / `pull --ff-only`（仅 `junguler` 就约 2.4 GB）。每个来源的
  git HEAD 哈希各存一份（`m3u_head_hash_<名字>`），仓库没变就完全不重新解析。全部在
  后台线程完成（解析在 `QThreadPool`，写入按批次放进
  单个事务），因此下载要跑几分钟而界面绝不卡死；进度与错误同时显示在标签页状态行和
  主窗口状态栏。每个来源的首次克隆都会明确征求同意 —— 悄悄吃掉几 GB 磁盘实在失礼。
- **刷新前的预检**（独立的检查清单对话框）：**每个**在线目录是否还活着（各自的
  `probeUrl()`，单个上限 5 秒，总上限随数量增长）、`PATH` 里有没有 `git`、以及**每个**
  来源的远程仓库是否应答（`git ls-remote`，上限 20 秒）。某个来源失败只把它自己从本轮
  剔除，其余照常刷新；「仓库不可达」也不等于「没有目录」—— 磁盘上有什么就扫什么。结论
  整轮复用，不在每一步重新请求。
- **在线目录** — 共三个，都走同一个 `StationSource` 接口（`src/streams/station-source.h`）：
  向目录提问，应答是一份电台清单，失败是一段文字。新目录进 `kOnlineServices` 注册表并进
  来源列表，从此参与每一次搜索、Services 标签页与预检；搜索循环里不该也不会有一个
  「如果这是 radio-browser」的分支。
  - **radio-browser**（`kServiceRadioBrowser`）—— 唯一在服务端提供搜索的：
    `GET /json/stations/search`，按 `clickcount` 排序；另有 `↻ 刷新` 拉取的完整索引。
  - **SomaFM**（`kServiceSomaFm`）—— 没有搜索，只有 `channels.json`（58 KB、51 个频道）。
    里面没有流地址 —— 地址在每个频道的 `.pls` 里，所以索引分两步构建（先清单，再一小批
    `.pls`，取第一个镜像），每 `kSomaFmIndexTtlHours`（24 小时）整体重写一次。编码与码率
    从地址结尾取出（`-128-mp3`）：`channels.json` 里关于质量只有一个「highest」。
  - **Icecast YP**（`kServiceIcecastYp`）—— `dir.xiph.org/yp.xml`：9.4 MB、约 33000 条记录
    一个文件，每 `kIcecastYpTtlHours`（12 小时）一次。其中 60% 没有 `listen_url` —— 服务器
    注册了，流却一无所知；这类记录在解析时就被丢弃，数量记进计数器，好让「搜出零个」有个
    解释。该目录**默认关闭**：为一个少见的查询搬 9.4 MB 是用户的决定，不是我们的。
  存活检查用各自最便宜的探针：radio-browser 是 `/json/stats`，SomaFM 就是搜索也要用的
  `channels.json`，Icecast YP 是索引页（那个 dump 对 HEAD 回 404，而且重 9.4 MB）。开关在
  偏好设置 → Streams；和 M3U 一样存的是**关闭**的集合（`kOnlineServicesOffByDefault`），
  这样新增目录不必改动已有的配置。
- **M3U 来源** — 三个播放列表仓库：`junguler`、`pulham`、`deroverda`（注册表
  `kM3uSources`，位于 `src/streams/stream-constants.h`；来源名既是克隆的子目录名，也是
  `source` 列里的值）。不同来源的电台按 URL **合并**，而不是「先到先得」：标签拼接，
  `source` 用逗号列出，空字段从任何非空的来源补齐。来源可以在偏好设置 → Streams 里用
  勾选框关掉（每个注册表来源一个勾选框，工具提示是仓库地址）：关掉后既不克隆也不解析，
  也不参与合并，已写入的行保留。顺带一提，存下来的是**被关闭的**那个集合 —— 否则新增
  一个来源就得去改每一份已有配置。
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
- **Services 标签页** — 同一浏览器栈里的相邻页面：分区「Online services」「M3U
  repositories」「Local tools」，每个来源一行，外加 `git`（它不是来源，是工具：没有它
  所有仓库都活不了，所以它的判决要和这些来源列在一起）。每行有结论图标（`✓` / `·` /
  `✗`）、地址或「on disk / not cloned yet」，以及「Test」按钮。「Check all」跑整套预检，
  行内「Test」只跑该来源的检查。被设置关掉的目录不会从页面上消失：它的行尾会补一句
  「turned off in preferences」—— 这是用户的决定，不是故障，而「关着」与「答不上」是两回事。
  下面是请求/应答日志，环形保留 `kStreamServicesLogLines`
  （500）行：成功写得很短，失败带技术细节 —— 没有响应码或 git 输出，光看日志无从判断
  该修什么。
- **存放位置与设置**：缓存位于 `~/.cache/gmpc-qt/streams/streams.db`，每个来源的克隆位于
  `~/.cache/gmpc-qt/streams/m3u/<来源>`；没有服务端搜索的目录，其解析后的索引位于
  `~/.cache/gmpc-qt/streams/catalog/somafm-index.json` 与
  `.../catalog/icecast-yp-index.json`（存的不是原始应答，而是已经带地址的电台清单：
  缓存新鲜时上网次数是零，而不是五十次）。真正生效的设置是 `streams/m3uPath`（偏好设置 →
  Streams，留空即用默认路径）以及启用的 M3U 来源与在线目录列表；校验器的阈值 —— 复检间隔 6 小时、
  失败 3 次、每批 500
  台、dead 电台 30 天后清除 —— 是 `src/streams/stream-constants.h` 里的常量，
  偏好设置中的「Validate interval」和「Purge dead after」目前对它们没有任何影响。
- **关于来源清单**：以前这里写着「来源即将重构，现在写死等于保证一周后就是错的」——
  重构已经结束，清单写在上面了。留下的是另一条提醒：从 `kM3uSources` 里**删除**一个来源
  是一次迁移，而不是一行编辑。来源名既是克隆子目录的名字，也是 `stations.source` 里的
  值，所以删掉的来源会把自己的行留在库里（改名则会重解析并留下旧行）—— `kM3uSources`
  上的注释说的是同一件事。

### 播放控制

- **ControlBar** — 播放/暂停/停止/上一首/下一首，重复/随机/单曲/消费模式，音量滑块，进度条（拖拽不受轮询影响）
- **StatusBar** — 连接状态，编解码器/格式（FLAC、OPUS、MP3…），采样率，位深度，比特率，应用消息
- **MPRIS v2** — D-Bus 接口（busctl），源自 currentsong 的元数据

### 封面与元数据

- **级联封面获取**：SQLite 缓存 → 本地文件（曲目目录里的 cover / folder / album /
  front 的 `.jpg`/`.png`）→ TagLib 内嵌标签（含 Matroska）→ MusicBrainz/CAA →
  Apple Music（iTunes Search，无需密钥）→ Last.FM（仅在配了 API 密钥时，否则直接
  Deezer）→ Deezer → Discogs。`DeezerProvider` 不在 `providers/` 里，而在
  `CoverProvider` 内部
- **流媒体的封面**：ICY `StreamTitle` 给出 Artist 和 Title，却没有 Album，而整个级联
  都以 artist+album 为键。`TrackAlbumResolver` 用 iTunes Search 查*曲目*，从应答里取
  专辑名 —— 之后走的仍是同一个级联和同一份 `cover:artist:album` 缓存。应答里只取专辑
  名：图片仍由级联提供，而不是 Apple
- **歌词**：SQLite 缓存 → 内嵌标签（USLT/LYRICS）→ LrcLib → lrc.red → Lrcmux →
  Unison → LyricsOvh（后备）。流媒体没有第二步：磁盘上没有文件，级联直接从网络开始
- **歌词署名**：按 Unison 的服务条款，它另将页面链接和作者姓名通过独立的
  `lyricsAttribution` 信号送出；目前 UI 里还没有人连接它 —— 这是欠账，不是功能
- **缓存**：所有数据（封面、歌词、元数据）都经过 CacheSqlite —— 重复请求相同 artist/album 时不再发起网络调用
- **灵活开关**（偏好设置中的三级控制）：
  - `metadataEnabled` — 总开关：关闭则完全不加载元数据（无缓存、本地文件、网络）
  - `metadataLocal` — 允许本地来源（TagLib 内嵌标签、曲目目录中的 cover.jpg 等）。
    仅当 MPD 播放本机的文件时才生效：播放器在远端时，指向别人磁盘的路径就是别人的路径，
    本地查找会自行关闭
  - `metadataOnline` — 允许网络来源：封面（MusicBrainz/CAA、Apple Music、Last.FM、
    Deezer、Discogs）与歌词（LrcLib、lrc.red、Lrcmux、Unison、LyricsOvh）。不勾选则
    仅使用缓存和本地文件。偏好设置里复选框的文案只列了这份清单的一部分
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

- **QLocalServer** — 第二个实例不会启动，而是通过 Unix 套接字向第一个实例发送命令
  （`$XDG_RUNTIME_DIR/gmpc-qt.sock`；该变量不存在时退到 tmp 目录下的 `gmpc-qt.sock`）
- CLI 参数：`--toggle`、`--hide`、`--show`、`--quit`、`--preferences`、`--stream <url>`、`--url <address>`、`--show-notification`、`--bug-information`、`--easycommand <text>`
- 无标志的位置参数是 `--stream <url>` 的简写
- 配置中的 `allowMultiple` 选项（用于调试）

### 迷你播放器

- 独立无边框窗口，显示封面和基本控制
- 灵活屏幕定位
- 可选拖拽（默认关闭）
- 在偏好设置中配置

### 其他

- **关闭到托盘** — 关闭窗口时折叠到系统托盘的选项
- **托盘里的「服务器」** — 托盘图标上的「服务器」菜单用的是菜单栏那一份代码
  （`ServerMenu`），不是抄一份：更新与重新扫描数据库、连接与断开、音频输出、
  服务器信息。各项按连接信号启用，所以托盘与菜单栏永远一致；命令被拒时，
  窗口隐藏着也会有托盘通知 —— 那时状态栏是看不见的。偏好设置的 Tray 页有
  「在托盘中显示『服务器』菜单」勾选框（默认勾上），去掉勾就摘掉这个子菜单：
  菜单立刻重新拼一次，不会留一行灰掉的条目；菜单栏里的不受影响
- **菜单里的音频输出** — 「Server ▸ Audio Outputs」子菜单与偏好设置里的是同一套
  语义：勾选框就是输出的状态，改动立刻发往服务器，按标识符而不是名字（MPD 不保证
  名字唯一）。列表每次展开子菜单都重新读一次，所以服务器重启、重新连接、或者在
  别的客户端里改了设置都不会让菜单说谎；没连接时子菜单是灰的
- **低内存模式** — 窗口最小化时释放资源
- **边输入边搜索** — 可选（默认回车搜索）。支持队列、搜索、
  文件浏览器、音乐资料库和流媒体管理器
- **点「确定」时校验设置** — 若音乐目录不存在、其实是文件、不可读或为空；
  路径是相对路径、带 `~` 或首尾有空格；主机字段里混进了端口或 `http://`；
  开了代理却没填主机；或关闭托盘却设置隐藏启动 —— 偏好设置窗口会先弹出
  警告（「确定」/「取消」，默认「取消」）。空字段是未设置的选项，不是疯狂的
  值；地址为空只有在环境里同样什么都没有时才算问题：`MPD_HOST` / `MPD_PORT` /
  `MPD_PASSWORD` 不依赖已保存的设置也能连上。选「确定」则不顾警告照样保存
- **搜索历史** — Ctrl+↑/↓ 在搜索框中（会话内）
- **添加 URL / 流** — 添加 URL 到队列的对话框
- **界面语言** — English（源码语言）、Русский 和 中文（简体）：`.ts` 放在
  `translations/`，`.qm` 由 `qt_add_translations` 编进资源；语言在偏好设置里选，
  默认跟随系统区域设置。翻译的是界面而不是数据 —— MPD 标签与电台名原样显示
- 通过系统托盘的内置通知

## 构建 / 开发

```bash
# 进入开发环境（Nix flake, nixos-unstable）
nix develop

# 构建
cmake -B build && cmake --build build

# 带测试构建（否则 ctest 回答「No tests were found」：tests/ 只在
# -DBUILD_TESTS=ON 时才参与配置）
cmake -B build -DBUILD_TESTS=ON && cmake --build build

# 构建文档
cmake --build build --target doc
# 结果：build/docs/doxygen/html/index.html

# 安装
nix build
# 或 cmake --install build --prefix /usr/local
```

## 测试

```bash
# 全部测试（无需服务器，56 个套件）。目录与「构建」一节相同；QT_QPA_PLATFORM
# 既不在 CMake 里、也不在 CI 里设置，无头机器上得由人手动提供
cmake -B build -DBUILD_TESTS=ON && cmake --build build
QT_QPA_PLATFORM=offscreen ctest --test-dir build

# 单个套件
./build/tests/test-playlist-model

# 使用真实 MPD
QT_QPA_PLATFORM=offscreen GMPC_QT_TEST_MPD=/path/to/mpd.sock ctest --test-dir build

# 变异测试（仅在一次性 MPD 上！）
QT_QPA_PLATFORM=offscreen GMPC_QT_TEST_MPD_MUTATE=1 \
    GMPC_QT_TEST_MPD=/tmp/scratch/mpd/sock ctest --test-dir build
```

2026-11 状态：**56 个测试套件，无需服务器 —— 全部通过**（`ctest`，
`QT_QPA_PLATFORM=offscreen`）。套件数目请以 `tests/CMakeLists.txt` 里的 `add_test` 为准，
别凭记忆数。
集成测试（激活、队列、浏览器）在真实 MPD 上通过 `GMPC_QT_TEST_MPD` 运行；变异部分仅在一次性服务器上执行（会添加和删除曲目）。

流媒体模块共 10 个套件（`test-stream-meta`、`test-m3u-parser`、`test-stream-cache-leak`、
`test-stream-cache-sync`、`test-stream-cache-validator`、`test-stream-preflight`、
`test-stream-services-panel`、`test-stream-browser-model`、`test-stream-online-search`、
`test-stream-catalog-parsers`），全部不依赖真实网络：校验器
对着本地 `QTcpServer` 跑，git 对着旁边一个货真价实的裸仓库跑（`tests/git-seed.h`：一个
提交，再用 `url.…insteadOf` 和 `GIT_ALLOW_PROTOCOL=file` 把注册表里的地址改写成
`file://`），于是 `clone`/`pull`/`ls-remote` 走的是真流程而一个包也不会发出去。在线目录
站在同一个假服务器上：按路径前缀分发应答，陌生的路径一律 404，假服务器不会去假装一个
并不存在的端点。`test-stream-catalog-parsers` 的固定数据照抄真实 `channels.json` /
`.pls` / `yp.xml` 的字段与顺序 —— 自己发明标签名的固定数据只能证明自己跟自己一致（`yp.xml`
一度根本解析不出记录，就是这样被抓出来的）。为了让固定数据不再是同一份想象的副本，
同一个套件里还有两个跑真实应答的用例，开关是环境变量（与 `GMPC_QT_TEST_MPD` 同一套路）：

```bash
curl -o /tmp/yp.xml https://dir.xiph.org/yp.xml
curl -o /tmp/channels.json https://api.somafm.com/channels.json
GMPC_QT_TEST_YP_XML=/tmp/yp.xml GMPC_QT_TEST_SOMAFM_JSON=/tmp/channels.json \
    ./build/tests/test-stream-catalog-parsers
```

跑 dump 的那个用例检查的正是当初被 bug 破坏的不变量：dump 里的每条记录都必须落在
「变成电台」或「计入丢弃」之一（`有地址的 + 无地址的 == 记录总数`）。按 2026-11-29 的
测量是 33 394 → 13 283 + 20 111，解析耗时 1.3 秒；不设这两个变量时用例静默跳过，
测试依旧完全不依赖网络。来源面板与树形模型则完全不碰网络。

## 架构

代码库相对于 gmpc 完全重写。架构原则：「摆脱 gmpc 内部架构，保留相似的界面」。

```
src/
├── core/          # Connection, MpdCommands, PlaylistModel, QueueSync,
│                  # Config, IdleWatcher, SearchEngine, MpdEndpoint,
│                  # StreamMeta, queue-diff, MpdEnv (MPD_*), MpdError,
│                  # MediaSource, PlayerLocality, Preflight,
│                  # ServerInfoLoader, TrackKey, MpdServerReads
├── gui/           # MainWindow, ControlBar, StatusBar, TrayIcon,
│                  # MiniPlayer, BrowserStack, PreferencesDialog,
│                  # AddUrlDialog, ColumnChooserDialog,
│                  # SongInfoDialog, TrackInfoWindow,
│                  # ServerInfoDialog, ServerMenu
├── browsers/      # CurrentPlaylist, DatabaseBrowser, FileBrowser,
│                  # SearchBrowser, PlaylistEditor, NowPlaying,
│                  # BrowserIntent, MusicDatabaseModel,
│                  # DatabaseTrackModel, FileSystemModel
├── widgets/       # VolumeWidget, ProgressSlider, SongInfo,
│                  # CoverWidget, CoverViewer,
│                  # TrackInfoPanel
├── metadata/      # MetadataManager, CoverProvider（DeezerProvider 也住在这里）,
│                  # CacheSqlite, TagReader
├── providers/     # LastFM, Discogs, MusicBrainz, AppleMusic,
│                  # TrackAlbumResolver, LrcLib (lyrdb.*), LrcRed,
│                  # Lrcmux, Unison, LyricsOvh
├── streams/       # StreamCache, StreamCacheValidator, StreamPreflight,
│                  # RadioBrowserApi, StationSource（另有 radio-browser、
│                  # somafm、icecast-yp）, CatalogDump, LocalM3uCatalog,
│                  # StreamBrowser + 分面/节点/电台表三个模型,
│                  # StreamServicesPanel（来源面板）,
│                  # stream-constants（来源注册表与各种阈值）
├── mpris/         # MprisPlayer, MetadataMap
└── tools/         # AsyncDownload, IpcServer, Log, Mem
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
- **StationSource** — 在线目录的统一接口：提问 → 电台列表，失败 → 一段文本。
  注册表 `kOnlineServices`（`stream-constants.h`）是唯一的事实来源：搜索循环、
  Services 面板与预检查都从它读取，所以公共代码里没有「万一这是 radio-browser」的容身之处

## 技术栈

| 组件              | 版本 / 详情                              |
|-------------------|------------------------------------------|
| Qt6               | Core, Gui, Widgets, Network, Svg, Concurrent；DBus 仅非 Windows（MPRIS），Test 仅测试。开发环境里对应 qtbase、qtsvg、qttools（LinguistTools） |
| C++ 标准          | 20（Clang/GCC 未达成共识处使用 C++17）   |
| CMake             | ≥ 3.20                                   |
| libmpdclient      | 2.24 —— 实际验证所用的版本；CMake 未规定下限 |
| TagLib            | 提取内嵌封面和歌词                       |
| SQLite3           | 元数据缓存（CacheSqlite）、电台目录（StreamCache） |
| Qt Network        | AsyncDownload、元数据来源、电台目录 API 与存活校验器 |
| libcurl           | 参与链接（`PkgConfig::CURL`），但 `src/` 里并不调用：全部 HTTP 走 Qt Network |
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
