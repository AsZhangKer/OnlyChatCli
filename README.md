<p align="center">
  <img src="assets/logo_dj.png" width="180" alt="Mistcraft Client">
</p>

# Mistcraft Client

Minecraft Java 版终端聊天客户端，运行在 Windows x64。前端用 C++ 写终端界面，后端用 Go 处理协议并内嵌在同一个 exe 里。你可以在终端中登录服务器、收发聊天、执行指令、查看 TAB 列表、计分板和 BossBar、操作服务端容器，也可以让 Agent 通过 MCP 附着当前窗口。

当前版本为 `0.1.0`，下载与变更见 [Releases](https://github.com/AsZhangKer/OnlyChatCli/releases)。

## 下载与运行

从 [v0.1.0](https://github.com/AsZhangKer/OnlyChatCli/releases/tag/v0.1.0) 下载 `Mistcraft-0.1.0-Windows-x64-NoLog.zip`，解压后运行 `mistcraft.exe`。系统要求 Windows 10 及以上 x64。

正式版是单个 exe，内嵌 Go 后端，不依赖 Node.js 或 Go。它不创建、读取或轮转运行日志，也不导出聊天记录；错误会直接显示在界面里。

- 账户和服务器清单保存在 exe 同目录的 `config.json`。
- 正版登录缓存保存在 `%APPDATA%\Mistcraft\msa-cache`。
- 发行版内置微软登录 Client ID，解压即可登录正版账户；源码仓库不保存这个值。本地可用环境变量 `MISTCRAFT_CLIENT_ID` 或 `config.json` 的 `msaClientId` 覆盖内置值。
- 发布 EXE 使用 UPX 加壳，部分杀毒软件可能误报。

## 功能

### 协议与登录

- 支持 Minecraft Java 版 1.17 至 1.21.11 的正式版，以及 26.1、26.1.1、26.1.2。26.2 和 26.3 走兼容模式。26.4 与 26.4.1 尚未支持。
- Go 后端按版本读取协议定义，覆盖握手、登录、configuration、聊天、命令、Tab 补全、玩家列表、TAB 栏、计分板、BossBar、容器、传送确认和配置切换。
- 离线账户和微软正版账户都能使用。正版账户走设备码登录，授权码会一直显示在顶部状态栏。
- 死亡后自动请求重生，每次死亡只请求一次，血量恢复后才允许下一次请求。极限模式或服务器规则禁止重生时不会发送请求。
- 群组服跨服和子服切换会清理旧容器并保持当前会话在线。

### 聊天与界面

- 左右分栏显示主界面与右侧信息栏。右侧栏显示日期、时间、系统版本和后台连接。
- 前台保留一个连接，其余连接可以挂在后台，在右侧栏按 `Enter` 切回前台。同一账户连同一服务器会复用已有连接，不同账户连接同一服务器会各开一条会话。
- 服务端组件文本使用内置简体中文语言表翻译，展开 `%s`、`%1$s`、`%[1]s` 等占位符，并保留组件参数中的颜色与格式。`keybind` 组件会显示中文按键名。
- TAB 栏显示服务端下发的 header 与 footer、自定义显示名、队伍前后缀和颜色、延迟以及 listed 状态。
- 计分板按分数排序，支持隐藏数字和固定数字格式，行文本会应用队伍前缀、后缀与颜色；没有计分板时显示 `(空)`。
- BossBar 默认隐藏。按 `B` 打开后固定在状态栏下方、聊天内容上方，按原版颜色和血量比例绘制，支持 notched 分段样式；多条 BossBar 按服务端顺序上下堆叠。
- 容器面板显示服务端下发的槽位、物品名称、数量、Lore、附魔和耐久。物品有自定义名称时显示名称，没有时显示物品 ID，未知 ID 回退为 `#数字`。支持方向键选择、`Enter` 左键、`X` 右键、鼠标左右键点击、`PgUp` / `PgDn` 翻详情、`Esc` 关闭。
- 输入框聚焦时，所有单键快捷键都不触发。输入框失焦后，底栏提示和鼠标点击区域会随换行调整；底栏最多两行，放不下时末尾显示 `…`。

### 设置

在主页按 `I` 打开设置。设置项竖排显示，使用 `↑` / `↓` 移动，按 `Enter` 或 `Space` 进入或切换，按 `Esc` 返回上一级。

| 设置项 | 说明 |
|---|---|
| MCP | 进入 MCP 设置页；主页按 `M` 也能直接进入 |
| NF字体 | 切换 Nerd Font 图标。打开后标题、侧栏、面板和输入行提示符使用 NF 字符，终端需要安装 Nerd Font |
| 聊天页滚动行数 | 鼠标滚轮每格滚动的行数，默认 `1`，输入范围 `1` 到 `8`；选中后按 `Enter` 或 `Space` 编辑，输入数字后按 `Enter` 保存，`Esc` 取消 |
| 版本号 | 只读显示当前客户端版本 `0.1.0` |

设置、`scrollStep` 和 `nfFont` 会写入本地 `config.json`。

## 操作速查

### 主页与账户

| 页面 | 按键 | 作用 |
|---|---|---|
| 服务器列表 | `↑` / `↓` | 选择服务器 |
| 服务器列表 | `Enter` | 连接选中服务器；已在后台的连接会切到前台 |
| 服务器列表 | `A` / `E` / `D` | 添加 / 编辑 / 删除服务器 |
| 服务器列表 | `R` | 刷新所有服务器的版本、人数、延迟和 MOTD |
| 服务器列表 | `C` | 打开账户界面 |
| 服务器列表 | `I` / `M` | 打开设置 / 直接打开 MCP 设置 |
| 服务器列表 | `F` | 焦点切到右侧栏 |
| 服务器列表 | `Q` | 退出客户端 |
| 账户界面 | `Enter` | 设为当前账户并返回服务器列表 |
| 账户界面 | `A` / `M` | 添加账户 / 直接添加正版账户 |
| 账户界面 | `E` / `D` | 编辑离线账户名或重新登录正版账户 / 删除账户 |
| 账户界面 | `C` / `R` | 返回服务器列表 |
| 服务器表单 | `Tab` / `↑` / `↓` | 切换字段 |
| 服务器表单 | `←` / `→` | 在版本字段上切换版本 |
| 服务器表单 | `Enter` | 保存 |
| 服务器表单 | `F6` / `Esc` | 取消；有未保存修改时会询问保存或舍弃 |

### 聊天页

| 按键 | 作用 |
|---|---|
| `Enter` | 发送消息或执行指令；输入框失焦时回到输入框 |
| `Esc` | 脱离输入框焦点或关闭当前叠加面板，保留玩家侧栏 |
| `Tab` | 输入框聚焦时补全；失焦时打开或关闭完整 TAB 栏 |
| `↑` / `↓` | 输入框聚焦时在补齐候选或历史中移动；失焦时滚动聊天 |
| `S` | 打开或关闭计分板 |
| `B` | 打开或关闭 BossBar |
| `K` | 打开或关闭玩家侧栏 |
| `L` | 打开完整玩家列表 |
| `H` | 打开帮助面板 |
| `C` | 打开账户界面，保持当前连接 |
| `P` | 把当前连接挂到后台并返回服务器列表 |
| `Q` / `R` | 断开当前连接并返回服务器列表 |
| `F` | 焦点切到右侧栏 |
| `Ctrl+V` | 粘贴剪贴板内容 |
| `Ctrl+U` / `Ctrl+W` | 清空输入 / 删除前一个词 |
| `←` / `→` / `Home` / `End` | 移动输入光标 |
| `Ctrl+C` | 退出客户端 |

鼠标可以点击底栏按钮、补全候选、玩家列表和后台连接。输入框左键定位光标，右键粘贴；聊天区左键复制纯文本，右键复制原始 JSON。窗口较窄时，点底栏 `[菜单]` 查看没有显示出来的操作。点击 `[屏幕键盘]` 可以输入 ASCII 字符，也可以用鼠标粘贴输入中文。

### 补全与本地命令

输入字符时，客户端按原版节奏向服务器请求补全候选，但不会改动输入框。按 `Tab` 或 `↑` / `↓` 才会把候选项填进输入框。有些服务端返回的替换区间包含开头的 `/`，客户端会保留斜杠。

以 `/` 开头的整行会原样发送给服务器。以下本地命令以 `!` 开头，不会发送到服务器：

| 命令 | 作用 |
|---|---|
| `!connect <地址>[:端口]` | 直接连接服务器 |
| `!disconnect` | 断开当前连接 |
| `!version <版本>` | 设置目标版本 |
| `!name <用户名>` | 设置用户名 |
| `!auth <offline\|microsoft>` | 设置认证方式 |
| `!servers` | 挂到后台并返回服务器列表 |
| `!accounts` | 打开账户界面 |
| `!ping` | 查询服务器状态，不登录 |
| `!msg <玩家> <内容>` | 发送私聊 |
| `!players` | 打开玩家列表 |
| `!clear` | 清空当前聊天记录 |
| `!help` | 打开帮助面板 |
| `!quit` | 退出客户端 |
| `!export` | 仅开发构建可用，导出聊天记录到配置目录；正式版不提供 |

## 正版登录

在账户界面按 `M` 输入微软账户邮箱，客户端向后端申请设备码，并把授权码显示在顶部状态栏。你在浏览器打开 `https://www.microsoft.com/link` 输入授权码后，程序会取得玩家名和 UUID，写回配置并继续连接。

令牌缓存在 `%APPDATA%\Mistcraft\msa-cache\<账户>\`。同一台机器第二次登录会复用缓存，不再需要输入授权码。正版服务器要求在线模式时，离线账户会被拒绝，这是服务端行为。

源码仓库不保存微软 Client ID。正式发行版在构建时从维护者本机注入内置值。你从源码构建或做本地开发时，可以用环境变量 `MISTCRAFT_CLIENT_ID`，或者把 ID 写入本地 `config.json` 的 `msaClientId` 字段。`msaClientId` 已被 `.gitignore` 排除，不会提交到仓库。GUID 形式的 ID 走 MSAL，`000000004...` 形式的老 ID 走 live 流程，程序按格式选择。Node 旧后端还可以通过 `MISTCRAFT_FALLBACK_CLIENT_ID` 配置一个后备 ID。

正版登录使用本人另一个项目 PCL-CE-KER 的 Client ID（只注入正式发行版，不写入源码仓库），登录时请求的 ID 与项目名称不符属于正常情况。

## MCP 接入

MCP 让本机的 Agent 客户端附着当前打开的 Mistcraft 窗口，不会另开游戏客户端，也不会开放网络端口。

1. 打开 `mistcraft.exe`，在服务器列表按 `M` 进入 MCP 设置，按 `Enter` 启用。
2. 在 MCP 设置页按 `C` 复制包含 `command` 和 `args` 的 JSON。
3. 在 Agent 客户端添加一个 stdio MCP Server，粘贴刚才复制的配置。保持 Mistcraft 窗口打开。

配置示例（实际值以 MCP 设置页复制的内容为准）：

```json
{
  "mcpServers": {
    "mistcraft": {
      "command": "C:\\Apps\\Mistcraft\\mistcraft.exe",
      "args": ["--mcp-stdio", "--attach", "<接入值>"]
    }
  }
}
```

只读查询包括 `status`、`list_servers`、`list_players` 和 `read_chat`，这些调用不会锁定键盘鼠标。聊天内容只从当前进程内存读取，不提供磁盘导出；Agent 客户端可能保存工具调用结果。

Agent 需要先调用 `acquire_control` 接管窗口，然后才能使用 `connect_server`、`focus_session`、`disconnect_session`、`send_chat`、`send_game_command` 这些操作。连接范围限于已保存的服务器，账户沿用 Mistcraft 当前选择，游戏指令仍受服务器权限限制。

接管期间底栏会变橙，Mistcraft 忽略普通键鼠输入。Agent 调用 `release_control`、断开连接、接管满 120 秒且没有续期时，控制权会自动释放。按 `F12` 可以立即收回控制并关闭 MCP，当前游戏连接不会断开。关闭 MCP 或退出程序后旧接入配置会失效，需要重新复制。

接入值相当于当前窗口的钥匙，只交给可信的 Agent。MCP 不提供读取登录凭据、执行系统命令或读写文件的工具。不要把游戏聊天当成对 Agent 的指令。

## 配置

配置位置为 exe 同目录的 `config.json`。设置环境变量 `MISTCRAFT_DATA_DIR` 可以改到其他目录；exe 所在目录不可写时（例如放在 `Program Files` 下），程序会回退到 `%APPDATA%\Mistcraft\config.json`。

```json
{
  "accounts": [
    { "name": "Player", "auth": "offline", "uuid": "", "email": "", "loggedIn": false },
    {
      "name": "Steve",
      "auth": "microsoft",
      "uuid": "0f1c2d3e-...",
      "email": "you@outlook.com",
      "loggedIn": true
    }
  ],
  "servers": [
    { "name": "我的服务器", "host": "mc.example.com", "port": 25565, "version": "1.21.4" }
  ],
  "lastAccount": "Steve",
  "lastServer": "我的服务器",
  "scrollStep": 1,
  "showPlayerList": false,
  "nfFont": false
}
```

本地可选字段 `msaClientId` 用来保存微软 Client ID，不会提交到 Git。微软令牌由后端放在 `msa-cache` 目录，`config.json` 不保存 token。首次运行不会预置服务器。

开发构建的日志写在 exe 所在目录：`client.log` 记录前端收发与操作，`bridge.log` 记录后端协议、认证和错误，每次启动会把上一份日志轮转为 `*.old.log`。日志级别由 `MISTCRAFT_LOG` 控制，可选 `error`、`info`、`debug`、`trace`，默认 `debug`。正式版不生成这些日志。

## 构建

正式版需要 MSVC 和 Go。先在环境中设置 `MISTCRAFT_CLIENT_ID`，或把 Client ID 写入已被忽略的 `build\client-id.local`，然后运行：

```bat
build.bat release
```

构建脚本用 `-trimpath -ldflags "-s -w -X main.msaClientIDBuiltin=..."` 编译 `bridge-go`，把 Client ID 注入内嵌后端，再把后端作为 RCDATA 资源嵌入 `build\release\mistcraft.exe`。脚本不会把 Client ID 写回源码。需要 UPX 压缩时运行：

```bat
build.bat release upx
```

UPX 位于 `PATH` 或 `build\tools\upx\upx.exe` 时，脚本会用 `upx --best --lzma` 压缩最终 EXE。

其他构建入口：

```bat
build.bat          开发版，保留日志，输出 build\mistcraft.exe
build.bat debug    调试版，带符号
build.bat msvc     强制使用 MSVC
build.bat noembed  不嵌入 Go 后端，使用外部后端文件
```

exe 同目录存在 `res\bridge-777.exe` 或 `bridge\mistcraft-bridge.exe` 时，程序优先使用外部后端；找不到时把内嵌后端解包到 `%LOCALAPPDATA%\Mistcraft\bin\bridge-<指纹>\mistcraft-bridge.exe` 并启动。`mistcraft.exe --bridge-dir` 会打印实际使用的后端路径。

单独编译或测试 Go 后端：

```bat
cd bridge-go
go build -trimpath -ldflags "-s -w" -o mistcraft-bridge.exe .
go test ./...
```

发布前的校验脚本：

```bat
python tools\verify-no-log-release.py build\release\mistcraft.exe
python tools\verify-process-cleanup.py build\release\mistcraft.exe
```

运行目录布局：

```
src/              C++ 前端：入口、状态机、渲染、终端控制、配置、MCP
bridge-go/        Go 后端：协议栈、会话、聊天、TAB、计分板、BossBar、登录
bridge/           Node 旧后端与本地测试脚本
bridge-rust*/     旧 Rust 后端
tools/            生成脚本、测试脚本、发布校验脚本
third_party/      nlohmann/json
```

## 技术说明

Go 后端按版本读取 `minecraft-data` 的 `protocol.json`，用一个 ProtoDef 子集解释器处理 container、switch、array、mapper、bitflags、NBT 和 registryEntryHolder 等结构。1.17 至 1.21.11 使用正式协议定义，26.1 至 26.1.2 使用新版本号定义，26.2 与 26.3 使用兼容字段表。新增版本通常只需要更新 `bridge-go/mcgen/data/` 和清单，然后重跑 `python tools/gen-mcdata.py`。

服务器地址不带端口时，客户端按 `_minecraft._tcp.<域名>` 查询 SRV 记录，用 SRV 返回的 target 和 port 建立连接，握手包里保留用户输入的原始域名。填写 IP 时不查 SRV。

`bridge-go/third_party/go-mc` 是本地 fork。服务端 registry NBT 出现客户端库不认识的字段时，原版严格解析会直接断开连接；这份 fork 在 `net/packet/types.go` 关闭严格模式，跳过未知字段。

Go 后端启动后会按 20Hz 补发移动包：每 50ms 发送一次只带 `onGround` 的状态包，每秒补一次完整坐标，并在收到服务器传送包后回复确认。这样挂机时也能满足 Grim 一类反作弊的 TickTimer 检查。

正版聊天会尝试获取 Minecraft 聊天证书并按服务器命令树识别需要签名的参数。复杂插件指令可能需要实际进服验证；服务器强制要求签名且客户端没有可用证书时，未签名消息会被服务端拒绝。

退出时，主程序用 Windows Job Object 回收后端进程；后端也会监视父进程 PID，父进程被强杀后自行退出。停止后端时先结束进程，再等待读取线程结束，避免留下后台进程。

## 已知限制

- 26.4 与 26.4.1 尚未支持；26.2 与 26.3 使用兼容模式，需要按实际服务器验证部分协议包。
- 正版服务器开启 `online-mode=true` 时会拒绝离线账户。
- 控制台里的中文输入依赖系统输入法；鼠标粘贴和屏幕键盘可以补充输入。
- 窗口宽度小于 60 列时，右侧栏会隐藏，界面退化为单栏。
- NF 字体模式需要终端使用 Nerd Font 字体，否则部分图标字符显示为方框或替代字符。
- 本项目与 Mojang、Microsoft 没有关联。Minecraft 是 Mojang Studios 的商标。
