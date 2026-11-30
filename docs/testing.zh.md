# 测试

**概述：** 如何运行 gmpc-qt 的测试、共有多少个、在没有网络也没有服务器的情况下
能覆盖什么，以及哪些变量一开才会跑那些平时静默跳过的用例。

写测试的规则（doctest、trompeloeil、Qt 的坑）在
[DEVELOPMENT.md](../DEVELOPMENT.md)（俄文）。这里只讲运行与覆盖。

## 运行

```bash
# 全部测试（不需要服务器）。构建目录与 README 里一致；
# QT_QPA_PLATFORM 既不由 CMake 设置、也不由 CI 设置，
# 所以在无头机器上得由启动测试的人手动提供
cmake -B build -DBUILD_TESTS=ON && cmake --build build
QT_QPA_PLATFORM=offscreen ctest --test-dir build

# 单个套件
./build/tests/test-playlist-model

# 套件里的单个用例
./build/tests/test-config -tc="Tray round-trip"

# 使用真实 MPD
QT_QPA_PLATFORM=offscreen GMPC_QT_TEST_MPD=/path/to/mpd.sock ctest --test-dir build

# 变异测试（仅在一次性 MPD 上！）
QT_QPA_PLATFORM=offscreen GMPC_QT_TEST_MPD_MUTATE=1 \
    GMPC_QT_TEST_MPD=/tmp/scratch/mpd/sock ctest --test-dir build
```

不加 `-DBUILD_TESTS=ON`，`tests/` 目录根本不参与配置，`ctest` 会回答
「No tests were found」—— 意思不是「套件里没有测试」，而是「测试目录压根不存在」。

## 有多少套件，以及怎么才不会说错

2026-11 状态：**56 个测试套件，无需服务器 —— 全部通过**（`ctest`，
`QT_QPA_PLATFORM=offscreen` 会话）。

数目要以 `tests/CMakeLists.txt` 里的 `add_test` 为准，不要凭记忆、也不要数
`tests/` 里的文件个数 —— 一个装了用例的头文件可能在 `CMakeLists.txt` 里注册了两次，
也可能一次都没注册：

```bash
grep -c add_test tests/CMakeLists.txt
```

## 坑：doctest 的过滤器必须带 `=`

在 `test-config` 上实测（doctest 2.5.3）：

| 命令 | 结果 |
|------|------|
| `-tc="Tray round-trip"` | `1 passed, 34 skipped` —— 过滤器生效 |
| `-tc "Tray round-trip"` | `35 passed, 0 skipped` —— 没有过滤，整个套件都跑了 |

doctest 只认带 `=` 的写法。用空格分隔的参数不会被解析，也不会报错，更不会缩小
范围：这条命令之后的「绿」，绿的是整个套件，不是你筛选出来的那个用例。
`-ts=` 的根源相同：`--test-suite` 存在，缩写 `-ts` 没有。

识破的线索一直在最后那行汇总里：真过滤器会有非零的 `skipped`。用一个明显不存在
的名字却看到 `0 skipped`，说明跑的是全部；要确认某个用例是否注册，用 `-ltc`
（列出用例清单）比「它反正跑了」可靠。

## 集成测试与真实 MPD

部分用例（激活、队列、浏览器）需要真正的 MPD，靠 `GMPC_QT_TEST_MPD`
（套接字路径）启用。没有这个变量时它们既不失败也不报警，而是直接跳过。

变异部分（`GMPC_QT_TEST_MPD_MUTATE=1`）会添加并删除曲目，也就是**会改动资料库**，
只能跑在专门为它起的一次性服务器上；在你自己的 MPD 上绝不能开。

## 流媒体模块：10 个套件，一个包也不外发

`test-stream-meta`、`test-m3u-parser`、`test-stream-cache-leak`、
`test-stream-cache-sync`、`test-stream-cache-validator`、`test-stream-preflight`、
`test-stream-services-panel`、`test-stream-browser-model`、`test-stream-online-search`、
`test-stream-catalog-parsers`。

- **网络是本地 `QTcpServer`。** 校验器与在线目录共用一个假服务器：按路径前缀分发
  应答，陌生的路径一律 404，这样假服务器就不会去假装一个注册表里并不存在的端点。
- **git 是真的，但在本地。** `tests/git-seed.h` 在测试旁边建一个货真价实的裸仓库
  （一个提交），再用 `url.…insteadOf` 与 `GIT_ALLOW_PROTOCOL=file` 把注册表里的地址
  改写成 `file://`。于是 `clone`、`pull`、`ls-remote` 走的是真流程 —— 而一个包也不会
  发出去。
- **固定数据照抄真实应答** —— `channels.json`、`.pls`、`yp.xml` 的字段集合与顺序。
  自己发明标签名的固定数据只能证明自己跟自己一致：`yp.xml` 一度根本解析不出记录，
  就是这样被抓出来的。
- **dump 的不变量** 在真实 `yp.xml` 上校验（见下文），而不是在编造的文件上：dump
  里的每条记录必须要么变成电台，要么计入丢弃计数 —— `有地址的 + 无地址的 == 记录总数`。

来源面板与树形模型完全不碰网络。

## 跑真实应答的用例（靠环境变量触发）

为了不让固定数据成为某一份想象的唯一副本，`test-stream-catalog-parsers` 里还有
两个跑真实服务应答的用例。开关与真实 MPD 同一套路：变量不给，用例静默跳过。

```bash
curl -o /tmp/yp.xml https://dir.xiph.org/yp.xml
curl -o /tmp/channels.json https://api.somafm.com/channels.json
GMPC_QT_TEST_YP_XML=/tmp/yp.xml GMPC_QT_TEST_SOMAFM_JSON=/tmp/channels.json \
    ./build/tests/test-stream-catalog-parsers
```

按 2026-11-29 的测量，`yp.xml` 的 33 394 条记录 → 13 283 家电台 + 20 111 家无地址，
解析耗时 1.3 秒。

## 并行运行与共享配置

不同套件会通过 `QSettings` 写同一个 INI 文件，互相污染。与配置打交道的套件
（`test-config`、`test-playlist-model`、`test-current-playlist-columns`）会被指派
私有的 `XDG_CONFIG_HOME`；新增同类套件时也要这么做 —— 否则别人的值正好落在
`clearSettings()` 与读取之间，而且只有在 `ctest` 下（套件并行）才会失败。

## 先见到红

本项目的做法：新检查要先红一次。为此往代码里种一个变异 —— 用例理应反抗的那种
（翻转默认值、删掉 return、打乱校验顺序），然后看**究竟是哪个断言**、在哪个文件里
失败。这样验证过的结论会写进提交说明 —— 否则一个月后根本分不清这个测试是在保护
代码，还是只是无条件地附和普通的结果。

同源的是对覆盖率的诚实描述：如果某个开关没有任何运行覆盖（需要真实
`QSystemTrayIcon` 或真实窗口的代码就会这样），那就直接写在提交说明里，而不是让人
以为有。
