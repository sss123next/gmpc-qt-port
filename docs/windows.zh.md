# Windows：从零到出声

这份说明是写给这样的人的：下载了本项目，双击运行，结果看到一个空窗口、一点
声音都没有。这就是应该有的样子 —— 下面说清楚缺了什么。

程序的完整功能清单在 [README.zh.md](../README.zh.md)（中文）里；这里只有从
零到出声的这条最短路径。

## 半分钟讲清楚原理

这里有**两个**程序，分工完全不同。

**MPD** 是播放器。它管理曲库、读音频文件、把声音送到音箱。它没有窗口也没有
按钮，就是一个躲在后台的安静程序，在 6600 端口等着别人给它下命令。

**gmpc-qt**（本项目）是它的遥控器。列表、封面、搜索、电台、歌词 —— 都由它
显示和点选，但它自己一个音都不发，只会把命令写给 MPD。

由此得出三条最容易踩的坑：

- 只运行 gmpc-qt → 静音并且提示“未连接”。这不是坏了，是第二个程序还没有；
- 音乐来自 **MPD** 指定的那个文件夹，不是你以为的那个；
- 网络电台也是由 MPD 播放的，不是本程序。

下面按步骤走：遥控器 → 播放器 → 让它们互相认识 → 让它们开机自启。

## 第 1 步：遥控器 gmpc-qt.exe

1. 在本项目的 GitHub 页面打开 **Releases** 标签（就在 Code、Issues 旁边）。
   最上面是最新版本，下面的附件里有
   `gmpc-qt-windows-x86_64.zip`，下载它。
2. 把整个压缩包解压到一个**不含空格、不含中文**的文件夹，例如
   `C:\gmpc-qt`。所有需要的 `.dll` 已经在压缩包里，不用另外装任何东西。
3. 运行 `C:\gmpc-qt\gmpc-qt.exe`。

Windows 大概率会弹一个蓝灰色的警告窗（“Windows 已保护你的电脑”）。因为这个
构建没有数字签名 —— 不是病毒，只是没人给它签名。点“更多信息”
（More info）→ “仍要运行”（Run anyway）。

窗口会打开，底部会显示未连接。这是实话：播放器还不存在。

顺手把语言切成中文：**文件 → 偏好设置… → 语言**，可选 中文（简体）、
Русский、English。换完语言需要重启程序。

## 第 2 步：播放器 MPD

### 2.1. 只有一个文件，没有安装程序

官方站点提供的 Windows 版 MPD 就是一个文件：

    https://www.musicpd.org/download/win32/0.25/mpd.exe

如果已经有更新的版本，请到 https://www.musicpd.org/download.html 上找
「mpd.exe for Windows x64」那一项下载。

把它放成 `C:\mpd\mpd.exe`。文件夹名不要用空格和中文 —— 对你和对配置文件都
更省事。

先确认这个 MPD 在 Windows 上真的能出声：

```
C:\mpd\mpd.exe --version
```

在输出里找音频输出列表（`Audio Output Plugins`），里面应该有 `wasapi`，这就
是 Windows 的常规音频通道。

### 2.2. 配置文件 `C:\mpd\mpd.conf`

就是一个普通文本文件。用记事本可以，但保存时要把“类型”选成“所有文件
(\*.\*)”、编码选 UTF-8，否则记事本会偷偷加上 `.txt`，MPD 就看不见它了。

整段复制进去，只改第一行为你自己的音乐文件夹：

```
music_directory         "C:/Music"

playlist_directory      "C:/mpd/playlists"
db_file                 "C:/mpd/db"
state_file              "C:/mpd/state"
log_file                "C:/mpd/log"
log_level               "notice"

bind_to_address         "127.0.0.1"
port                    "6600"
restore_paused          "yes"

input {
    plugin "curl"
}

audio_output {
    type    "wasapi"
    name    "Windows"
}
```

每一行是什么意思：

| 配置项 | 含义 |
|---|---|
| `music_directory` | 你的音乐文件夹：MPD 会扫描它，然后只显示扫到的东西 |
| `playlist_directory` | 保存歌单的地方 —— **这个文件夹请自己新建**（`C:\mpd\playlists`） |
| `db_file`、`state_file`、`log_file`、`log_level` | 扫描出来的曲库 / 关机前在放什么 / 出错信息写到哪。文件会自己生成 |
| `bind_to_address "127.0.0.1"` | 只监听本机 —— 于是防火墙根本不会弹窗。想用手机或另一台电脑控制，见下面“MPD 在另一台电脑上” |
| `port "6600"` | 默认端口；gmpc-qt 找的就是它 |
| `restore_paused "yes"` | 开机重启后音乐不会突然大声播放，而是停在暂停处 |
| `input { plugin "curl" }` | 没有它 MPD 播放不了任何网络内容，也就没有电台 |
| `audio_output` / `wasapi` | Windows 的声音输出 |

这个文件里的路径分隔符要用**正斜杠**：写 `C:/Music`，不要写 `C:\Music`。

你可能会问：为什么不在本程序的设置里一次配好？MPD 确实会自己去用户目录找
配置，但它的查找顺序是从 Linux 继承来的
（`$XDG_CONFIG_HOME/mpd/mpd.conf`、`~/.mpdconf`、`~/.mpd/mpd.conf`、
`/etc/mpd.conf`），在 Windows 上只会把人绕晕。所以我们在命令行里把路径明确
告诉它，下一步就这么做。

### 2.3. 先手动跑一遍，别急着装服务

打开命令行（开始菜单 → 输入 `cmd` → 回车），执行：

```
C:\mpd\mpd.exe C:\mpd\mpd.conf
```

配置路径就是命令行上的一个词，**不要加 `-c`**：MPD 0.25 已经没有 `-c` 这个
参数了，配置文件要作为位置参数传进去。

正常现象：程序就“挂”在那个窗口里，什么也不说。这就是它在当播放器、在等遥控
器。停止按 `Ctrl+C`。

现在再运行 `C:\gmpc-qt\gmpc-qt.exe`：底部会显示已连接，「音乐数据库」里应该
有歌。如果你刚刚才往音乐文件夹里放文件，点 **服务器 → 更新数据库**，稍等
一会儿。

如果窗口里打出的不是沉默而是错误，请读那几行字 —— MPD 一定会说明它缺什么。
最常见：`C:\mpd\playlists` 不存在，或者 `music_directory` 写错了。

试完记得按 `Ctrl+C` 关掉窗口。同一个端口不能有两个 MPD，否则下一步的服务
起不来。

## 第 3 步：让 MPD 自己开机运行

一直开着个黑窗口很烦，所以把 MPD 装成 Windows 服务。为此需要一个很小的免费
工具 **NSSM**：它能把任何 `.exe` 变成服务，并且负责它别挂掉。

1. 下载 https://nssm.cc/download → `nssm-2.24.zip`。压缩里有 `win32` 和
   `win64` 两个文件夹，你要的是 `win64\nssm.exe`。把它复制到例如
   `C:\nssm\nssm.exe`。
   在 Windows 10/11 上，2.24 正式版偶尔会拒绝启动服务；同一页面还有较新的
   2.24-101 构建，真遇到就换它。
2. 以**管理员身份**打开命令行：开始菜单 → `cmd` → 右键 →
   “以管理员身份运行”。
3. 依次执行下面几条。账户名请写成 `.\登录名` 这种形式（名字前面加点和斜杠，
   Windows 才知道这是本机账户，不是域账户）：

```
cd C:\nssm

.\nssm install mpd C:\mpd\mpd.exe C:\mpd\mpd.conf
.\nssm set mpd DisplayName "Music Player Daemon"
.\nssm set mpd ObjectName .\你的登录名 "你的密码"
.\nssm set mpd Start SERVICE_AUTO_START
.\nssm set mpd AppDirectory C:\mpd
.\nssm set mpd AppStdout C:\mpd\service.log
.\nssm set mpd AppStderr C:\mpd\service.log

.\nssm start mpd
.\nssm status mpd
```

最后一条应该回答 `SERVICE_RUNNING`。到这里 MPD 就自己活着了：随 Windows 启
动、挂了会自己重启，而且不需要任何窗口。

为什么 `ObjectName` 要写成你自己的账户、而不用默认值。默认服务跑在
`LocalSystem` 身份下 —— 那个账户没有你桌面上这套声音环境，也没有你习惯的
文件夹访问方式。交给自己的账户最省心：MPD 的行为就和 2.3 里手动运行时完全
一致。

两件通常知道得太晚的事：

- 服务配置里存着你的账户密码。改了 Windows 密码，服务就会起不来，直到你填新
  密码：服务属性 → “登录”（Log On）标签；
- 服务装好之后**不要移动或删除** `nssm.exe`：服务启动的其实是它。

日常管理：

```
.\nssm status  mpd         :: 现在什么状态
.\nssm restart mpd         :: 重启
.\nssm stop    mpd         :: 停止
.\nssm remove  mpd confirm :: 彻底删除该服务
```

## 第 4 步：遥控器怎么用

菜单一共四个：**文件**（File）、**视图**（View）、**服务器**（Server）、
**帮助**（Help）。常用的在这里：

- **文件 → 偏好设置…**：地址其实已经是对的（`localhost`、端口 `6600`），不用
  改；把“启动时自动连接”勾上；
- **服务器 → 连接 / 断开**、**更新数据库**、**重新扫描数据库**、
  **服务器信息…**；
- **文件 → Add URL…**：播放任意链接 —— 直接的网络流、`.m3u`、http 上的文件。

左边竖着一排页面：

| 页面 | 里面是什么 |
|---|---|
| 正在播放 | 大封面、标签信息、技术信息、歌词 |
| 当前播放列表 | 队列：现在在放什么、接下来放什么 |
| 音乐数据库 | 全部音乐，可以按歌手、专辑、年份、流派等任意标签分组 |
| 文件浏览 | 这些文件在磁盘上是怎么摆的 |
| 搜索 | 在 MPD 扫到的一切里搜 |
| 播放列表编辑 | 保存下来的歌单 |
| 流媒体 | 电台，见第 5 步 |

怎么点：双击一行 = 播放。右键 = 菜单（Play / Add to Queue /
Replace Queue）。队列不会自己清空，“Replace Queue” 才是清空重来的那个。

还有一个不显眼但很有用的地方：**文件 → 偏好设置… → 服务器 →
“音乐目录”**。如果 MPD 就跑在这台电脑上，把和 `mpd.conf` 里一样的路径写进去
（`C:/Music`），程序就会直接从硬盘读封面和标签 —— 比走网络又快又准。如果
MPD 在另一台电脑上，这个框请留空：程序自己会去验证这些文件在不在本机，不在
就不会去读。

## 第 5 步：电台和 git

电台是 MPD 在播：本程序只负责找到电台，然后把网址交给它。所以电台需要
`mpd.conf` 里有 `input { plugin "curl" }` —— 上面的配置里已经写了。

电台目录由几部分拼成。其中一部分是社区维护的巨型 M3U 列表，要用 **git** 从
GitHub 下载，体积约 2.4 GB。没装 git 也不会怎样：只是这一部分不会更新，其余
目录、搜索、播放全都照常。程序会直接把话说清楚：
`git … not found in PATH`。

安装 git，在普通命令行里敲一行（不需要管理员）：

```
winget install --id Git.Git -e
```

或者到 https://git-scm.com/download/win 下载安装包一路“Next”，它会自己把
git 加进 PATH。

验证（要在**新打开**的命令行窗口里：旧窗口看不到更新后的 PATH）：

```
git --version
```

如果版本号打印出来了而 gmpc-qt 还是抱怨，重启 gmpc-qt 就行 —— 它只在启动的
那一刻读一次可用程序列表。

这 2.4 GB 存在哪里：缓存目录，通常是
`C:\Users\<你>\AppData\Local\gmpc-qt\gmpc-qt\cache\streams\`。系统盘上不想放
这么多东西，可以自己指定：**文件 → 偏好设置… → 流媒体（Streams）** 里的 M3U
路径；留空即用默认位置。

第一次更新目录会因为那 2.4 GB 先征求你的同意，然后跑几分钟。下载期间，已经
下好的部分照样可以听。

## 常见问题

**程序一点声音都没有，先看哪儿？**
看窗口底部状态行。显示“未连接” = MPD 没在跑：执行 `.\nssm status mpd` 检查；
如果是手动运行的，看看那个 `mpd.exe` 窗口是不是被关了。

**显示已连接，但没有音乐。**
MPD 还不知道文件的存在：**服务器 → 更新数据库**。之后还是空的，说明
`music_directory` 指错了地方，或者里面确实没有音频文件。

**程序里在播放，音箱却没声。**
出声的是运行 MPD 的那台电脑，不是打开程序的那台。确认服务是用你自己的账户在
跑（`.\nssm get mpd ObjectName`），并确认 `mpd.exe --version` 里有 `wasapi`。

**MPD 在另一台电脑上。**
`mpd.conf` 里写 `bind_to_address "any"`，在 Windows 防火墙放行 6600 端口，
在 gmpc-qt 里把“主机”填成那台电脑的地址。音乐文件夹里的封面图就取不到了 ——
文件不在本机；在线封面和歌词照常工作。

**能不能不用 MPD？**
不能。本项目是 MPD 的客户端：没有电视，遥控器点不动。

**本程序把自己的设置存在哪？**
注册表：`HKEY_CURRENT_USER\Software\gmpc-qt\gmpc-qt`。不建议手动去改；要恢复
默认，在“偏好设置”里改就好。

**杀毒软件和 SmartScreen 报警。**
构建没有签名。它是由本仓库的自动构建流水线产出的
（`.github/workflows/windows.yml`），不是来路不明的手工包；你也可以自己从源
码编译。

**如何全部删掉。**
先 `.\nssm stop mpd`，再 `.\nssm remove mpd confirm`。然后手动删除 `C:\mpd`、
`C:\gmpc-qt` 和 `C:\Users\<你>\AppData\Local\gmpc-qt`。
