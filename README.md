# Mistcraft Client

Minecraft Java 版终端客户端。C++ 实现界面与交互，Go 后端负责协议。

## 为什么是这种结构

Minecraft 协议在 C++ 生态没有可用的成熟库，而各版本之间横跨 configuration 状态引入、
物品数据组件化、聊天组件改 NBT 编码等断层，手写包表错误率极高。

因此本项目把职责切开：

```
mistcraft.exe (C++)
  ├── 终端控制（Win32 控制台 + ANSI）
  ├── 界面渲染与布局（UTF-8 宽度、ANSI 序列处理）
  ├── 键盘与鼠标事件
  ├── 配置持久化
  └── 应用状态机
        │  NDJSON over stdio
        ▼
  mistcraft-bridge.exe (Go)
  ├── go-mc（协议 / NBT / 聊天 / 玩家列表）
  ├── 多连接会话管理
  ├── 微软正版登录（设备码 → XBL → XSTS → Minecraft）
  └── 加密、压缩
```

后端只做协议适配，不参与渲染，不做区块解析，因此不存在界面卡顿。
C++ 侧不涉及任何协议细节，只消费事件。

后端支持**同时维持多个连接**：每条命令可以带 `session` 字段，事件原样带回，
前端据此把前台的连接和挂在后台的连接分开处理。

### 后端沿革与选型

最初用 Node（mineflayer / node-minecraft-protocol）实现，好处是版本覆盖广（1.17 ~ 26.x），
代价是 `node_modules` 有 515 MB，且常驻内存 90–170 MB。

现在默认后端换成了 **Go + go-mc**：

| | Node 版 | Go 版（当前默认） |
|---|---|---|
| 分发体积 | 515 MB（node_modules + 需另装 Node） | **11 MB 单文件，无运行时依赖** |
| 常驻内存 | 90–170 MB | **14 MB 上下** |
| 支持版本 | 1.17 ~ 26.x | **1.20.1** |

> **版本限制**：go-mc 一个库版本只对应一个 Minecraft 版本。当前后端固定为 **1.20.1**，
> 连其它版本会被服务器拒绝。`bridge\bridge.js`（Node 版脚本）仍然保留，
> 需要 26.x 支持时把 `node_modules` 放回 `bridge\` 并删掉 `mistcraft-bridge.exe` 即可回退。
> 前端启动时会**优先使用 `mistcraft-bridge.exe`**，找不到才回退到 `bridge.js`。


### 多版本协议栈（数据驱动，1.17 ~ 26.3）

Go 后端按版本选择协议数据：1.17～26.1.2 使用 minecraft-data 定义（包括 1.20 / 1.20.1）；26.2 / 26.3 使用仓库协议包号表与 26.1 的兼容字段定义。26.3 的传送确认单独携带坐标和视角；其它协议包仍需按实服表现验证。

数据驱动协议栈内嵌了 PrismarineJS/minecraft-data 的 `protocol.json`（内含 26.3 兼容表，gzip 后约 410KB，放在 `bridge-go/mcgen/data/`），
用一个小型 ProtoDef 解释器按定义编解码数据包（container / switch / array / option / mapper / bitflags / bitfield /
registryEntryHolder / NBT 等）。以后加版本通常不用改代码，重新跑 `python tools/gen-mcdata.py` 更新数据和清单即可。

覆盖的正式版：1.17、1.17.1、1.18、1.18.1、1.18.2、1.19、1.19.1、1.19.2、1.19.3、1.19.4、1.20、1.20.1、
1.20.2、1.20.3、1.20.4、1.20.5、1.20.6、1.21、1.21.1、1.21.2、1.21.3、1.21.4、1.21.5、1.21.6、1.21.7、
1.21.8、1.21.9、1.21.10、1.21.11、26.1、26.1.1、26.1.2，外加兼容模式的 26.2 / 26.3。
**26.4 / 26.4.1（协议 778 / 779）目前没有协议定义数据，还不支持。**

能力：离线登录（含 RSA + AES/CFB8 加密、zlib 压缩）、configuration 状态（known_packs / code_of_conduct，
registry_data 跳过）、聊天收发（system_chat / player_chat / profileless_chat / 1.17 的旧 chat 包）、命令、
Tab 补全、玩家列表（1.17 老格式与 1.19.3+ 位掩码格式）、完整 TAB 栏（header/footer、自定义显示名、队伍前后缀、listed、排序优先级）、计分板侧边栏、BossBar、keep_alive、服务器传送确认、配置切换和区块批次回执。服务端组件文本会用内置语言表翻译本地化键并展开 `%s` / `%1$s` / `%[1]s` 占位符。
Go 后端默认启用死亡自动重生：收到服务器发来的非正血量时请求一次；血量恢复后才会为下一次死亡重新请求。极限模式或服务器规则不允许重生时，客户端不会强制重生。

容器与服务端转移：服务端下发的 `open_window` / `window_items` / `set_slot` / `close_window` / `craft_progress_bar`
会被解析为终端容器面板，显示槽位、物品名称（有自定义名称显示名称，没有则显示 `dirt` / `diamond` 这样的物品 ID，未知 ID 才回退数字）、数量、Lore、附魔和耐久等；支持方向键选择、
Enter 左键、X 右键、鼠标直接左右键点击槽位，PgUp/PgDn 翻详情，Esc 发送关闭容器。客户端不会主动右键方块开容器，
只处理服务端打开/更新的容器。登录、配置和游戏阶段的 `transfer` 包会让当前会话重连到目标地址；群组服在同一连接上
切子服（重新下发 Join Game / Respawn）时也会关闭旧容器并继续保持在线。

本地测试（假服务器用同一份 protocol.json 扮演服务端，逐版本跑完整流程：握手 → 登录 → 配置 → 进游戏 → 聊天收发 / 命令 / 补全 / 玩家列表 / 踢出）：

```
cd bridge-go
go test .        # TestGenAllVersions: 32 个版本名；TestGenEncryptedCompressed: 21 套协议文件的加密+压缩
```

## 界面结构

整屏按 **7 : 3** 切成左右两栏，最下面一行是常驻快捷键提示栏：

```
┌───────────────────────────────────────────┬──────────────────┐
│ 左栏：服务器列表 / 表单 / 账户 / 聊天        │ 右栏：常驻信息     │
│                                           │  2026-11-30      │
│                                           │  19:25:03        │
│                                           │  Windows 10      │
│                                           │                  │
│                                           │  后台连接 (1)     │
│                                           │  > 生存服         │
│                                           │    游戏中  28ms   │
├───────────────────────────────────────────┴──────────────────┤
│ ↑↓ 选择  Enter 连接  A 添加  E 编辑  D 删除  C 账户  R 刷新 … │ ← 常驻提示栏
└──────────────────────────────────────────────────────────────┘
```

最后一行蓝底白字，**任何页面都显示**，内容跟着当前页面和焦点自动变化。

左栏在四个界面之间切换：

```
ServerList  ←→  AccountList
    │                 
    ├─ A/E ──→ ServerEdit
    │
    └─ Enter ──→ Chat  ←→  Help / PlayerList（面板）
```

| 界面 | 说明 |
|---|---|
| 服务器列表 | 启动默认界面。每台服务器占两行：名称/地址/版本，MOTD/人数/延迟（MOTD 的 § 颜色码会转成实际颜色，多行会合并成一行显示） |
| 服务器表单 | 填写名称、地址、端口、版本 |
| 账户 | 离线账户与正版账户，每项两行：玩家名（正版金色/离线绿色），UUID + 类型 |
| 聊天 | 连接后的主界面，含玩家侧栏与帮助面板 |

右栏固定显示日期、时间、系统版本，第五行起是挂在后台的服务器连接。

## 目录结构

```
MistcraftClient/
├── build.bat              构建脚本
├── src/
│   ├── main.cpp           入口与主循环
│   ├── app.hpp/.cpp       状态机、会话管理、界面流转、事件处理
│   ├── tui.hpp            渲染层（左右分栏 + 四个界面 + 面板 + 对话框 + 提示栏）
│   ├── term.hpp           终端控制（raw 模式、按键队列、鼠标、剪贴板、ANSI）
│   ├── bridge.hpp         子进程与管道管理
│   ├── utf8.hpp           UTF-8 解码、显示宽度、折行、截断
│   ├── config.hpp/.cpp    配置读写
│   └── selftest.cpp       渲染自检（不依赖终端，用临时目录隔离配置）
├── bridge/
│   ├── mistcraft-bridge.exe  协议后端（Go，优先使用）
│   ├── bridge.js             协议后端（Node 旧版，需 node_modules）
│   ├── mock-server.mjs    本地测试服务器（离线模式，无需 Java）
│   ├── test-bridge.mjs    后端功能测试
│   ├── test-sessions.mjs  多会话同时在线测试
│   └── debug.mjs          连接问题诊断
├── bridge-go/              Go 后端源码
│   ├── main.go             NDJSON 入口、命令分发
│   ├── session.go          会话、聊天、补全、玩家列表
│   ├── stats.go            状态栏（经验/游戏模式/维度/品牌/TPS）
│   ├── move.go             移动包补发（反作弊兼容）
│   └── auth.go             微软正版登录
├── tools/
│   ├── sim-key.ps1        向目标控制台注入按键
│   ├── sim-paste.ps1      往剪贴板放文本并给目标控制台发 Ctrl+V
│   ├── sim-mouse.ps1      向目标控制台注入鼠标事件
│   └── smoke-test.ps1     端到端冒烟测试
└── third_party/
    └── json.hpp           nlohmann/json
```

## 日志（排查问题时看这里）

程序会在 exe 同目录写两份日志，UTF-8，每行都实时刷盘，运行中就能打开看：

| 文件 | 内容 |
|---|---|
| `client.log` | 前端流水：启动参数、**发给后端的每一行 JSON**、**收到的每一行事件 JSON**、连接/断开/切换账户等动作 |
| `bridge.log` | 后端细节：版本探测结果（含完整 ping JSON）、createBot 选项、认证流程、每条收发消息（含原始 JSON 组件）、补全请求/响应、协议错误与堆栈、踢出原因 |
| `client.old.log` / `bridge.old.log` | 上一次运行的同名日志 |

每次启动会轮转：本次写 `*.log`，上一次挪到 `*.old.log`，所以「崩了重启再问」也有现场。

日志级别（环境变量控制，默认 `debug`）：

```
set MISTCRAFT_LOG=info    只记关键事件（连接、状态、错误、发送内容）
set MISTCRAFT_LOG=debug   再加：每条消息、补全细节、ping 原始返回（默认）
set MISTCRAFT_LOG=trace   最啰嗦，包含底层包事件
set MISTCRAFT_LOG=error   只记错误
```

几类典型问题的判断方法：

- **发不出话**：在 `bridge.log` 里搜 `chat channel` 和 `send`，能看到走的签名通道、原文、是否有异常；
- **连接被断开**：搜 `end` / `kicked` / `error`，里面有 `reason` 原文与 `stack`；
- **协议解析错位**：搜 `Parse error`，同时能看到当时用的是哪个版本（`probe` 行会给出协议号）；
- **前端和后端对不上**：拿 `client.log` 的 `[send]` 行去 `bridge.log` 里对时间戳，看指令到底有没有到后端。

把 `client.log` + `bridge.log`（必要时连 `.old.log` 一起）发过来就能定位。

## MCP：让 Agent 操作当前窗口

1. 正常打开 `mistcraft.exe`，在服务器列表按 **M** 进入 MCP 设置。按 **Enter** 启用，再按 **C** 复制接入配置。
2. 在同一台 Windows 电脑、同一 Windows 用户下的 Agent 客户端添加一个 **stdio** MCP Server。支持导入 `mcpServers` JSON 的客户端可以直接粘贴；分开填写时，`command` 是 `mistcraft.exe` 的完整路径，`args` 是三个参数。无需安装额外程序，也不开放网络端口。
3. 保持原 Mistcraft 窗口打开。可以先让 Agent 调用 `status` 查看会话，或用 `list_servers` 查看保存的服务器。

配置示例（以 **M → Enter → C** 实际复制的值为准）：

```json
{
  "mcpServers": {
    "mistcraft": {
      "command": "C:\\Apps\\Mistcraft\\mistcraft.exe",
      "args": ["--mcp-stdio", "--attach", "<M 页面生成的接入值>"]
    }
  }
}
```

- **只读：** `status`、`list_servers`、`list_players`、`read_chat` 不锁键鼠。聊天只从当前进程内存读取，不提供文件导出；Agent 客户端可能自行保存工具结果。
- **操作：** Agent 先调用 `acquire_control`，再用 `connect_server`、`focus_session`、`disconnect_session`、`send_chat` 或 `send_game_command`。连接仅限已保存的服务器，使用 Mistcraft 当前选择的账户；游戏命令仍受服务器权限限制。
- **收回：** 接管期间底栏变橙，Mistcraft 忽略普通键鼠输入。Agent 调用 `release_control`、断开连接或 120 秒接管到期时会自动解锁。按 **F12** 可立即收回并关闭 MCP，不会断开游戏连接。关闭 MCP 或退出程序后旧配置失效，需要重新复制。

接入值相当于当前窗口的钥匙，只交给你信任的 Agent。MCP 不提供读取登录凭据、系统命令或文件操作的工具；不要把游戏里的聊天内容当成对 Agent 的指令。

## 构建

`build.bat release` 用 MSVC 构建无日志单文件正式版，产物为 `build\release\mistcraft.exe`，只用内嵌 Go 后端。它不创建、轮转或读取运行日志，也不提供聊天记录导出；仍会显示即时错误，保存 `config.json` 和正版登录所需的凭据缓存。普通开发构建保留日志功能。

正式版构建时需要把微软 Client ID 从本机注入到内嵌 Go 后端：设置环境变量 `MISTCRAFT_CLIENT_ID`，或写入 `build\client-id.local`（已被 `.gitignore` 排除）。`build.bat release` 不会把该值写回源码或提交到仓库。`build.bat release upx` 会在构建完成后使用 `upx --best --lzma` 压缩最终 EXE（UPX 位于 PATH 或 `build\tools\upx\upx.exe`）。

Windows 上两种工具链都能用：优先 MinGW-w64（`C:\mingw64\bin\g++.exe`），没有则用 MSVC
（`vswhere` 找 Visual Studio 的 C++ 工具集）。

```
build.bat                发布版（单文件，内嵌 Go 后端）
build.bat release upx    发布版并用 UPX 加壳
build.bat debug          调试版，带符号
build.bat msvc           强制 MSVC
build.bat noembed        不内嵌 Go 后端（老的两文件布局）
```

发布产物是**一个 exe**：`build/mistcraft.exe`（约 9.8 MB），里面已经装了前端 + Go 协议后端。
构建脚本会先用 Go 工具集（默认 `C:\Program Files\Go\bin\go.exe`）以
`-trimpath -ldflags "-s -w"` 重编 `bridge-go`，把产物作为 RCDATA 资源（`BRIDGE_EXE`）
用 `rc.exe` 打进 exe；没有 Go 工具链时会退回用已有的 `bridge\mistcraft-bridge.exe` 嵌入。
**客户端正在运行时也能直接构建**：脚本先编译到临时文件，再把旧 exe 改名成
`mistcraft.old.exe`、把新的换上去，旧进程继续用旧映像跑完。

运行时的行为：
- exe 同目录若有外部后端（`res\bridge-777.exe` 或 `bridge\mistcraft-bridge.exe`），优先用它（开发调试方便）；
- 否则把内嵌后端解包到 `%LOCALAPPDATA%\Mistcraft\bin\bridge-<指纹>\mistcraft-bridge.exe`
  （按内容缓存，同一个后端只解包一次），然后启动它；
- `mistcraft.exe --bridge-dir` 可以打印实际使用的后端路径。

单独编 Go 后端（可选）：

```
cd bridge-go
go build -trimpath -ldflags "-s -w" -o mistcraft-bridge.exe .
```

`go test .` 跑协议栈测试（见上文「多版本协议栈」）；数据驱动协议栈的数据
`bridge-go/mcgen/data/*.json.gz` 可以用 `python tools/gen-mcdata.py` 重新生成；
容器物品 ID → 名称表 `bridge-go/mcgen/items/*.json.gz` 用 `python tools/gen-mcitems.py` 重新生成。

Node 旧后端（仅在需要 26.x 支持时）需要先把 `node_modules` 放回 `bridge/`：

```
cd bridge
npm install
```

## 使用

直接运行 `build/mistcraft.exe`。

首次启动服务器列表为空，按 `A` 添加一个服务器：

| 字段 | 说明 |
|---|---|
| 名称 | 显示用，留空则使用地址 |
| 地址 | 域名或 IP |
| 端口 | 默认 25565 |
| 版本 | `auto` / `1.21.4` / `1.20.1`，用左右方向键切换 |

保存后回到列表，选中按 Enter 连接。

### 鼠标操作

底栏按钮可直接点；方括号里的键是快捷键，例如 `[C]账户` 可点击，也可按 C。窗口较窄时，点 `[菜单]` 翻页查看其余操作和快捷键。聊天输入框聚焦时，点 `[聊天操作]` 可切到帮助、玩家、挂后台、账户、断开等操作。输入框左键定位光标、右键粘贴；聊天记录左键复制文本、右键复制原始消息。补全候选和玩家列表可以直接点，后台连接可点选后再点一次切回前台。服务器表单可点字段与上一个／下一个版本，保存和舍弃弹窗也有按钮。

编辑服务器、账户或聊天时，可从菜单打开 `[屏幕键盘]` 输入 ASCII 字符，也可用鼠标点粘贴输入中文；原有键盘和系统输入法仍可正常使用。

### 服务器列表按键

| 按键 | 作用 |
|---|---|
| ↑ / ↓ | 选择服务器 |
| Enter | 连接选中项（已在后台连接的直接切到前台） |
| I | 进入设置界面（竖排设置项：MCP / NF字体 / 聊天页滚动行数 / 版本号；↑↓ 选择，Enter 或 Space 进入/切换） |
| M | 直接进入 MCP 设置页 |
| A | 添加服务器 |
| E | 编辑选中项 |
| D | 删除选中项 |
| C | 打开账户界面 |
| R | 刷新所有服务器的状态（版本、人数、延迟、MOTD） |
| Q | 退出客户端 |
| F | 焦点切到右侧栏 |
| 鼠标滚轮 / 点击 | 切换选中项；再次点击同一项则连接 |

### 服务器表单按键

| 按键 | 作用 |
|---|---|
| Tab / ↑ / ↓ | 切换字段 |
| ← / → | 在版本字段上切换版本 |
| Enter | 保存 |
| F6 / Esc | 取消（有未保存修改时会先问 保存 A / 舍弃 D） |
| Ctrl+V | 粘贴到当前字段 |
| F | 焦点在版本行时把焦点切到右侧栏 |

### 账户界面按键

| 按键 | 作用 |
|---|---|
| ↑ / ↓ | 选择账户 |
| Enter | 设为当前账户并返回服务器列表 |
| A | 添加账户（输入名字；输入时按 Tab 在「离线 / 正版」之间切换） |
| M | 直接添加正版账户（输入微软账户邮箱） |
| E | 编辑离线账户名；正版账户则是重新登录 |
| D | 删除选中账户 |
| C / R | 返回服务器列表 |
| Q | 退出客户端 |
| F | 焦点切到右侧栏 |

正版账户走的是微软设备码（device code）流程：添加时后端会向微软申请一个
授权码，界面上直接显示 `请在浏览器打开 https://www.microsoft.com/link 输入代码 XXXXXXXX`，
**授权码同时常驻在顶部状态栏**（不会被聊天刷走）。在浏览器里授权后，程序会自动拿到
真实玩家名和 UUID，写回配置，并自动继续连接，不需要手动重试。

> 第一次用正版账户连服时一定会要求一次授权（大约十几秒）。授权完成前进不了游戏，
> 此时发消息会提示「正在等正版授权」，不会静默失败。

**微软 Client ID**：源码仓库不包含任何 Client ID。正式发行版在构建时由维护者从本机注入
一份内置 Client ID，因此开箱即可正版登录；源码构建或本地开发需要自行配置：

```
set MISTCRAFT_CLIENT_ID=你的 Azure 应用 ID
```

也可以把 ID 写到本地 `config.json`（与 EXE 同目录，已被 `.gitignore` 排除）的
`msaClientId` 字段，程序启动时会注入给后端（优先级高于发行版内置值）：

```json
{ "msaClientId": "你的 Azure 应用 ID" }
```

GUID 形式的 ID 走 MSAL，`000000004...` 形式的老 ID 走 live，程序按格式自动选择。
如果 Azure 应用被拒（`invalid_client` / `invalid_scope`），Node 后端可额外设置
`MISTCRAFT_FALLBACK_CLIENT_ID` 作为后备 ID 再试一次；未配置时不会重试。

登录成功的账户名字显示为**金色**，离线账户是**绿色**，第二行显示 UUID 与类型。

令牌缓存在 `%APPDATA%\Mistcraft\msa-cache\<账户>\`，按账户分目录，多账户互不覆盖。
第二次之后连接会直接复用缓存，不再要授权码。

### 聊天界面按键

焦点规则：**焦点在输入框时，所有单键快捷键都不生效**，可以放心打字。

| 按键 | 作用 |
|---|---|
| Esc | 只脱离输入框焦点 / 关闭当前叠加面板，**不会**关掉玩家侧栏 |
| Tab | 焦点在输入框时是补全；不在时打开/关闭服务端下发的完整 TAB 列表（header / footer / 自定义显示名 / 队伍前后缀 / 延迟） |
| S | 计分板侧边栏开/关（焦点不在输入框时；没有计分板显示 `(空)`） |
| B | 顶部 BossBar 区域开/关（焦点不在输入框时；固定在聊天页顶部并压缩聊天区高度，多条按服务端顺序上下堆叠） |
| K | 玩家侧栏开/关（只有 K 能关它） |
| L | 完整玩家列表（焦点不在输入框时） |
| H | 帮助面板（焦点不在输入框时） |
| Enter | 发送消息或执行命令（补全已经填进输入框，不再二次确认）；焦点不在输入框时回到输入框 |
| Tab（补全中） | 把下一项直接填进输入框，可连续按逐个轮换 |
| ↑ / ↓ | 焦点在输入框时：补全面板里切换候选并填入，否则翻历史；焦点不在输入框时：滚动聊天 |
| 空格 | 普通字符，**不会**触发补全 |
| Ctrl+V | 粘贴剪贴板（整段一次插入） |
| 输入行右键 | 同上，粘贴 |
| ← / → / Home / End | 移动输入光标 |
| Ctrl+U / Ctrl+W | 清空输入 / 删除前一个词 |
| C | 账户界面（连接保持） |
| P | 把当前服务器挂到后台，回服务器列表（连接保持） |
| Q / R | 退出当前服务器（断开连接）并回列表 |
| F | 焦点切到右侧栏 |
| 鼠标滚轮 | 滚动聊天 |
| 鼠标左键 / 右键（聊天区） | 复制纯文本 / 复制原始 JSON |
| Ctrl+C | 退出客户端 |

> 输入框失焦时，输入行右侧会显示 `[Enter 回到输入框]`，一眼能看出为什么打字没反应。
> 没进入游戏就发消息会直接提示原因（例如正在等正版授权），不会静默丢掉。

### 常驻提示栏

屏幕最后一行是蓝底白字的快捷键提示，任何页面都在，内容自动适配：

- 服务器列表：`↑↓ 选择 Enter 连接 A 添加 E 编辑 D 删除 C 账户 R 刷新状态 Q 退出 F 右栏`
- 服务器表单：`Tab/↑↓ 切换字段 ←→ 切换版本 Enter 保存 F6/Esc 取消`
- 账户界面：`Enter 使用 A 添加 M 添加正版 E 编辑/重登 D 删除 C/R 返回 Q 退出 F 右栏`
- 聊天（输入框聚焦）：`Enter 发送 Tab 补全 ↑↓ 候选/历史 ←→ 移动光标 Ctrl+V 粘贴 Esc 脱离输入框`
- 聊天（未聚焦）：`Enter 输入 Tab TAB列表 S 计分板 B Boss栏 H 帮助 K 玩家侧栏 L 玩家列表 P 挂后台 C 账户 Q 断开 F 右栏`
- 底栏只展示自定义快捷键；一行放不下会折成最多两行，仍放不下时末尾显示 `…`（完整操作在 `[菜单]` 中）
- 玩家列表面板：`↑↓ 选择 Enter 私聊 L/Esc 关闭列表`
- TAB / 计分板面板：`↑↓ PgUp/PgDn 滚动 Esc 关闭`
- 右侧栏：`↑↓ 选择后台连接 Enter 切回前台 F/Esc 回到左栏`

### 右侧栏与后台连接

- 任意界面按 `F` 把焦点切到右栏，`↑ / ↓` 选择后台连接。
- 按 `Enter` 把选中的后台连接切回前台。
  - 如果此时前台还挂着一个服务器，会弹窗询问：**转移后台 `<A>`** / **直接关闭 `<D>`**。
  - 如果此时正在改服务器信息且有未保存内容，会先弹窗询问：**保存 `<A>`** / **舍弃 `<D>`**。
- `F` 或 `Esc` 回到左栏。
- 弹窗是 TUI 内的叠加层，不是 Win32 窗口。

右栏每个连接占两行：第一行服务器名，第二行「账户名 + 连接状态 + 延迟」，
正版账户名后面带一个金色 `*`。同一台服务器可以同时挂多个不同账户的连接。

### 多账户与连接去重

连接的身份是 **认证方式 + 账户名 + 服务器地址**，所以：

- 用同一个账户连同一台服务器 → 复用已有连接（哪怕它挂在后台，也直接拉回前台）
- 用另一个账户连同服务器 → **新开一条连接**，两条可以同时在线
- 同一个账户连不同服务器 → 也是各自独立的连接

连接已经断开但会话还在时，再连一次会复用该会话并重新连接，不会堆出重复条目。

### 命令

聊天直接输入即可。**以 `/` 开头的整行会原样发送给服务器**（与原版行为一致），
`/reg`、`/login`、`/list`、`/help` 等服务器指令都走这条路。

本地客户端命令用 `!` 前缀，不会被发送到服务器：

| 命令 | 说明 |
|---|---|
| `!connect <地址>[:端口]` | 直接连接 |
| `!disconnect` | 断开当前连接 |
| `!version <版本>` | 设置目标版本（列表由后端下发，含 1.17~26.x） |
| `!name <用户名>` | 设置用户名 |
| `!auth <offline\|microsoft>` | 认证方式 |
| `!servers` | 挂后台并返回服务器列表 |
| `!accounts` | 打开账户界面 |
| `!ping` | 查询服务器状态，不登录 |
| `!msg <玩家> <内容>` | 私聊 |
| `!players` | 玩家列表 |
| `!export` | 导出聊天记录到配置目录 |
| `!clear` | 清空聊天记录 |
| `!help` | 帮助面板 |
| `!quit` | 退出 |

补全行为（以 `/gamemode` 为例）：

1. **每敲一个字符都会重新向服务器要一次候选**（原版行为），所以输入 `/gamemode c`
   只会剩下 `creative`；空格之后的参数位置同样会补。
2. 按一次 `Tab` → 把当前候选填进输入框；再按一次 → 换下一个。
3. `↑ / ↓` 也可以直接切换并填入。
4. `Enter` 直接发送输入框里的内容。
5. 退格也会重新筛选候选。

**输入字符本身不会改动输入框**：打 `/` 时只是把候选面板打开，
不会把第一个候选自动填进去（否则你打 `/list` 会被改成 `/help list`）。
只有按 `Tab` 或 `↑↓` 才会把候选填进输入框。

**以 `/` 开头的命令，斜杠永远不会被候选顶掉**：有些服务端返回的替换区间会把
第 0 个字符（`/`）一起包含进去，客户端会强制保护它。

### 聊天记录操作

在聊天区**左键单击**某一行复制其纯文本，**右键单击**复制该条消息的原始 JSON。
两者都会写入系统剪贴板并在状态栏提示。在输入行右键则是粘贴。

### 1.21.9+ 服务器的包解析问题（重要）

从你的日志里定位到的真实故障：

```
[error] [event] bot error {"message":"Parse error for play.toClient: Read error for undefined :
        array size is abnormally large, not reading: 1751216752",
        "stack":"... at Object.intArray ... at Object.nbtSwitch ..."}
```

`1751216752` 是 `0x68656C70`，也就是字符串 **"help"** 的四个字节——某个包里的 NBT 数据被读偏了几字节，
把聊天文本当成了 `int_array` 的长度。老版本 protodef 对 1.21.9+ 的 NBT 结构定义有偏差，
而且这种错误**只在正版身份下才触发**（服务器会下发带签名数据的包），所以会出现「离线正常、正版一进去就断」。

以前这种解析异常会一路冒泡把整条连接拆掉，表现就是「进游戏不到一秒掉线、发什么都无效」。

现在的处理是 **跳过坏包、保住连接**：

- nmp 的帧切分按长度前缀做，每个包是独立 buffer，**单个包解析失败不会影响后续包的边界**；
- 客户端拦截了解析异常，把坏包丢掉、记下包 id 与包名，然后继续解析下一个包；
- 这个守卫装在 handshaking / login / configuration / play 四个协议状态上（nmp 每切一个状态会重建解析器，所以挂钩在 `setSerializer` 上）。

日志里能看到被跳过的包，方便后续针对性修补定义：

```
[error] [packet] parse failed, skipped id=0x52 name=player_info_update state=play {length:..., hex:"...", err:"..."}
```

> 仍然有问题时，把 `bridge.log` 里 `[packet] parse failed` 这几行发我——里面带包 id、包名和原始十六进制，
> 可以直接改协议定义把那个包真正修对，而不是跳过。

### 聊天签名（正版能进服却发不出话的原因）

1.19+ 的客户端可以走「签名聊天」：正版账号会拿到聊天签名证书，发出去的消息带 RSA 签名。
但签名报文的结构在不同版本里改过好几次（1.21.5 加 checksum、1.21.9 又改），
mineflayer 对很新的版本经常对不上——**服务端收到一个字段不匹配的包会直接丢弃，
不报错**。表现就是：能看见别人说话、自己发的没反应，指令也一样没反应。

本客户端在连接时统一使用 `disableChatSigning`，让正版也走和离线一样的**未签名通道**。
离线服务器（online-mode=false）普遍接受未签名消息，这条路径已被离线账号验证可用。

> 如果你的服务器是 **online-mode=true 且 enforce-secure-profile=true**（强制签名），
> 未签名消息会被拒绝。那种情况下正版账号必须在游戏内完成一次安全配置，属于少数情况。

后端日志里会打一行 `chat channel: signed` / `chat channel: unsigned`，
连上去发一条消息后看 `bridge.log` 就能确认走的哪条通道。

### 反作弊兼容（重要）

mineflayer 作为纯聊天 bot，在 1.21.2+ 上有两处会触发 Grim 的 TickTimer：

1. **从未发送 `tick_end` 包**。1.21.2 起客户端每个游戏 tick 结束时必须发送
   `tick_end`，Grim 靠它确认 tick 完整，否则持续累加违规（表现为
   `TickTimer (x480) type=flying`）。
2. **物理循环导致每 tick 重发看包**。`updatePosition` 里 `lastSentYaw` 以微小增量
   追赶目标角度，浮点误差使其永远追不上，`lookUpdated` 恒真；`onGround` 在物理
   模拟下反复翻转也会触发额外 flight 包。

客户端的处理方式：关闭 mineflayer 物理模拟，拦截其所有移动包，改由一个高频
（16ms 检查 + 50ms 时间补偿）定时器统一发送内容恒定的 `flying`/`position`，
并在每个 tick 末尾补发 `tick_end`。实测在启用 Grim 的服务器上稳定 20 包/秒、
零告警。多会话时每个会话各自维护这套定时器，断开时统一回收。

### 命令行参数

```
mistcraft.exe --connect mc.example.com --name Steve --mcver 1.21.4
mistcraft.exe --version
mistcraft.exe --help
```

带 `--connect` 时跳过服务器列表，直接进入聊天界面并连接。

## 配置

位置：**运行目录**下的 `config.json`（和 `mistcraft.exe` 同一个目录，整包拷走即带走账户和服务器清单）。
可用环境变量 `MISTCRAFT_DATA_DIR` 指定别的目录；运行目录不可写（比如装在 Program Files 下）时
自动退回 `%APPDATA%\Mistcraft\config.json`。日志 `client.log` / `bridge.log` 也写在运行目录。

```json
{
  "accounts": [
    { "name": "Player", "auth": "offline", "uuid": "", "email": "", "loggedIn": false },
    { "name": "Steve", "auth": "microsoft",
      "uuid": "0f1c2d3e-...", "email": "you@outlook.com", "loggedIn": true }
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

只保存用户名、认证方式、正版账户的 UUID／登录状态与服务器地址。
微软令牌交给后端放在 `msa-cache` 目录，配置文件里不存 token。
首次运行不会预置任何服务器。

## 功能现状

已实现：

- 启动进入服务器列表，服务器可增删改，配置持久化
- 主页按 `I` 进入设置界面：竖排「MCP」「NF字体」「聊天页滚动行数」「版本号」四项，上下键移动，`Enter` 或 `Space` 进入 / 切换；`MCP` 打开原来的 MCP 设置页（`Esc` 返回设置，再按 `Esc` 回主页）
- 聊天页滚动行数：默认 `1`（滚轮一格滚一行），可输入 `1`~`8`（最高 8），保存到 `config.json` 的 `scrollStep`；「版本号」只读显示当前客户端版本 `0.1.0`
- NF 字体（Nerd Font）模式：配置保存到 `config.json` 的 `nfFont`，打开后状态栏、列表标题、设置、聊天输入行、玩家/容器/帮助标题等整体界面使用 NF 图标字符（终端需安装 Nerd Font 才能正常显示）
- 服务器列表显示 MOTD、在线/最大人数、版本与延迟，`R` 一键刷新
- 账户管理：离线账户 + 正版账户（微软设备码登录，自动获取玩家名与 UUID）
- 账户列表两行显示，正版金色 / 离线绿色
- 多会话：前台一个连接，其余可挂在后台，右侧栏常驻显示并可随时切回前台
- 切回前台时按需弹窗（转移后台 / 直接关闭、保存 / 舍弃）
- 7:3 左右分栏，右侧栏显示日期、时间、系统版本与后台连接
- 屏幕最下方常驻快捷键提示栏，内容随页面与焦点变化；只展示自定义快捷键，不够时折成最多两行，再不够用 `…`
- 服务器状态查询（MOTD / 人数 / 版本 / 延迟）
- 离线模式登录；正版账户走微软设备码授权（Go 后端内置，token 缓存到 `%APPDATA%\Mistcraft\`）
- 聊天收发，系统消息与 action bar 分别呈现
- 聊天内容按协议上限 256 字符截断，超长自动折行；发送前过滤 `§` 格式码
- 鼠标左键复制纯文本、右键复制原始 JSON；输入行右键粘贴
- 玩家列表、延迟显示、每 30 秒自动延迟测试；玩家过多时显示「还有 N 人」提示
- 玩家加入/离开时列表实时刷新
- 完整 TAB 栏叠加层（失焦按 Tab）：服务端 header/footer、自定义显示名颜色/格式、队伍前后缀与颜色、ping、多列布局、可滚动
- 计分板侧边栏叠加层（失焦按 S）：标题、按分数排序的行、隐藏数字/固定数字格式、队伍前缀/后缀渲染；无计分板显示 `(空)`
- 顶部 BossBar 区域（失焦按 B）：固定在聊天页顶部、不离开聊天页面；标题颜色/格式、按原版颜色与血量比例绘制横条、notched 分段样式、多条按顺序上下堆叠；打开时压缩下方聊天区域高度
- 计分板行支持计分板插件的队伍前缀/后缀/颜色（比如用不可见占位符作为分数持有者、正文放在队伍前缀里的插件）
- 底栏只保留客户端自定义快捷键，不够时自动折成最多两行，仍不够用省略号
- 服务端组件本地化：使用 Minecraft 简体中文语言表翻译 translate 键，正确展开参数占位符，不再把键名/`%s` 直接显示出来
- TAB 补全（直接发底层包，保留 start/length，多参数命令可正确替换）
- 补全面板固定显示在输入框上方，Tab 逐项填入、↑↓ 选择、空格不触发
- 命令斜杠保护：`/` 永远不会被补全候选替换掉
- 输入历史（↑↓ 翻阅聊天记录与已发指令）、聊天滚动、窗口缩放自适应
- 粘贴整段插入，过期补全响应会被丢弃，不会再把内容覆盖掉
- 按键事件按队列处理，一次读回的多条事件不再丢弃（打字不丢字）
- 断线自动重连（每个会话独立，最多 3 次，5 秒间隔）
- 状态栏显示游戏模式、血量、饥饿、坐标、维度、经验等级
- 移动包反作弊兼容：20Hz 补发 onGround + 每秒完整坐标（详见下文）
- 正版授权码常驻状态栏，等待授权时发消息会明确提示
- 分节符清洗、异常包捕获，不会因单个畸形包崩溃
- 聊天记录导出

未实现：

- 区块与实体渲染（聊天客户端不需要）
- 物品栏操作
- 1.21.6+ 的新式对话窗的完整交互（目前自动拒绝）

### 两个后端的能力差异

前端支持**按需选择后端**，用 `--backend` 参数控制：

```
mistcraft.exe                          # auto：有 Go 用 Go，否则 Node
mistcraft.exe --backend go             # 强制 Go（轻量，1.20.x）
mistcraft.exe --backend node           # 强制 Node（全版本，需 node_modules）
```

| 能力 | Go 后端（默认） | Node 后端 |
|---|---|---|
| 支持版本 | **1.20 / 1.20.1** | **1.17 ~ 26.x（27 个）** |
| 分发体积 | 7.94 MB 单文件 | 515 MB（含 node_modules） |
| 常驻内存 | ~14 MB | 90–170 MB |
| 首次启动 | 立即 | 需安装 Node.js |
| 聊天 / 补全 / 玩家列表 / 状态栏 | ✅ | ✅ |
| 微软正版登录 | ✅（内置设备码流程） | ✅（prismarine-auth） |
| 服务器品牌 brand | 部分服务器取不到 | ✅ |
| 移动包反作弊兼容 | ✅（20Hz 补发） | ✅ |
| 自动版本探测 | ❌ 固定 1.20.x | ✅ |

**怎么选**：

- 连 1.20 / 1.20.1 服务器、想要最小体积 → 用 Go（默认，什么都不用加）
- 连 1.21.x / 26.x 服务器 → 用 Node：在 `bridge\` 目录执行 `npm install`，
  然后加 `--backend node` 启动

`bridge\` 里已经带了 `package.json` 和 `bridge.js`，只需要补 `node_modules`。

### 移动包与反作弊兼容

纯聊天 bot 如果完全不发移动包，Grim 这类反作弊的 TickTimer 会认为客户端
没有按时上报 tick，长时间挂机会持续累加违规。原版客户端即使站着不动，
也是每 tick 报一次 `onGround`、每秒补一次完整坐标。

Go 后端按同样的节奏补包（`bridge-go/move.go`）：

- 每 50ms 一个 tick
- 每个 tick 发 `ServerboundMovePlayerStatusOnly`（只带 `onGround`）
- 每 20 个 tick（1 秒）发一次 `ServerboundMovePlayerPos`（完整坐标）
- 收到服务器传送包后回 `ServerboundAcceptTeleportation` 确认

> 1.21.2+ 还有 `ServerboundTickEnd` 包（客户端每 tick 结束都要发），
> 那是 Node 后端在 26.x 上处理的东西。**1.20.1 没有这个包**，所以 Go 后端不需要补。

因为移动包由独立 goroutine 定时发送，会和聊天/补全的写操作并发，
而 go-mc 的 `Conn.WritePacket` 没有并发保护，所以给连接的 `Writer`
套了一层互斥锁（`lockedWriter`），保证整包原子写出。

### 服务器地址解析（含 SRV）

原生客户端有一条容易漏掉的规则：地址里没写端口时，先查
`_minecraft._tcp.<域名>` 的 SRV 记录，用 SRV 给出的 `target:port` 建连，
但握手包里仍然填用户输入的原始域名（Velocity / BungeeCord 靠这个字段做虚拟主机路由）。

很多中文服把入口挂在非 25565 端口上，就靠 SRV 暴露，比如：

| 用户填的地址 | SRV 指向 | 实际连接 |
|---|---|---|
| `example.com` | `mc.example.com:23233` | ✅ |
| `example.org` | `server.example.org:30050` | ✅ |

之前这俩连不上，就是因为前端固定拼 `host:25565`，go-mc 只在地址不带端口时才查 SRV，
于是永远连到 25565、被拒。现在 `srvAddr()` 会把「默认端口 + 域名」还原成不带端口的写法
交给 go-mc 处理，握手地址保持正确。**填 IP 时不查 SRV**，按写的端口直连。

### NBT 宽松解析（本地 fork）

go-mc 解析服务器 registry 的 NBT 时默认开启严格模式，遇到客户端库不认识的字段
直接报错断开。Paper / Purpur / 各种魔改服经常带新字段（例如 1.20.x 的 `damage_type`），
表现就是「能连进去、立刻被踢」：

```
nbt: fail to decode tag "": unknown field "damage_type"
```

`bridge-go/third_party/go-mc` 是本地 fork，只改了 `net/packet/types.go` 一处：
永久关闭严格模式，未知字段安全跳过（NBT 是自描述格式，跳过不影响已知字段）。
`go.mod` 里用 `replace` 指过去。

## 已知限制
- **26.4 / 26.4.1 还不支持**。26.2 / 26.3 的兼容表不是完整的独立协议数据。
- **正版聊天**：Go 后端会尝试取得 Minecraft 聊天证书并签名；证书不可用时会提示。只对能从服务器命令树明确识别的聊天参数签名，复杂插件命令仍需实服验证。
- 正版服务器（online-mode=true）会拒绝离线登录，属于预期行为
- 控制台中文输入依赖系统 IME
- 窗口宽度小于 60 列时不显示右栏（空间不够，退化为单栏）

## 开发说明

渲染层与终端无关，可用自检程序验证各界面排版（自动使用临时配置目录，不碰真实配置）：

```
g++ -std=c++20 -O1 -Isrc -I. -o build/selftest.exe src/selftest.cpp src/app.cpp src/app_mcp.cpp src/config.cpp -luser32
build/selftest.exe
```

MCP 回归测试：先运行 `build.bat release`，然后在 x64 MSVC 开发者命令行里从仓库根目录执行（测试服只监听回环地址，不使用真实账号）：

```bat
cl /nologo /std:c++20 /utf-8 /EHsc /MT /DNOMINMAX /DMISTCRAFT_NO_LOG /Isrc /Fo:build\\ /Fe:build\mcp-test-window.exe tools\mcp-test-window.cpp src\app.cpp src\app_mcp.cpp src\mcp.cpp src\config.cpp /link user32.lib bcrypt.lib advapi32.lib
python tools\verify-mcp.py build\release\mistcraft.exe build\mcp-test-window.exe
```

端到端冒烟测试（自动起本地服务器、启动客户端、发消息、校验）：

```
powershell -ExecutionPolicy Bypass -File tools/smoke-test.ps1 -Version 1.21.4 -Port 25566
```

多会话后端测试（两个连接同时在线）：

```
cd bridge
node test-sessions.mjs
```

本地测试服务器可单独启动：

```
cd bridge
node mock-server.mjs 1.21.4 25566
```
