// Mistcraft Client —— 应用状态与界面流转
//
// 界面分四种（占左侧 7 列宽）：
//   ServerList  启动后的主界面，服务器列表，可增删改、连接
//   ServerEdit  添加/编辑服务器的表单
//   AccountList 账户管理（离线账户 + 正版账户）
//   Chat        连接后的聊天界面
//
// 右侧 3 列宽是常驻信息栏：日期、时间、系统版本、后台服务器连接列表。
// 任意界面按 F 把焦点切到右栏，↑↓ 选择，Enter 把后台连接切回前台。
//
// 连接按「会话」组织：一个会话 = 一条独立的服务器连接（对应后端的 session id）。
// 前台最多一个，其余挂在后台，都保持连接与各自的聊天记录。
#pragma once

#include <cstdint>
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "bridge.hpp"
#include "config.hpp"
#include "term.hpp"

namespace mist {

inline constexpr const char* kClientVersion = "0.1.0";

// 左栏宽度：整屏按 7:3 切开，左栏至少 24 列（窗口太窄时退化为单栏）
inline int splitLeftWidth(int total) {
    if (total < 60) return total;
    return total * 7 / 10;
}

// ── 连接状态 ─────────────────────────────────────────────────
enum class ConnState {
    Idle,
    Connecting,
    Login,
    Playing,
    Disconnected
};

const char* connStateName(ConnState s);

// ── 主界面 ───────────────────────────────────────────────────
enum class Screen {
    ServerList,   // 服务器列表
    ServerEdit,   // 服务器表单
    AccountList,  // 账户管理
    Settings,     // 设置（MCP / NF 字体）
    McpSettings,  // Agent 接入
    Chat          // 聊天
};

// ── 聊天界面内的模态面板 ─────────────────────────────────────
enum class Panel {
    None,
    Help,
    PlayerList,
    Container,
    TabList,
    Scoreboard
};

// ── 焦点所在栏 ───────────────────────────────────────────────
enum class Focus {
    Left,
    Right
};

// ── 叠加层对话框（TUI 内的，不是 Win32 窗口）─────────────────
enum class Dialog {
    None,
    SwitchTo,   // 把选中的后台连接切到前台，但前台已有连接
    SaveForm    // 离开表单时还有未保存的修改
};

// Terminal cells, not byte offsets. The renderer owns hit geometry.
enum class MouseAction { Key, Menu, MenuPage, Server, Account, FormField, EditInput,
                         Player, Completion, Background, LeftFocus, ChatLine, Keyboard, LocalCommand,
                         ContainerSlot };
struct MouseHit {
    int x, y, w, h;
    MouseAction action;
    int value = 0;
    InputEvent key{};
    bool contains(int col, int row) const { return col >= x && col < x+w && row >= y && row < y+h; }
};

// ── 服务器编辑表单 ───────────────────────────────────────────
struct ServerForm {
    bool active = false;
    int editIndex = -1;      // -1 表示新建
    std::string name;
    std::string host;
    std::string port;
    std::string version;     // "auto" / "1.20.1" / "1.21.4"
    int focus = 0;           // 0 名称 1 地址 2 端口 3 版本
    bool dirty = false;      // 有未保存的修改
};

// ── 一条聊天 ─────────────────────────────────────────────────
struct ChatLine {
    std::string ansi;
    std::string plain;
    std::string rawJson;     // 原始 JSON，右键复制用
    std::string sender;
    int type = 0;            // 0=玩家聊天 1=系统 2=actionbar
    std::string time;
    uint64_t sequence = 0;
    bool serverMessage = false; // MCP exposes game messages, not local status/auth text
};

// ── 一个玩家 ─────────────────────────────────────────────────
struct PlayerEntry {
    std::string name;
    std::string uuid;
    int ping = -1;
    int gamemode = -1;
    bool self = false;
    bool listed = true;          // 是否在完整 TAB 列表中显示
    int listOrder = 0;           // 1.21.5+ update_list_order
    std::string display;         // 服务端自定义显示名（纯文本）
    std::string displayAnsi;     // 服务端自定义显示名（ANSI 样式）
};

// ── 计分板侧边栏 ─────────────────────────────────────────────
struct ScoreRow {
    std::string text;        // 纯文本（复制/调试）
    std::string textAnsi;    // 服务端组件/§ 格式
    std::string valueText;
    std::string valueAnsi;
    int value = 0;
    bool hideNumber = false;
};

struct ScoreboardState {
    bool present = false;
    std::string objective;
    std::string title;
    std::string titleAnsi;
    std::vector<ScoreRow> entries;
};

// ── BossBar ─────────────────────────────────────────────────
struct BossBarEntry {
    std::string id;
    std::string title;
    std::string titleAnsi;
    double health = 1.0;     // 协议里是 0..1 的比例（最大 1，剩余 health）
    int color = 0;           // 0 粉 / 1 蓝 / 2 红 / 3 绿 / 4 黄 / 5 紫 / 6 白
    int overlay = 0;         // 0 平滑 / 1 notched_6 / 2 notched_10 / 3 notched_12 / 4 notched_20
    int flags = 0;
};

// ── 服务端容器（箱子菜单、熔炉等）────────────────────────────
struct ContainerItem {
    bool present = false;
    int id = 0;
    int count = 0;
    std::string item;                 // 数字 ID 对应的物品名，如 dirt / diamond
    std::string name;                 // custom_name / display.Name（没有则为空）
    std::vector<std::string> lore;    // 每条已折成文本行
    std::vector<std::string> details; // 附魔、耐久等附加信息
};

struct ContainerState {
    bool open = false;
    int windowId = -1;
    int inventoryType = 0;
    std::string title;
    int stateId = 0;
    std::vector<ContainerItem> items; // 容器槽位 + 玩家背包（后端原样下发）
    ContainerItem carried;
    int selected = 0;
    int detailScroll = 0;
};

// ── 补全候选 ─────────────────────────────────────────────────
struct Completion {
    bool active = false;
    std::vector<std::string> matches;
    int selected = 0;
    size_t start = 0;
    size_t length = 0;
    std::string prefix;
    std::string baseInput;   // 请求补全时的原始输入，连续切换候选都基于它替换
    uint32_t id = 0;
    uint32_t generation = 0; // 输入变化就 +1，用来丢弃过期响应
};

// ── 一个服务器连接会话 ───────────────────────────────────────
struct ServerSession {
    std::string id;          // 后端 session 标识，如 "s1"
    std::string title;       // 显示名（服务器名）
    std::string host;
    int port = 25565;
    std::string version = "auto";
    std::string account;     // 使用的账户名
    std::string auth = "offline";
    std::string accountEmail; // 正版账户标识（token 缓存目录与连接都用它）

    ConnState conn = ConnState::Idle;
    std::string statusText = "就绪";
    std::string actualVersion = "?";
    // auto 模式下已经试过的后端（避免同一个后端反复重试，每次都是同样的失败）
    std::vector<Bridge::Backend> autoTried;
    // 这一次连接轮次里已经试过的「协议版本」（26.3 / 1.21.11 / 1.20.1）。
    // Go 后端一个进程管三个协议，降级只能靠改版本号，所以要单独记。
    std::vector<std::string> triedVersions;
    // 当前这一次实际发给后端的版本号（降级时要用它记进 triedVersions）
    std::string currentVersion;
    // 这一次连接尝试有没有成功进过游戏。用来判断"失败"是发生在进服前还是进服后：
    // 进服前失败可以换后端再试，进服后掉线换后端没意义（是网络/被踢）。
    bool reachedPlayingInAttempt = false;
    // 这一次连接失败时有没有已经把后端日志尾部贴到聊天区（只贴一次）
    bool logTailAttached = false;
    // 本次连接开始的时间（毫秒）。用来做「卡住」超时判断：
    // 版本不匹配时后端往往不报错，只是包全解析失败、卡在 login 不动，
    // 前端收不到 error 事件就没法降级。超时后按失败处理。
    uint64_t connectStartedMs = 0;

    // 世界与聊天
    std::deque<ChatLine> chat;
    std::vector<PlayerEntry> players;
    ContainerState container;
    std::string tabHeader;
    std::string tabHeaderAnsi;
    std::string tabFooter;
    std::string tabFooterAnsi;
    ScoreboardState scoreboard;
    std::vector<BossBarEntry> bossbars;
    int health = 20;
    int food = 20;
    int latency = -1;
    double pos[3] = {0, 0, 0};
    std::string actionBar;
    std::string gameMode;
    std::string dimension;
    std::string serverBrand;
    int xpLevel = 0;
    int xpPoints = 0;
    double xpProgress = 0.0;
    double serverTps = -1.0;
    double serverMspt = -1.0;
    uint64_t lastActionBarTs = 0;

    // 输入状态（每个会话独立，切前后台不会丢草稿）
    std::string input;
    size_t cursor = 0;
    std::deque<std::string> history;
    int historyPos = -1;
    std::string historyDraft;
    int scroll = 0;
    bool inputFocused = true;   // 焦点是否在聊天输入框
    Completion completion;
    bool completionApplyOnResponse = false;  // 响应回来时是否立刻填入第一项（Tab 触发）

    bool wantConnected = false;
    int reconnectAttempts = 0;
    std::chrono::steady_clock::time_point reconnectAt;
    bool reconnectPending = false;
    // 服务器明确拒绝（版本不符、被踢、白名单等）时置位：
    // 这类失败重连多少次都是同样结果，只会刷屏，所以不再自动重试。
    bool fatalDisconnect = false;
    std::chrono::steady_clock::time_point lastPing;

    // 正版设备码（授权中时显示在状态栏，避免被聊天刷走）
    std::string authCode;
    std::string authUrl;
};

// ── 服务器列表里显示的状态（来自 ping）───────────────────────
struct ServerStatus {
    bool ok = false;
    bool pending = false;
    std::string motd;
    int online = 0;
    int maxPlayers = 0;
    std::string version;
    int protocol = 0;   // ping 返回的 version.protocol（数据驱动后端用它选协议版本）
    int latency = -1;
};

class App {
public:
    explicit App(Bridge& bridge);

    // ── 生命周期 ──
    void startup();
    bool shouldQuit() const { return quit_; }
    // 供自动化测试/脚本用：让界面跑 N 秒后自己退出
    void requestQuit() { quit_ = true; }
    void configure(const std::string& target, const std::string& name,
                   const std::string& ver);
    void autoConnect();

    // ── 输入 ──
    void onKey(const InputEvent& ev);
    void onMouse(const InputEvent& ev);
    void onBackendEvent(const std::string& jsonLine);
    void onBackendEventImpl(const std::string& jsonLine);
    void tick();

    // Local MCP transport runs on the UI thread; only the window can enable it.
    enum class McpAction { Toggle, Copy, Revoke };
    bool takeMcpAction(McpAction& action);
    void setMcpState(bool enabled, bool attached, bool controlled, const std::string& notice = {});
    bool mcpEnabled() const { return mcpEnabled_; }
    bool mcpAttached() const { return mcpAttached_; }
    bool mcpControlled() const { return mcpControlled_; }
    const std::string& mcpNotice() const { return mcpNotice_; }
    bool nfFont() const { return cfg_.nfFont; }
    int settingsSel() const { return settingsSel_; }
    bool settingsEditing() const { return settingsEditing_; }
    const std::string& settingsEditBuffer() const { return settingsEdit_; }
    std::string mcpOperate(const std::string& name, const std::string& arguments);

    // ── 渲染访问器 ──
    Screen screen() const { return screen_; }
    Panel panel() const { return panel_; }
    int panelSel() const { return panelSel_; }
    const ServerForm& form() const { return form_; }
    int serverSel() const { return serverSel_; }
    int accountSel() const { return accountSel_; }
    bool accountAdding() const { return accountAdding_; }
    bool accountAddingMs() const { return accountAddingMs_; }
    const std::string& addBuffer() const { return addBuffer_; }
    const std::string& addTypeLabel() const { return addTypeLabel_; }
    bool loginPending() const { return loginPending_; }
    const std::string& loginState() const { return loginState_; }
    const Config& config() const { return cfg_; }

    // 右栏与焦点
    Focus focus() const { return focus_; }
    int rightSel() const { return rightSel_; }
    Dialog dialog() const { return dialog_; }
    const std::string& dialogText() const { return dialogText_; }
    const std::vector<std::unique_ptr<ServerSession>>& sessions() const { return sessions_; }
    int fgIndex() const { return fg_; }
    const ServerSession* fg() const;
    /// 后台会话下标（不含前台）
    std::vector<int> backgroundSessions() const;
    const ServerStatus* statusFor(const ServerEntry& s) const;

    // 前台会话的快捷访问（没有前台时返回安全默认值）
    const std::deque<ChatLine>& chat() const;
    const std::vector<PlayerEntry>& players() const;
    const ContainerState& container() const;
    const std::string& tabHeaderAnsi() const;
    const std::string& tabFooterAnsi() const;
    const ScoreboardState& scoreboard() const;
    const std::vector<BossBarEntry>& bossbars() const;
    const std::string& input() const;
    size_t cursor() const;
    int scrollOffset() const;
    bool showPlayers() const { return showPlayers_; }
    bool showBossbars() const { return showBossbars_; }
    bool showHelp() const { return panel_ == Panel::Help; }
    const Completion& completion() const;
    ConnState connState() const;
    const std::string& statusText() const;
    const std::string& authCode() const;
    const std::string& serverName() const;
    const std::string& version() const;
    const std::string& username() const;
    const std::string& authMode() const;
    int health() const;
    int food() const;
    int latency() const;
    double px() const;
    double py() const;
    double pz() const;
    const std::string& actionBar() const;
    const std::string& gameMode() const;
    const std::string& dimension() const;
    int xpLevel() const;
    int xpPoints() const;
    double xpProgress() const;
    double serverTps() const;
    double serverMspt() const;
    const std::string& serverBrand() const;
    const std::vector<std::string>& versions() const { return versions_; }
    bool inputFocused() const;
    /// 右栏是当前焦点、且选中的后台连接所在会话
    const ServerSession* rightSelected() const;

    static const std::string& systemName();
    static std::string nowDate();
    static std::string nowClock();

    /// 后端进程意外退出时的统一收尾
    void noteBackendDown();
    // 按界面选的版本决定该用哪个协议后端（auto 返回 Auto，表示沿用当前后端）
    static Bridge::Backend backendForVersion(const std::string& v);
    // 从 ping 里服务器报的版本名猜后端（子串匹配，容忍 "Miik Casual 26.3" 这种）
    static Bridge::Backend backendForServerVersion(const std::string& name);
    // auto 模式下挑下一个还没试过的后端；都试过了返回 Auto
    Bridge::Backend nextAutoBackend(const ServerSession& s);
    // 切到指定后端，并把所有会话标记成待重连
    bool switchBackend(Bridge::Backend want);
    // 换后端后等 ready 事件再真正发起连接
    std::string pendingReconnectAfterRestart_;
    // 正版登录用的是 Go 后端的设备码流程，切过去之后要等 ready 再发 login
    std::string pendingLoginAccount_;
    void requestLogin(const std::string& account);

    bool dirty() const { return dirty_; }
    void clearDirty() { dirty_ = false; }
    void setSize(int w, int h) { width_ = w; height_ = h; mouseHitsValid_ = false; dirty_ = true; }
    void setChatLineMap(std::vector<int> m) { chatLineMap_ = std::move(m); }
    void setMouseHits(std::vector<MouseHit> hits) { mouseHits_ = std::move(hits); mouseHitsValid_ = true; }
    bool mouseMenuOpen() const { return mouseMenuOpen_; }
    bool mouseKeyboard() const { return mouseKeyboard_; }
    int mouseMenuPage() const { return mouseMenuPage_; }

private:
    // ── 会话 ──
    ServerSession* fgPtr();
    const ServerSession* fgPtr() const;
    void connectSelectedServer();
    ServerSession& makeSession(const std::string& title, const std::string& host, int port,
                               const std::string& version, const std::string& sessionId);
    int indexOfSession(const std::string& id) const;
    void destroySession(int index);
    void destroyAllSessions();
    void setForeground(int index);
    void sendConnect(ServerSession& s, bool resetAttempts = true);
    void disconnectSession(ServerSession& s, bool notify);

    // ── 界面流转 ──
    void enterServerList();
    void enterAccountList();
    void enterSettings();
    /// 从聊天界面退出（disconnect = 是否断开连接）
    void leaveChat(bool disconnect);
    void requestLeaveForm();

    // ── 服务器表单 ──
    void openServerEditor(int index);
    void saveServerForm();
    void cancelServerForm();
    void deleteSelectedServer();
    void adjustFormVersion(int delta);
    std::string formFieldValue(int idx) const;

    // ── 账户 ──
    void beginAddAccount(bool microsoft);
    void commitAddAccount();
    void deleteSelectedAccount();
    void applySelectedAccount();
    void editSelectedAccount();

    // ── ping ──
    void refreshAllServerStatus();
    void pingServer(const ServerEntry& s);

    // ── 聊天内的面板导航 ──
    void movePanelSelImpl(int delta);
    void confirmPanelSelectionImpl();

    // ── 按键分派 ──
    void handleDialogKey(const InputEvent& ev);
    void handleRightBarKey(const InputEvent& ev);
    void switchToSession(const std::string& targetId);
    void activateRightSelection();
    void onKeyServerList(const InputEvent& ev);
    void onKeyMcpSettings(const InputEvent& ev);
    void onKeyServerEdit(const InputEvent& ev);
    void onKeyAccountList(const InputEvent& ev);
    void onKeySettings(const InputEvent& ev);
    void onKeyChat(const InputEvent& ev);
    void onKeyChatInput(const InputEvent& ev);

    // ── 聊天 ──
    void submitInput();
    void requestCompletion(bool applyFirst = false);
    void scheduleCompletion();
    void applyCompletion(Completion& c, const std::string& base, int index);
    void updateCompletionFromResponse(ServerSession& s, const std::string& jsonLine);
    void handleCommandLine(const std::string& cmd);
    void addChat(ServerSession& s, const std::string& ansi, const std::string& plain,
                 int type, const std::string& sender,
                 const std::string& rawJson = std::string(), bool serverMessage = false);
    void addSystem(ServerSession& s, const std::string& text);
    void addError(ServerSession& s, const std::string& text);
    void clearContainer(ServerSession& s);
    void clearHud(ServerSession& s);
    void containerClick(int slot, int button);
    void containerMoveSelection(int dx, int dy);
    void containerClose();
    void containerScrollDetail(int delta);
    void insertChar(ServerSession& s, wchar_t wc);
    void insertText(ServerSession& s, const std::string& text);
    void backspace(ServerSession& s);
    void moveCursor(ServerSession& s, int dir);
    void historyPrev(ServerSession& s);
    void historyNext(ServerSession& s);
    void sendJson(const std::string& json);
    void saveCfg();

    Bridge& bridge_;
    Config cfg_;

    std::vector<std::unique_ptr<ServerSession>> sessions_;
    int fg_ = -1;            // 前台会话下标；-1 表示在列表界面
    int nextSessionSeq_ = 1;
    std::unordered_map<std::string, std::string> sessionIdByKey_;   // host:port → session
    std::unordered_map<std::string, ServerStatus> status_;          // host:port → 状态
    std::vector<int> chatLineMap_;
    std::vector<MouseHit> mouseHits_;
    bool mouseHitsValid_ = false;
    bool mouseMenuOpen_ = false;
    std::deque<McpAction> mcpActions_;
    bool mcpEnabled_ = false;
    bool mcpAttached_ = false;
    bool mcpControlled_ = false;
    std::string mcpNotice_;
    uint64_t nextChatSequence_ = 1;
    bool mouseKeyboard_ = false;
    int mouseMenuPage_ = 0;

    // 启动参数
    std::string host_ = "localhost";
    int port_ = 25565;
    std::string username_ = "Player";
    std::string version_ = "auto";
    std::string auth_ = "offline";
    std::string accountEmail_;   // 当前账户的正版标识（token 缓存用）

    // 后端版本列表（由 ready 事件下发，首项为 auto）
    // 界面里能选的协议版本。这是「全局」列表，不随当前后端变化 ——
    // 之前是收到 ready 就用后端上报的 versions 覆盖，而一个后端只认一个版本
    // （Go 只报 1.20.1），结果界面里除了 auto 就只剩当前后端那一个版本，选不了别的。
    // 现在选版本会按需切换后端进程。
    std::vector<std::string> versions_{"auto", "1.17", "1.18.2", "1.19.4", "1.20.1", "1.20.4",
                                        "1.21.1", "1.21.4", "1.21.8", "1.21.11", "26.1", "26.2", "26.3"};

    // 界面
    Screen screen_ = Screen::ServerList;
    Panel panel_ = Panel::None;
    Focus focus_ = Focus::Left;
    Dialog dialog_ = Dialog::None;
    std::string dialogText_;
    std::string dialogTargetId_;   // SwitchTo 的目标会话 id
    std::string pendingSwitchId_;  // 处理完保存询问后要切过去的会话 id
    int rightSel_ = 0;
    int panelSel_ = 0;
    int serverSel_ = 0;
    int accountSel_ = 0;
    bool accountAdding_ = false;
    bool accountAddingMs_ = false;
    std::string addBuffer_;
    std::string addTypeLabel_;
    bool loginPending_ = false;
    std::string loginState_;
    ServerForm form_;
    bool showPlayers_ = false;
    bool showBossbars_ = false;
    int settingsSel_ = 0;
    bool settingsEditing_ = false;
    std::string settingsEdit_;
    Screen mcpReturn_ = Screen::ServerList;
    int width_ = 100;
    int height_ = 30;
    bool quit_ = false;
    bool dirty_ = true;
    bool statusRefreshWanted_ = true;

    uint32_t nextCompleteId_ = 1;
    std::chrono::steady_clock::time_point lastCompleteTime_;
    std::chrono::steady_clock::time_point lastStatusRefresh_;
};

}  // namespace mist
