# 流媒体管理器的内部构造

**概述：** Streams 页面的内部细节 —— 数据放在哪里、分面树怎么算、到底往网络发了
什么、校验器凭什么判定一家电台是死是活、以及哪些设置真的对这些有影响。

面向用户的功能描述在 [README.zh.md](../README.zh.md#流媒体管理器)。这部分的测试
（假 `QTcpServer`、本地 git、固定数据）在 [testing.zh.md](testing.zh.md)。

一切由此原则长出：客户端负责找到电台，把地址交给 MPD。播放与解码都由 MPD 完成，
本程序不转发任何音频。

## 数据放在哪里

| 内容 | 位置 |
|------|------|
| 电台目录、分面、已保存的搜索 | `~/.cache/gmpc-qt/streams/streams.db` |
| M3U 来源的克隆 | `~/.cache/gmpc-qt/streams/m3u/<来源>` |
| SomaFM 索引（已解析） | `~/.cache/gmpc-qt/streams/catalog/somafm-index.json` |
| Icecast YP 索引（已解析） | `~/.cache/gmpc-qt/streams/catalog/icecast-yp-index.json` |

索引里写的**不是原始应答**，而是已经带上地址的电台清单：缓存新鲜时上网次数是零，
而不是五十次。

已保存的在线搜索存在 `searches` / `search_stations` 两张表里（带
`ON DELETE CASCADE`），所以搜索跨重启保留、离线也能打开；节点上的「✕ Delete」
会把快照一并级联删掉。

## 树与分面

- 四个根：**Online**（已保存的搜索）与三类分面 —— 流派、国家、语言。节点名称
  过滤与按名称排序照旧。
- 根和已保存搜索的图标取自 freedesktop 主题（`applications-internet`、
  `audio-x-generic`、`flag`、`preferences-desktop-locale`、`edit-find`），而不是
  emoji：emoji 会落进节点文本里，树就不再跟随主题了。
- 整个在线分支用 `QPalette::Link` 着色：它的内容来自网络并且会过期，而躺在缓存里
  的分面不会。超过 `kStreamSearchStaleHours`（24 小时）没刷新的已保存搜索会变灰，
  工具提示说明原因。
- 计数是写入完成后由电台表重新统计出来的（`recountFacets`），而不是从网络单独
  请求一份。
- 电台数少于 5 的分面，以及「纯音乐」黑名单里的流派（talk、news、sports、
  religion…）都不会进入树中。

## 搜索：一个输入框，三种语义

行为取决于光标停在哪个节点上。

- **在分面下** —— 按名称做 `LIKE` 查询，范围是整个分面，而不只是已加载到屏幕上的
  那 5000 行。回车触发，也可开启边输入边搜索。
- **超过约 5000 家电台的分面** 以随机抽样显示。若按 `clickcount` 排序，只会偏向
  少数在线电台 —— 本地 M3U 电台的点击计数永远为零。
- **在 `Online` 根下** 这行只负责把请求发往网络，且只在回车时触发：输入的文本是
  查询而不是过滤器，用它切快照没有意义。
- **在已保存搜索的节点下** 会多出另一个独立输入框（“Filter these results…”）：
  只在客户端切分已经载入表格的内容，一个请求也不发。输入方式与其他输入框共用
  search-as-you-type 设置，回车永远有效。状态行显示「n / m」；离开节点即清空。

播放：双击某一行激活 `url_resolved`（没有解析结果时退回 `url`）；右键菜单与所有
浏览器共用。

## 在线搜索的快照

- 问题发给每个**启用的**目录，应答拼接在一起，重复的 URL 会被合并 —— 既合并同一次
  应答里的，也合并不同目录之间的：两个服务都声称拥有的电台只占一行。
- 请求根本不带 `limit`（`kStreamApiNoLimit`）：快照就是每个服务单次应答能给出的
  全部（radio-browser 为 10 000 行）。
- 对问过的文本再按回车只会从 SQLite 读快照，一个请求也不花；要上网的只有节点上的
  `↻ Update` 与根上的 `↻ Update all`，别无其他；`Update all` 里各请求按
  `kStreamApiMinDelayMs`（200 毫秒）间隔顺序发出。
- 重复查询整体替换快照。
- 只要有一个目录给出不空的应答，快照就会写入：一个目录失败不抹掉其余的答复；
  全都沉默时既不新建节点也不动旧快照 —— 刷新不会让情况比原来更糟。

## 在线目录

三个目录都走同一个 `StationSource` 接口（`src/streams/station-source.h`）：向目录
提问，应答是一份电台清单，失败是一段文字。新目录加进 `kOnlineServices` 注册表并进入
来源列表，从此参与每一次搜索、Services 标签页与预检；搜索循环里不该也不会有一个
「如果这是 radio-browser」的分支。

| 目录 | 注册表键 | 服务端搜索 | 清单怎么来 |
|------|----------|------------|------------|
| radio-browser | `kServiceRadioBrowser` | 有：`GET /json/stations/search`，按 `clickcount` 排序 | 另有 `↻ 刷新` 拉取的完整索引 |
| SomaFM | `kServiceSomaFm` | 无 | `channels.json`（58 KB、51 个频道）；流地址在每个频道的 `.pls` 里，所以索引分两步构建（先清单，再一小批 `.pls`，取第一个镜像），每 `kSomaFmIndexTtlHours`（24 小时）整体重写一次。编码与码率从地址结尾取出（`-128-mp3`）：`channels.json` 里关于质量只有一个「highest」 |
| Icecast YP | `kServiceIcecastYp` | 无 | `dir.xiph.org/yp.xml`：9.4 MB、约 33 000 条记录一个文件，每 `kIcecastYpTtlHours`（12 小时）一次。其中 60% 没有 `listen_url` —— 服务器注册了，流却一无所知；这类记录在解析时就被丢弃，数量记进计数器，好让「搜出零个」有个解释 |

Icecast YP **默认关闭**：为一个少见的查询搬 9.4 MB 是用户的决定，不是我们的。

存活检查用各自最便宜的探针：radio-browser 是 `/json/stats`，SomaFM 就是搜索也要用的
`channels.json`，Icecast YP 是索引页（那个 dump 对 HEAD 回 404，而且重 9.4 MB）。

开关在偏好设置 → Streams；和 M3U 一样，存下来的是**关闭**的集合
（`kOnlineServicesOffByDefault`），这样新增目录不必改动已有的配置。

## M3U 来源

三个播放列表仓库：`junguler`、`pulham`、`deroverda`（注册表 `kM3uSources`，位于
`src/streams/stream-constants.h`；来源名既是克隆的子目录名，也是 `source` 列里的值）。

- 不同来源的电台按 URL **合并**，而不是「先到先得」：标签拼接，`source` 用逗号列出，
  空字段从任何非空的来源补齐。
- 来源可以在偏好设置 → Streams 里用勾选框关掉（每个注册表来源一个勾选框，工具提示是
  仓库地址）：关掉后既不克隆也不解析，也不参与合并，已写入的行保留。存下来的是
  **被关闭的**那个集合 —— 否则新增一个来源就得去改每一份已有配置。
- 每个仓库各自 `git clone --depth=1` / `pull --ff-only`（仅 `junguler` 就约 2.4 GB）。
  每个来源的 git HEAD 哈希各存一份（`m3u_head_hash_<名字>`），仓库没变就完全不重新解析。

## ↻ 刷新

重建缓存：分页拉取 radio-browser.info 的完整电台索引（每页 5000，上限 200 000，
请求间隔 200 毫秒 —— 服务器自己要求的），并重新扫描本地 M3U 目录。全部在后台线程
完成（解析在 `QThreadPool`，写入按批次放进单个事务），因此下载要跑几分钟而界面绝不
卡死；进度与错误同时显示在标签页状态行和主窗口状态栏。每个来源的首次克隆都会明确
征求同意 —— 悄悄吃掉几 GB 磁盘实在失礼。

## 刷新前的预检

一个独立的检查清单对话框：

- **每个**在线目录是否还活着（各自的 `probeUrl()`，单个上限 5 秒，总上限随数量增长）；
- `PATH` 里有没有 `git`；
- **每个**来源的远程仓库是否应答（`git ls-remote`，上限 20 秒）。

某个来源失败只把它自己从本轮剔除，其余照常刷新；「仓库不可达」也不等于「没有目录」
—— 磁盘上有什么就扫什么。结论整轮复用，不在每一步重新请求。

## ✓ 校验

用 HEAD 探测检查缓存地址是否还活着（最多 5 个并发，一轮最多 500 家电台），
且只挑超过时限的那些。

- 连续 3 次 HTTP 失败即标记为 dead，dead 电台到期后清除。
- 405/501 会用 GET 重发一次 —— 拒绝该方法的服务器并不等于电台已死（此前连续三个
  这样的回答会活埋在线电台）。
- 网络层错误不计入电台的失败次数：断网时本轮暂停，按钮变成「✓ 重试」，每 30 秒
  自动探测一次网络，约 5 分钟后放弃。
- 完全无法按 HTTP 解析的回答（裸 ICY）记为「已探测、无结论」：既不起死回生，
  也不落井下石。

## ✕ 清空

彻底清空缓存（电台、分面、元数据），DDL 与 VACUUM 同样在后台线程。

## 阈值

都是 `src/streams/stream-constants.h` 里的常量：

| 阈值 | 取值 |
|------|------|
| 电台复检间隔 | 6 小时 |
| 判死所需的失败次数 | 3 |
| 校验器单批电台数 | 500 |
| 清除 dead 电台 | 30 天 |
| 目录请求之间的间隔 | 200 毫秒（`kStreamApiMinDelayMs`） |
| 已保存搜索的过期时限 | 24 小时（`kStreamSearchStaleHours`） |
| SomaFM 索引 | 24 小时（`kSomaFmIndexTtlHours`） |
| Icecast YP 索引 | 12 小时（`kIcecastYpTtlHours`） |
| Services 标签页日志行数 | 500（`kStreamServicesLogLines`） |

真正生效的设置是 `streams/m3uPath`（偏好设置 → Streams，留空即用默认路径）以及启用的
M3U 来源与在线目录列表。偏好设置里的「Validate interval」和「Purge dead after」
对这些常量**没有任何影响** —— 它们待在窗口里是个承诺，而不是旋钮。

## 流媒体在其他界面的表现

- MPD 对电台既不给总时长也不能拖动进度，因此播放流时进度条与倒计时按钮被禁用，
  时间只显示已播放时长。
- 状态写成「Streaming — 128kbps MP3」并且不显示位深：`status.audio` 报告的是 MPD
  自己解码输出的格式（网络电台几乎总是 float），并非电台的属性。
- ICY 的 `StreamTitle` 会整体塞进 `Title` 一个标签，所以按第一个分隔符把它拆成
  Artist/Title —— 否则缓存和在线提供方什么都搜不到，封面和歌词都没有。
- `status` 里没有编码器名字，于是从 URL 里取（`/aac-128`、`radio.mp3`、
  `;type=audio/ogg`），再不行从电台名里取（「Radio Paradise (128k aac)」）。

## 低内存模式

切到其他标签页时会释放电台表：最多 5000 行连同各自的 QString 是本页唯一的大块内存。
选中的分面与搜索词都会保留，回到页面时从 SQLite 重新读取，只需几毫秒。

## Services 标签页

同一浏览器栈里的相邻页面：分区「Online services」「M3U repositories」
「Local tools」，每个来源一行，外加 `git`（它不是来源，是工具：没有它所有仓库都
活不了，所以它的判决要和这些来源列在一起）。

- 每行有结论图标（`✓` / `·` / `✗`）、地址或「on disk / not cloned yet」，以及
  「Test」按钮。「Check all」跑整套预检，行内「Test」只跑该来源的检查。
- 被设置关掉的目录不会从页面上消失：它的行尾会补一句「turned off in preferences」
  —— 这是用户的决定，不是故障，而「关着」与「答不上」是两回事。
- 下面是请求/应答日志，环形保留 `kStreamServicesLogLines`（500）行：`Ok` 写得很短，
  失败带技术细节 —— 没有响应码或 git 输出，光看日志无从判断该修什么。

## 关于来源清单

以前这里写着「来源即将重构，现在写死等于保证一周后就是错的」—— 重构已经结束，
清单写在上面了。留下的是另一条提醒：从 `kM3uSources` 里**删除**一个来源是一次迁移，
而不是一行编辑。来源名既是克隆子目录的名字，也是 `stations.source` 里的值，所以
删掉的来源会把自己的行留在库里（改名则会重解析并留下旧行）——
`src/streams/stream-constants.h` 里 `kM3uSources` 上的注释说的是同一件事。
