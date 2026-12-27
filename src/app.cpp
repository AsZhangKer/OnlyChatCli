// Mistcraft Client —— 应用逻辑实现
#include "app.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <sstream>

#include "../third_party/json.hpp"
#include "log.hpp"
#include "utf8.hpp"

namespace mist {

using json = nlohmann::json;

// ─────────────────────────── 小工具 ───────────────────────────

const char* connStateName(ConnState s) {
    switch (s) {
        case ConnState::Idle: return "空闲";
        case ConnState::Connecting: return "连接中";
        case ConnState::Login: return "已登录";
        case ConnState::Playing: return "游戏中";
        case ConnState::Disconnected: return "已断开";
    }
    return "?";
}

namespace {

std::string wcharToUtf8(wchar_t wc) {
    wchar_t buf[2] = {wc, 0};
    char out[8]{};
    const int n = WideCharToMultiByte(CP_UTF8, 0, buf, 1, out, sizeof(out), nullptr, nullptr);
    if (n <= 0) return {};
    return std::string(out, static_cast<size_t>(n));
}

size_t prevUtf8(const std::string& s, size_t pos) {
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) --pos;
    return pos;
}

size_t nextUtf8(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    ++pos;
    while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80) ++pos;
    return pos;
}

size_t lastWordStart(const std::string& s) {
    size_t i = s.size();
    while (i > 0) {
        const size_t p = prevUtf8(s, i);
        if (s[p] == ' ') return i;
        i = p;
    }
    return 0;
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::vector<std::string> splitArgs(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream iss(s);
    std::string tok;
    while (iss >> tok) out.push_back(tok);
    return out;
}

std::string toLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                         nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), need);
    return out;
}

bool isAllDigits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(),
                                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

// 解析 host[:port]
void parseAddress(const std::string& text, std::string& host, int& port) {
    host = trim(text);
    port = 25565;
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos && colon + 1 < host.size()) {
        const std::string maybePort = host.substr(colon + 1);
        if (isAllDigits(maybePort)) {
            port = std::stoi(maybePort);
            host = host.substr(0, colon);
        }
    }
}

std::string serverKey(const std::string& host, int port) {
    return host + ":" + std::to_string(port);
}

// 一个连接的身份：认证方式 + 账户名 + 服务器地址。
// 同一个服务器允许多个账户各挂一个连接，所以去重时必须带上账户。
std::string sessionKey(const std::string& auth, const std::string& account,
                       const std::string& host, int port) {
    return auth + "|" + account + "|" + serverKey(host, port);
}

struct MotdStyle {
    std::string color;
    bool bold = false, italic = false, underlined = false, strike = false;
};

std::string motdColor(const std::string& color) {
    static constexpr const char* names[] = {
        "black", "dark_blue", "dark_green", "dark_aqua", "dark_red", "dark_purple", "gold", "gray",
        "dark_gray", "blue", "green", "aqua", "red", "light_purple", "yellow", "white"};
    for (size_t i = 0; i < std::size(names); ++i)
        if (color == names[i]) return std::string("\xc2\xa7") + "0123456789abcdef"[i];
    if (color.size() == 7 && color[0] == '#' && color.find_first_not_of("0123456789abcdefABCDEF",1) == std::string::npos) {
        std::string result = "\xc2\xa7x";
        for (size_t i = 1; i < color.size(); ++i) { result += "\xc2\xa7"; result += color[i]; }
        return result;
    }
    return {};
}

void flattenComponent(const json& node, std::string& out, MotdStyle style, unsigned depth = 0) {
    if (depth > 32) return;
    if (node.is_array()) {
        for (const auto& e : node) flattenComponent(e, out, style, depth+1);
        return;
    }
    std::string text;
    if (node.is_string()) text = node.get<std::string>();
    else if (node.is_object()) {
        if (node.contains("color") && node["color"].is_string()) {
            const auto c = node["color"].get<std::string>();
            if (c == "reset") style.color.clear();
            else if (auto code = motdColor(c); !code.empty()) style.color = code;
        }
        auto flag = [&](const char* key, bool& to) {
            if (node.contains(key) && node[key].is_boolean()) to = node[key].get<bool>();
        };
        flag("bold",style.bold); flag("italic",style.italic);
        flag("underlined",style.underlined); flag("strikethrough",style.strike);
        if (node.contains("text") && node["text"].is_string()) text = node["text"].get<std::string>();
        else if (node.contains("fallback") && node["fallback"].is_string()) text = node["fallback"].get<std::string>();
        else if (node.contains("translate") && node["translate"].is_string()) text = node["translate"].get<std::string>();
    } else return;
    if (!text.empty()) {
        out += "\xc2\xa7r" + style.color;
        if (style.bold) out += "\xc2\xa7l";
        if (style.italic) out += "\xc2\xa7o";
        if (style.underlined) out += "\xc2\xa7n";
        if (style.strike) out += "\xc2\xa7m";
        out += text;
    }
    if (node.is_object() && node.contains("extra") && node["extra"].is_array())
        for (const auto& e : node["extra"]) flattenComponent(e, out, style, depth+1);
}

std::string flattenMotd(const json& d) {
    std::string out;
    if (d.contains("description")) flattenComponent(d["description"], out, {});
    return out;
}

}  // namespace

// ─────────────────────────── 构造 ───────────────────────────

App::App(Bridge& bridge) : bridge_(bridge) {
    cfg_ = loadConfig();
    if (!cfg_.accounts.empty()) {
        username_ = cfg_.accounts.front().name;
        auth_ = cfg_.accounts.front().auth;
        accountEmail_ = cfg_.accounts.front().email;
    }
    if (!cfg_.lastAccount.empty()) {
        for (size_t i = 0; i < cfg_.accounts.size(); ++i) {
            if (cfg_.accounts[i].name == cfg_.lastAccount) {
                username_ = cfg_.accounts[i].name;
                auth_ = cfg_.accounts[i].auth;
                accountEmail_ = cfg_.accounts[i].email;
                accountSel_ = static_cast<int>(i);
                break;
            }
        }
    }
    if (!cfg_.lastServer.empty()) {
        for (size_t i = 0; i < cfg_.servers.size(); ++i) {
            if (cfg_.servers[i].name == cfg_.lastServer) {
                serverSel_ = static_cast<int>(i);
                break;
            }
        }
    }
}

// ─────────────────────────── 系统信息 ───────────────────────────

const std::string& App::systemName() {
    static const std::string name = [] {
        using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        if (nt) {
            auto fn = reinterpret_cast<RtlGetVersionFn>(
                reinterpret_cast<void*>(GetProcAddress(nt, "RtlGetVersion")));
            if (fn) {
                RTL_OSVERSIONINFOW vi{};
                vi.dwOSVersionInfoSize = sizeof(vi);
                if (fn(&vi) == 0) {
                    if (vi.dwMajorVersion == 6 && vi.dwMinorVersion == 1) return std::string("Windows 7");
                    if (vi.dwMajorVersion == 6 && vi.dwMinorVersion == 2) return std::string("Windows 8");
                    if (vi.dwMajorVersion == 6 && vi.dwMinorVersion == 3) return std::string("Windows 8.1");
                    if (vi.dwMajorVersion == 10) {
                        return vi.dwBuildNumber >= 22000 ? std::string("Windows 11")
                                                         : std::string("Windows 10");
                    }
                    if (vi.dwMajorVersion > 10) {
                        return std::string("Windows ") + std::to_string(vi.dwMajorVersion);
                    }
                }
            }
        }
        return std::string("Windows");
    }();
    return name;
}

std::string App::nowDate() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

std::string App::nowClock() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &t);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

// ─────────────────────────── 启动 ───────────────────────────

void App::startup() {
    screen_ = Screen::ServerList;
    focus_ = Focus::Left;
    dirty_ = true;
}

void App::enterServerList() {
    screen_ = Screen::ServerList;
    panel_ = Panel::None;
    focus_ = Focus::Left;
    settingsEditing_ = false;
    settingsEdit_.clear();
    dirty_ = true;
}

void App::enterAccountList() {
    screen_ = Screen::AccountList;
    panel_ = Panel::None;
    focus_ = Focus::Left;
    dirty_ = true;
}

void App::enterSettings() {
    screen_ = Screen::Settings;
    panel_ = Panel::None;
    focus_ = Focus::Left;
    settingsSel_ = 0;
    settingsEditing_ = false;
    settingsEdit_.clear();
    dirty_ = true;
}

// ─────────────────────────── 会话 ───────────────────────────

ServerSession* App::fgPtr() {
    if (fg_ < 0 || fg_ >= static_cast<int>(sessions_.size())) return nullptr;
    return sessions_[static_cast<size_t>(fg_)].get();
}

const ServerSession* App::fgPtr() const {
    if (fg_ < 0 || fg_ >= static_cast<int>(sessions_.size())) return nullptr;
    return sessions_[static_cast<size_t>(fg_)].get();
}

const ServerSession* App::fg() const { return fgPtr(); }

ServerSession& App::makeSession(const std::string& title, const std::string& host, int port,
                                const std::string& version, const std::string& sessionId) {
    auto s = std::make_unique<ServerSession>();
    s->id = sessionId;
    s->title = title;
    s->host = host;
    s->port = port;
    s->version = version;
    s->account = username_;
    s->auth = auth_;
    s->accountEmail = accountEmail_;
    sessions_.push_back(std::move(s));
    return *sessions_.back();
}

int App::indexOfSession(const std::string& id) const {
    for (size_t i = 0; i < sessions_.size(); ++i) {
        if (sessions_[i]->id == id) return static_cast<int>(i);
    }
    return -1;
}

std::vector<int> App::backgroundSessions() const {
    std::vector<int> out;
    for (size_t i = 0; i < sessions_.size(); ++i) {
        if (static_cast<int>(i) != fg_) out.push_back(static_cast<int>(i));
    }
    return out;
}

const ServerSession* App::rightSelected() const {
    const auto bg = backgroundSessions();
    if (bg.empty()) return nullptr;
    int sel = rightSel_;
    if (sel < 0) sel = 0;
    if (sel >= static_cast<int>(bg.size())) sel = static_cast<int>(bg.size()) - 1;
    return sessions_[static_cast<size_t>(bg[static_cast<size_t>(sel)])].get();
}

void App::destroySession(int index) {
    if (index < 0 || index >= static_cast<int>(sessions_.size())) return;
    ServerSession& s = *sessions_[static_cast<size_t>(index)];
    {
        json j;
        j["cmd"] = "disconnect";
        j["session"] = s.id;
        sendJson(j.dump());
    }
    sessionIdByKey_.erase(sessionKey(s.auth, s.account, s.host, s.port));
    sessions_.erase(sessions_.begin() + index);
    if (fg_ == index) fg_ = -1;
    else if (fg_ > index) --fg_;
    if (rightSel_ >= static_cast<int>(backgroundSessions().size())) {
        rightSel_ = std::max(0, static_cast<int>(backgroundSessions().size()) - 1);
    }
    dirty_ = true;
}

void App::destroyAllSessions() {
    for (const auto& sp : sessions_) {
        json j;
        j["cmd"] = "disconnect";
        j["session"] = sp->id;
        sendJson(j.dump());
    }
    sessions_.clear();
    sessionIdByKey_.clear();
    fg_ = -1;
}

void App::setForeground(int index) {
    if (index < 0 || index >= static_cast<int>(sessions_.size())) return;
    const ServerSession& s = *sessions_[static_cast<size_t>(index)];
    logx::write("app", "foreground -> session=" + s.id + " server=" + s.host + ":" +
                           std::to_string(s.port) + " account=" + s.account);
    fg_ = index;
    screen_ = Screen::Chat;
    panel_ = s.container.open ? Panel::Container : Panel::None;
    focus_ = Focus::Left;
    sessions_[static_cast<size_t>(index)]->inputFocused = !s.container.open;
    rightSel_ = 0;
    dirty_ = true;
}

void App::sendJson(const std::string& s) {
    logx::write("send", s);
    if (!bridge_.send(s)) {
        logx::write("error", "bridge send failed, command not delivered: " + s);
        if (ServerSession* f = fgPtr()) addError(*f, "后端进程不可用，命令未发送");
    }
}

// 协议号 → Go 后端能出的版本名（见 bridge-go/mcgen_data.go 的 mcGenVersions）。
static std::string versionForProtocol(int p) {
    switch (p) {
        case 755: return "1.17";
        case 756: return "1.17.1";
        case 757: return "1.18.1";
        case 758: return "1.18.2";
        case 759: return "1.19";
        case 760: return "1.19.2";
        case 761: return "1.19.3";
        case 762: return "1.19.4";
        case 763: return "1.20.1";
        case 764: return "1.20.2";
        case 765: return "1.20.4";
        case 766: return "1.20.6";
        case 767: return "1.21.1";
        case 768: return "1.21.3";
        case 769: return "1.21.4";
        case 770: return "1.21.5";
        case 771: return "1.21.6";
        case 772: return "1.21.8";
        case 773: return "1.21.10";
        case 774: return "1.21.11";
        case 775: return "26.1";
        case 776: return "26.2";
        case 777: return "26.3";
        default: return {};   // 778/779（26.4）暂无协议定义
    }
}

// 1.17 ~ 26.3 全部由 Go 后端处理：
//   1.20.x → go-mc；26.2/26.3 → 手写协议栈；其余 → 数据驱动协议栈（bridge-go/genclient.go）
Bridge::Backend App::backendForVersion(const std::string& v) {
    if (v.empty() || v == "auto") return Bridge::Backend::Auto;
    if (v == "26.x" || v == "26") return Bridge::Backend::Go;
    if (v.rfind("1.17", 0) == 0 || v.rfind("1.18", 0) == 0 || v.rfind("1.19", 0) == 0 ||
        v.rfind("1.20", 0) == 0 || v.rfind("1.21", 0) == 0 || v.rfind("26.", 0) == 0) {
        return Bridge::Backend::Go;
    }
    return Bridge::Backend::Auto;
}

// 从 ping 结果里的版本名猜后端。
//
// 服务器在 ping 里报的版本名五花八门，比如 example.org 报的是
// "Miik Casual 26.3"（MOTD 里的服务器名 + 版本），所以这里用子串匹配，
// 而不是像 backendForVersion 那样精确等于。
Bridge::Backend App::backendForServerVersion(const std::string& name) {
    if (name.empty()) return Bridge::Backend::Auto;
    // 1.17 ~ 26.x 全部交给 Go 后端（数据驱动协议栈 + go-mc + 手写 26.3 栈）
    if (name.find("1.17") != std::string::npos || name.find("1.18") != std::string::npos ||
        name.find("1.19") != std::string::npos || name.find("1.20") != std::string::npos ||
        name.find("1.21") != std::string::npos || name.find("26.") != std::string::npos) {
        return Bridge::Backend::Go;
    }
    return Bridge::Backend::Auto;
}

// 从服务器报的版本名里取出具体的 26.x 版本号（"26.2" / "26.3"）。
// ping 里报的常常是 "Miik Casual 26.3" 这种带前缀的串，取不到就返回空。
static std::string pick26xVersion(const std::string& name) {
    static const char* known[] = {"26.1", "26.2", "26.3"};
    for (const char* v : known) {
        if (name.find(v) != std::string::npos) return v;
    }
    if (name.find("26.") != std::string::npos) return "26.3";
    return {};
}

Bridge::Backend App::nextAutoBackend(const ServerSession& s) {
#ifdef MISTCRAFT_NO_LOG
    (void)s;
    return Bridge::Backend::Auto;
#else
    // 顺序按「兼容性从高到低」：Go 的 1.20.1 最容易被 ViaVersion 接受；
    // 然后 1.21.11 / 1.21.8 这两个 1.21.x；最后 26.x（只有真正的新版服务器认）。
    // 1.21.8 那个后端是「冒充版」：用 azalea 0.15.1（1.21.11 的包结构）把握手里的
    // 协议号改成 772 编译出来的。假端实测握手和 Login Start 都能被 772 正确解析，
    // 但 Configuration/Play 阶段没实测过，可能进不去 —— 所以排在 1.21.11 后面，
    // auto 只在 1.21.11 也被拒的时候才会试它。
    static const Bridge::Backend order[] = {
        Bridge::Backend::Go,
        Bridge::Backend::Rust12111,
        Bridge::Backend::Rust1218,
    };
    for (Bridge::Backend b : order) {
        if (b == bridge_.backendKind()) continue;
        bool tried = false;
        for (Bridge::Backend t : s.autoTried) {
            if (t == b) { tried = true; break; }
        }
        if (!tried) return b;
    }
    return Bridge::Backend::Auto;
#endif
}

bool App::switchBackend(Bridge::Backend want) {
    // 换后端等于换一整套协议实现，现有连接全部作废，先清干净
    for (auto& sp : sessions_) {
        sp->conn = ConnState::Idle;
        sp->players.clear();
        sp->latency = -1;
    }
    logx::write("app", std::string("switch backend -> ") + Bridge::versionOf(want));
    return bridge_.restart(want);
}

// 邮箱统一小写：同一个微软账户，用户每次输入的邮箱大小写可能不一样，
// 而缓存 key（文件名、azalea 缓存里的 cache_key）都是按字符串匹配的。
// 不统一就会「登录时用一种大小写、连接时用另一种」，两边对不上，
// 表现就是刚登录完又提示登录失效。
static std::string lowerAscii(std::string s) {
    for (auto& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// 版本是否在「已试过」列表里
static bool containsStr(const std::vector<std::string>& v, const std::string& s) {
    for (const auto& x : v) {
        if (x == s) return true;
    }
    return false;
}

// 协议版本降级链：新 → 旧。
// Go 后端一个进程管三套协议，连不上时靠这个往下换版本重试。
// 1.21.8 是独立的冒充版后端，它失败后直接跳到最保守的 1.20.1。
static std::string nextVersionAfter(const std::string& v) {
    // 从新往旧逐级退：26.3 → 26.2 → 26.1 → 1.21.11 → 1.21.8 → 1.21.4 → 1.20.1
    if (v == "26.3") return "26.2";
    if (v == "26.2" || v == "26.1") return "1.21.11";
    if (v == "1.21.11") return "1.21.8";
    if (v == "1.21.8" || v == "1.21.4") return "1.20.1";
    return {};   // 1.20.1 已经是最保守的版本，没有更低的了
}

#ifndef MISTCRAFT_NO_LOG
// 取后端日志（程序目录下的 bridge.log）尾部若干行，去掉 ANSI 转义。
//
// 目的：连不上时用户只需要看界面，不用去翻文件；把「卡在哪一步」直接摊在
// 错误提示里。后端那边每个阶段（DNS、握手、加密、认证、进世界）都会写一行。
static std::string tailOfBridgeLog(int maxLines) {
    wchar_t exePath[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    std::wstring dir;
    if (n > 0) {
        dir.assign(exePath, n);
        const size_t cut = dir.find_last_of(L"\\/");
        if (cut != std::wstring::npos) dir.resize(cut);
    }
    std::wstring file = dir + L"\\bridge.log";
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{};
    std::string raw;
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0) {
        const long long take = (std::min)(size.QuadPart, 16384LL);
        LARGE_INTEGER from{};
        from.QuadPart = size.QuadPart - take;
        SetFilePointerEx(h, from, nullptr, FILE_BEGIN);
        raw.resize(static_cast<size_t>(take));
        DWORD got = 0;
        if (!ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr)) got = 0;
        raw.resize(got);
    }
    CloseHandle(h);

    // 按行切开，去掉 ANSI 颜色码，只留最后 maxLines 行非空内容
    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\x1b') {  // 跳过 ANSI 转义序列
            if (i + 1 < raw.size() && raw[i + 1] == '[') {
                i += 2;
                while (i < raw.size() && !(raw[i] >= '@' && raw[i] <= '~')) ++i;
            }
            continue;
        }
        if (c == '\r') continue;
        if (c == '\n') {
            while (!cur.empty() && (cur.back() == ' ' || cur.back() == '\t')) cur.pop_back();
            if (!cur.empty()) lines.push_back(cur);
            cur.clear();
            continue;
        }
        if (cur.size() < 200) cur += c;
    }
    if (!cur.empty()) lines.push_back(cur);

    std::string out;
    // 优先挑“有阶段意义”的行：连接进度、认证、各阶段错误、断开原因。
    // debug 日志很啰嗦，全贴出来在聊天区根本看不清。
    std::vector<std::string> picked;
    for (const auto& ln : lines) {
        const bool keep = ln.find("[conn]") != std::string::npos ||
                          ln.find("ERROR") != std::string::npos ||
                          ln.find("Error") != std::string::npos ||
                          ln.find("error") != std::string::npos ||
                          ln.find("encryption request") != std::string::npos ||
                          ln.find("Finished auth") != std::string::npos ||
                          ln.find("Disconnect") != std::string::npos ||
                          ln.find("disconnect") != std::string::npos ||
                          ln.find("onfiguration") != std::string::npos ||
                          ln.find("Joined") != std::string::npos;
        if (keep) picked.push_back(ln);
    }
    if (picked.empty()) picked = lines;

    const int total = static_cast<int>(picked.size());
    const int from = (std::max)(0, total - maxLines);
    for (int i = from; i < total; ++i) {
        if (!out.empty()) out += "\n";
        out += picked[static_cast<size_t>(i)];
    }
    return out;
}

#endif

void App::sendConnect(ServerSession& s, bool resetAttempts) {
    // 界面选的版本决定要用哪个后端。和当前后端不一致时先换后端，
    // 等 ready 事件回来再真正发 connect（进程刚起来还不能收命令）。
    //
    // auto 的特别之处：它必须从"兼容性最好的 Go"开始试，不能沿用当前后端。
    // 之前 auto 返回 Auto（沿用当前），结果用户手动选过 26.3 之后再切回 auto，
    // auto 就拿 26.3 去连 1.20.1 服务器，一路报错还不会切 —— 看起来就是"auto 不动"。
    Bridge::Backend want = backendForVersion(s.version);
    if (s.version == "auto") {
        // Go 后端现在同时支持 1.20.1 和 26.3（26.3 是自研协议栈），
        // auto 直接用 Go，具体协议由下面 j["version"] 里的版本号决定，
        // 不用来回切换进程（切一次就要重启后端，慢且容易丢状态）。
        want = Bridge::Backend::Go;
        logx::write("app", "auto -> Go backend（版本由服务器 ping 结果决定）");
    }
    // 已经因为连不上而降级过（autoTried 非空）：不要再按用户选的版本切回去，
    // 否则「切到 Go → ready → 又按 version 切回 1.21.11」会来回死循环。
    if (!s.autoTried.empty()) {
        want = Bridge::Backend::Auto;
    }
    if (want != Bridge::Backend::Auto && want != bridge_.backendKind()) {
        if (!switchBackend(want)) {
            addError(s, std::string("切换协议后端失败（缺少 ") + Bridge::versionOf(want) + " 后端文件）");
            s.conn = ConnState::Idle;
            s.wantConnected = false;
            dirty_ = true;
            return;
        }
        addSystem(s, std::string("已切换到 ") + Bridge::versionOf(want) + " 协议后端");
        pendingReconnectAfterRestart_ = s.id;
        s.conn = ConnState::Connecting;
        s.statusText = "切换后端中…";
        s.wantConnected = true;
        dirty_ = true;
        return;
    }

    json j;
    j["cmd"] = "connect";
    j["session"] = s.id;
    j["host"] = s.host;
    j["port"] = s.port;
    // 正版账户的 token 缓存用邮箱做标识，和「添加账户」时的登录保持一致，
    // 否则每次连接都会重新要一次设备码。每个会话记自己的账户，切换账户不会串。
    // 统一小写，避免大小写不一致导致缓存对不上（见 lowerAscii 的注释）。
    const std::string acctKey = lowerAscii(s.accountEmail.empty() ? s.account : s.accountEmail);
    if (s.auth == "microsoft") {
        j["username"] = acctKey;
    } else {
        j["username"] = s.account;
    }
    // 实际发给后端的版本号。
    //
    // Go 后端一个进程就能处理 26.3 / 1.21.11 / 1.20.1 三套协议，所以「降级」
    // 不是换后端文件，而是换这里的版本号。规则：
    //   1. 用户明确选了版本 → 用用户的
    //   2. auto → 按 ping 到的服务器版本推断，推不出来默认 26.3
    //   3. 之前已经失败过 → 顺着 26.3 → 1.21.11 → 1.20.1 往下走，
    //      跳过已经试过的（这就是「自动降级到 1.20.1」的那一步）
    std::string targetVer = s.version;
    if (targetVer == "auto") {
        auto it = status_.find(s.host + ":" + std::to_string(s.port));
        // 优先用 ping JSON 里的 protocol 数字精确选版本（最可靠，不受版本名格式影响）
        if (it != status_.end() && it->second.ok && it->second.protocol > 0) {
            targetVer = versionForProtocol(it->second.protocol);
            if (targetVer.empty() && bridge_.backendKind() == Bridge::Backend::Go) {
                j["protocol"] = it->second.protocol;
                targetVer = "auto";
            }
        }
        if (targetVer.empty() || targetVer == "auto") {
            Bridge::Backend guess = Bridge::Backend::Auto;
            if (it != status_.end() && it->second.ok) {
                guess = backendForServerVersion(it->second.version);
            }
            if (guess == Bridge::Backend::Go) {
                // 版本名里能认出来就用它，认不出来默认 26.3
                const std::string v26 = (it != status_.end() && it->second.ok)
                                            ? pick26xVersion(it->second.version)
                                            : std::string();
                targetVer = v26.empty() ? "auto" : v26;
            } else {
                targetVer = "auto";
            }
        }
    }
    // 降级：当前版本已经试过就往后挪一个，直到找到一个没试过的
    for (int guard = 0; s.version == "auto" && guard < 8 && containsStr(s.triedVersions, targetVer); ++guard) {
        const std::string next = nextVersionAfter(targetVer);
        if (next.empty()) break;
        targetVer = next;
    }
    s.currentVersion = targetVer;
    j["version"] = targetVer;
    logx::write("app", "connect 使用协议版本 " + targetVer +
                           (s.triedVersions.empty() ? "" : "（已试过 " +
                            std::to_string(s.triedVersions.size()) + " 个版本，自动向后降级）"));
    j["auth"] = s.auth;
    j["cacheKey"] = acctKey;
    sendJson(j.dump());
    s.conn = ConnState::Connecting;
    s.statusText = "正在连接 " + s.host;
    s.wantConnected = true;
    s.connectStartedMs = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    if (resetAttempts) {
        s.reconnectAttempts = 0;
        // 用户主动发起的连接：auto 的试错记录作废，重新从第一个后端试
        s.autoTried.clear();
        s.triedVersions.clear();   // 用户主动重连：版本试错记录也作废
        s.reachedPlayingInAttempt = false;
    }
    s.reconnectPending = false;
    s.logTailAttached = false;
    // 用户主动发起连接（或重连）时清掉上一次的「致命失败」标记，
    // 否则换了版本/换了后端也连不回来。
    s.fatalDisconnect = false;
    dirty_ = true;
}

void App::disconnectSession(ServerSession& s, bool notify) {    logx::write("app", "disconnect session=" + s.id + " server=" + s.host + ":" +
                           std::to_string(s.port) + " account=" + s.account);
    json j;
    j["cmd"] = "disconnect";
    j["session"] = s.id;
    sendJson(j.dump());
    s.wantConnected = false;
    s.reconnectPending = false;
    s.conn = ConnState::Idle;
    s.latency = -1;
    s.players.clear();
    clearContainer(s);
    if (notify) addSystem(s, "已断开连接");
    dirty_ = true;
}

void App::clearContainer(ServerSession& s) {
    if (!s.container.open && s.container.items.empty()) return;
    s.container = ContainerState{};
    if (&s == fgPtr() && panel_ == Panel::Container) panel_ = Panel::None;
    dirty_ = true;
}

void App::clearHud(ServerSession& s) {
    const bool changed = !s.tabHeader.empty() || !s.tabHeaderAnsi.empty() ||
                         !s.tabFooter.empty() || !s.tabFooterAnsi.empty() ||
                         s.scoreboard.present || !s.scoreboard.entries.empty() ||
                         !s.scoreboard.title.empty() || !s.scoreboard.titleAnsi.empty() ||
                         !s.bossbars.empty();
    s.tabHeader.clear();
    s.tabHeaderAnsi.clear();
    s.tabFooter.clear();
    s.tabFooterAnsi.clear();
    s.scoreboard = ScoreboardState{};
    s.bossbars.clear();
    if (&s == fgPtr() && (panel_ == Panel::TabList || panel_ == Panel::Scoreboard)) {
        panel_ = Panel::None;
    }
    if (changed) dirty_ = true;
}

void App::containerClick(int slot, int button) {
    ServerSession* s = fgPtr();
    if (!s || !s->container.open) return;
    if (slot < 0 || slot >= static_cast<int>(s->container.items.size())) return;
    if (button != 0 && button != 1) return;
    s->container.selected = slot;
    s->container.detailScroll = 0;
    json j;
    j["cmd"] = "container_click";
    j["session"] = s->id;
    j["windowId"] = s->container.windowId;
    j["slot"] = slot;
    j["button"] = button;
    sendJson(j.dump());
    dirty_ = true;
}

void App::containerMoveSelection(int dx, int dy) {
    ServerSession* s = fgPtr();
    if (!s || !s->container.open) return;
    auto& c = s->container;
    const int n = static_cast<int>(c.items.size());
    if (n <= 0) return;
    const bool grid = splitLeftWidth(width_) >= 45;
    const int old = c.selected;
    int sel = std::clamp(c.selected, 0, n - 1);
    if (grid) {
        const int col = sel % 9;
        if (dx != 0) {
            const int next = sel + dx;
            if (next >= 0 && next < n && next / 9 == sel / 9) sel = next;
        } else if (dy != 0) {
            const int rows = (n + 8) / 9;
            const int row = std::clamp(sel / 9 + dy, 0, rows - 1);
            int next = row * 9 + col;
            while (next >= n && next - 9 >= 0) next -= 9;
            sel = std::clamp(next, 0, n - 1);
        }
    } else if (dy != 0) {
        sel = std::clamp(sel + dy, 0, n - 1);
    }
    if (sel != old) {
        c.selected = sel;
        c.detailScroll = 0;
        dirty_ = true;
    }
}

void App::containerClose() {
    ServerSession* s = fgPtr();
    if (!s || !s->container.open) return;
    json j;
    j["cmd"] = "container_close";
    j["session"] = s->id;
    j["windowId"] = s->container.windowId;
    sendJson(j.dump());
    dirty_ = true;
}

void App::containerScrollDetail(int delta) {
    ServerSession* s = fgPtr();
    if (!s || !s->container.open) return;
    const int next = std::clamp(s->container.detailScroll + delta, 0, 200);
    if (next != s->container.detailScroll) {
        s->container.detailScroll = next;
        dirty_ = true;
    }
}

// ─────────────────────────── 界面流转 ───────────────────────────

void App::leaveChat(bool disconnect) {
    ServerSession* s = fgPtr();
    logx::write("app", std::string("leaveChat disconnect=") + (disconnect ? "true" : "false") +
                           (s ? (" session=" + s->id) : ""));
    if (s) {
        if (disconnect) {
            disconnectSession(*s, false);
            const std::string id = s->id;
            const int idx = indexOfSession(id);
            if (idx >= 0) destroySession(idx);
        }
    }
    fg_ = -1;
    panel_ = Panel::None;
    showPlayers_ = false;
    showBossbars_ = false;
    enterServerList();
}

void App::requestLeaveForm() {
    if (form_.dirty) {
        dialog_ = Dialog::SaveForm;
        dialogText_ = "服务器信息有未保存的修改：保存 <A> / 舍弃 <D>";
        dirty_ = true;
        return;
    }
    cancelServerForm();
}

// ─────────────────────────── 连接 ───────────────────────────

void App::connectSelectedServer() {
    if (serverSel_ < 0 || serverSel_ >= static_cast<int>(cfg_.servers.size())) {
        dialogText_.clear();
        focus_ = Focus::Left;
        // 没有服务器时给个轻提示，显示在列表底部
        loginState_ = "先按 A 添加一个服务器";
        dirty_ = true;
        return;
    }
    const ServerEntry& srv = cfg_.servers[static_cast<size_t>(serverSel_)];
    cfg_.lastServer = srv.name;
    saveCfg();

    const std::string title = srv.name.empty() ? srv.host : srv.name;
    // 去重键带上账户：同一台服务器可以同时挂「A 账号」和「B 账号」两个连接
    const std::string key = sessionKey(auth_, username_, srv.host, srv.port);
    logx::write("app", "connect request " + title + " " + srv.host + ":" +
                           std::to_string(srv.port) + " version=" +
                           (srv.version.empty() ? "auto" : srv.version) + " account=" +
                           username_ + " auth=" + auth_ + " key=" + key);

    auto it = sessionIdByKey_.find(key);
    if (it != sessionIdByKey_.end()) {
        const int idx = indexOfSession(it->second);
        if (idx >= 0) {
            ServerSession& old = *sessions_[static_cast<size_t>(idx)];
            if (old.conn == ConnState::Disconnected || old.conn == ConnState::Idle) {
                // 这个账户对这台服务器有记录，但连接已经断了：复用会话重连
                setForeground(idx);
                addSystem(old, "重新连接 " + srv.host + ":" + std::to_string(srv.port));
                sendConnect(old);
            } else {
                // 连接还活着（可能挂在后台）：直接拉到前台
                setForeground(idx);
            }
            return;
        }
        sessionIdByKey_.erase(it);
    }

    const std::string id = "s" + std::to_string(nextSessionSeq_++);
    ServerSession& s = makeSession(title, srv.host, srv.port,
                                   srv.version.empty() ? "auto" : srv.version, id);
    sessionIdByKey_[key] = id;
    fg_ = static_cast<int>(sessions_.size()) - 1;
    screen_ = Screen::Chat;
    panel_ = Panel::None;
    focus_ = Focus::Left;
    s.inputFocused = true;
    addSystem(s, "连接 " + srv.host + ":" + std::to_string(srv.port) + "  版本 " + s.version +
                     "  账户 " + username_);
    sendConnect(s);
    dirty_ = true;
}

void App::configure(const std::string& target, const std::string& name,
                    const std::string& ver) {
    if (!target.empty()) parseAddress(target, host_, port_);
    if (!name.empty()) username_ = name;
    if (!ver.empty()) version_ = ver;
}

void App::autoConnect() {
    const std::string id = "s" + std::to_string(nextSessionSeq_++);
    ServerSession& s = makeSession(host_ + ":" + std::to_string(port_), host_, port_, version_, id);
    sessionIdByKey_[sessionKey(auth_, username_, host_, port_)] = id;
    fg_ = static_cast<int>(sessions_.size()) - 1;
    screen_ = Screen::Chat;
    panel_ = Panel::None;
    s.inputFocused = true;
    addSystem(s, "准备连接 " + host_ + ":" + std::to_string(port_) + "  版本 " + version_);
    // 后端进程刚拉起时可能还没开始读 stdin，直接写会丢命令。
    // 这里先记下「等 ready 再连」，收到 ready 事件时真正发起连接。
    s.conn = ConnState::Idle;
    s.wantConnected = true;
    s.statusText = "等待后端就绪";
    dirty_ = true;
}

// ─────────────────────────── 聊天缓冲 ───────────────────────────

void App::addChat(ServerSession& s, const std::string& ansi, const std::string& plain,
                  int type, const std::string& sender, const std::string& rawJson, bool serverMessage) {
    ChatLine line;
    line.sequence = nextChatSequence_++;
    line.serverMessage = serverMessage;
    line.ansi = ansi;
    line.plain = plain;
    line.rawJson = rawJson;
    line.type = type;
    line.sender = sender;
    line.time = nowClock();
    s.chat.push_back(std::move(line));
    while (s.chat.size() > 4000) s.chat.pop_front();
    dirty_ = true;
}

void App::addSystem(ServerSession& s, const std::string& text) {
    addChat(s, "\x1b[90m" + text + "\x1b[0m", text, 1, "");
}

void App::addError(ServerSession& s, const std::string& text) {
    addChat(s, "\x1b[91m" + text + "\x1b[0m", text, 1, "");
}

// ─────────────────────────── 服务器表单 ───────────────────────────

std::string App::formFieldValue(int idx) const {
    switch (idx) {
        case 0: return form_.name;
        case 1: return form_.host;
        case 2: return form_.port;
        case 3: return form_.version;
        default: return {};
    }
}

void App::openServerEditor(int index) {
    form_ = ServerForm{};
    form_.active = true;
    form_.editIndex = index;
    if (index >= 0 && index < static_cast<int>(cfg_.servers.size())) {
        const ServerEntry& s = cfg_.servers[static_cast<size_t>(index)];
        form_.name = s.name;
        form_.host = s.host;
        form_.port = std::to_string(s.port);
        form_.version = s.version;
    } else {
        form_.name = "";
        form_.host = "";
        form_.port = "25565";
        form_.version = "auto";
    }
    form_.focus = (index >= 0) ? 0 : 1;   // 新建时直接聚焦地址
    form_.dirty = false;
    screen_ = Screen::ServerEdit;
    focus_ = Focus::Left;
    dirty_ = true;
}

void App::adjustFormVersion(int delta) {
    if (versions_.empty()) return;
    int cur = 0;
    for (size_t i = 0; i < versions_.size(); ++i) {
        if (form_.version == versions_[i]) {
            cur = static_cast<int>(i);
            break;
        }
    }
    const int n = static_cast<int>(versions_.size());
    cur = (cur + delta + n) % n;
    form_.version = versions_[static_cast<size_t>(cur)];
    form_.dirty = true;
    dirty_ = true;
}

void App::saveServerForm() {
    const std::string host = trim(form_.host);
    loginState_.clear();
    if (host.empty()) {
        loginState_ = "服务器地址不能为空";
        return;
    }
    int port = 25565;
    const std::string portText = trim(form_.port);
    if (!portText.empty()) {
        if (!isAllDigits(portText)) {
            loginState_ = "端口必须是数字";
            return;
        }
        port = std::stoi(portText);
        if (port <= 0 || port > 65535) {
            loginState_ = "端口范围 1-65535";
            return;
        }
    }
    std::string name = trim(form_.name);
    if (name.empty()) name = host;

    ServerEntry entry;
    entry.name = name;
    entry.host = host;
    entry.port = port;
    entry.version = form_.version.empty() ? "auto" : form_.version;

    if (form_.editIndex >= 0 && form_.editIndex < static_cast<int>(cfg_.servers.size())) {
        cfg_.servers[static_cast<size_t>(form_.editIndex)] = entry;
        serverSel_ = form_.editIndex;
    } else {
        cfg_.servers.push_back(entry);
        serverSel_ = static_cast<int>(cfg_.servers.size()) - 1;
    }
    saveCfg();
    form_.active = false;
    form_.dirty = false;
    dialog_ = Dialog::None;
    enterServerList();
    pingServer(entry);
}

void App::cancelServerForm() {
    form_.active = false;
    form_.dirty = false;
    dialog_ = Dialog::None;
    enterServerList();
}

void App::deleteSelectedServer() {
    if (serverSel_ < 0 || serverSel_ >= static_cast<int>(cfg_.servers.size())) return;
    const std::string name = cfg_.servers[static_cast<size_t>(serverSel_)].name;
    cfg_.servers.erase(cfg_.servers.begin() + serverSel_);
    if (serverSel_ >= static_cast<int>(cfg_.servers.size())) {
        serverSel_ = std::max(0, static_cast<int>(cfg_.servers.size()) - 1);
    }
    saveCfg();
    loginState_ = "已删除服务器 " + name;
    dirty_ = true;
}

// ─────────────────────────── ping ───────────────────────────

void App::pingServer(const ServerEntry& s) {
    const std::string key = serverKey(s.host, s.port);
    ServerStatus& st = status_[key];
    st.pending = true;
    json j;
    j["cmd"] = "ping";
    j["session"] = "main";
    j["key"] = key;
    j["host"] = s.host;
    j["port"] = s.port;
    j["version"] = s.version;
    sendJson(j.dump());
}

void App::refreshAllServerStatus() {
    for (const auto& s : cfg_.servers) pingServer(s);
    lastStatusRefresh_ = std::chrono::steady_clock::now();
    dirty_ = true;
}

const ServerStatus* App::statusFor(const ServerEntry& s) const {
    const auto it = status_.find(serverKey(s.host, s.port));
    if (it == status_.end()) return nullptr;
    return &it->second;
}

// ─────────────────────────── 账户 ───────────────────────────

void App::beginAddAccount(bool microsoft) {
    accountAdding_ = true;
    accountAddingMs_ = microsoft;
    addBuffer_.clear();
    addTypeLabel_ = microsoft ? "正版（要填微软账户邮箱）" : "离线（自定玩家名）";
    loginState_.clear();
    screen_ = Screen::AccountList;
    dirty_ = true;
}

void App::commitAddAccount() {
    const std::string val = trim(addBuffer_);
    logx::write("app", std::string("add account microsoft=") + (accountAddingMs_ ? "1" : "0") +
                           " value=" + val);
    if (val.empty()) {
        loginState_ = accountAddingMs_ ? "邮箱不能为空" : "玩家名不能为空";
        return;
    }

    if (!accountAddingMs_) {
        Account a;
        a.name = val;
        a.auth = "offline";
        cfg_.accounts.push_back(a);
        saveCfg();
        loginState_ = "已添加离线账户 " + val;
        accountSel_ = static_cast<int>(cfg_.accounts.size()) - 1;
        accountAdding_ = false;
        addBuffer_.clear();
        dirty_ = true;
        return;
    }

    // 正版：先落一条待登录记录，等登录回来再补 UUID / 真实玩家名
    Account a;
    a.name = val;
    a.email = val;
    a.auth = "microsoft";
    a.loggedIn = false;
    cfg_.accounts.push_back(a);
    accountSel_ = static_cast<int>(cfg_.accounts.size()) - 1;
    saveCfg();

    json j;
    j["cmd"] = "login";
    j["session"] = "main";
    j["account"] = val;
    sendJson(j.dump());

    loginPending_ = true;
    loginState_ = "正在登录 " + val + "，请按提示在浏览器完成授权";
    accountAdding_ = false;
    addBuffer_.clear();
    dirty_ = true;
}

// 发起正版登录。
//
// 设备码流程只有 Go 后端实现了（它还负责把令牌写成 azalea 缓存给 Rust 复用）。
// 当前跑的是 Rust 后端时直接发 {"cmd":"login"}，命令会被后端的分发直接丢掉，
// 用户看到的就是「点了登录，不弹浏览器、不给授权码，什么都没发生」。
// 所以这里先把后端切回 Go，等 ready 事件到了再真正发 login。
void App::requestLogin(const std::string& account) {
    const std::string acct = lowerAscii(account);
    if (bridge_.backendKind() != Bridge::Backend::Go) {
        logx::write("app", "login needs go backend, switching… account=" + acct);
        if (!switchBackend(Bridge::Backend::Go)) {
            loginPending_ = false;
            loginState_ = "切换登录后端失败，找不到 Go 后端文件";
            dirty_ = true;
            return;
        }
        pendingLoginAccount_ = acct;
        loginPending_ = true;
        loginState_ = "正在切回登录后端…";
        dirty_ = true;
        return;
    }
    json j;
    j["cmd"] = "login";
    j["session"] = "main";
    j["account"] = acct;
    sendJson(j.dump());
    logx::write("app", "login request account=" + acct);
    loginPending_ = true;
    loginState_ = "正在登录 " + acct + "，请按提示在浏览器完成授权";
    dirty_ = true;
}

void App::editSelectedAccount() {
    if (accountSel_ < 0 || accountSel_ >= static_cast<int>(cfg_.accounts.size())) return;
    Account& a = cfg_.accounts[static_cast<size_t>(accountSel_)];
    if (a.auth == "microsoft") {
        // 正版账户不能手改名字，改成重新登录（名字由微软账号决定）
        requestLogin(a.email.empty() ? a.name : a.email);
        return;
    }
    accountAdding_ = true;
    accountAddingMs_ = false;
    addBuffer_ = a.name;
    addTypeLabel_ = "离线";
    dirty_ = true;
}

void App::deleteSelectedAccount() {
    if (accountSel_ < 0 || accountSel_ >= static_cast<int>(cfg_.accounts.size())) return;
    const std::string name = cfg_.accounts[static_cast<size_t>(accountSel_)].name;
    cfg_.accounts.erase(cfg_.accounts.begin() + accountSel_);
    if (accountSel_ >= static_cast<int>(cfg_.accounts.size())) {
        accountSel_ = std::max(0, static_cast<int>(cfg_.accounts.size()) - 1);
    }
    saveCfg();
    loginState_ = "已删除账户 " + name;
    dirty_ = true;
}

void App::applySelectedAccount() {
    if (accountSel_ < 0 || accountSel_ >= static_cast<int>(cfg_.accounts.size())) return;
    const Account& a = cfg_.accounts[static_cast<size_t>(accountSel_)];
    logx::write("app", "use account " + a.name + " auth=" + a.auth + " email=" + a.email +
                           " loggedIn=" + (a.loggedIn ? "1" : "0"));
    username_ = a.name;
    auth_ = a.auth;
    accountEmail_ = a.email;
    cfg_.lastAccount = a.name;
    saveCfg();
    // 列表底部那行本身已经写了「当前账户 X（类型）」，这里只补充额外提示，
    // 再带一遍账户名就会出现「当前账户 X  当前账户 X」的重复。
    loginState_.clear();
    if (a.auth == "microsoft" && !a.loggedIn) {
        loginState_ = "这个正版账户还没登录，连接时会要求浏览器授权";
    }
    enterServerList();
}

// ─────────────────────────── 后端事件 ───────────────────────────

static ContainerItem readContainerItem(const json& p) {
    ContainerItem e;
    if (!p.is_object()) return e;
    e.present = true;
    if (p.contains("id") && p["id"].is_number()) e.id = p["id"].get<int>();
    if (p.contains("count") && p["count"].is_number()) e.count = p["count"].get<int>();
    if (p.contains("item") && p["item"].is_string()) e.item = p["item"].get<std::string>();
    if (p.contains("name") && p["name"].is_string()) e.name = p["name"].get<std::string>();
    if (p.contains("lore") && p["lore"].is_array()) {
        for (const auto& line : p["lore"]) {
            if (line.is_string()) e.lore.push_back(line.get<std::string>());
            if (e.lore.size() >= 64) break;
        }
    }
    if (p.contains("details") && p["details"].is_array()) {
        for (const auto& line : p["details"]) {
            if (line.is_string()) e.details.push_back(line.get<std::string>());
            if (e.details.size() >= 64) break;
        }
    }
    return e;
}

void App::onBackendEvent(const std::string& line) {
    // 后端 JSON 里字段类型可能和预期不一致（Go 和 Rust 两个后端各写各的，
    // 比如 gamemode 一个发 int 一个发字符串）。类型不匹配时 nlohmann 会抛异常，
    // 没接住就是整个进程 0xc0000409 直接没了。这里统一兜住：单条事件出问题
    // 只记一笔日志，不影响连接和界面。
    try {
        onBackendEventImpl(line);
    } catch (const std::exception& e) {
        logx::write("app", std::string("事件处理异常（已忽略）: ") + e.what());
    } catch (...) {
        logx::write("app", "事件处理异常（未知类型，已忽略）");
    }
}

void App::onBackendEventImpl(const std::string& line) {
    json j;
    try {
        j = json::parse(line);
    } catch (...) {
        return;
    }
    if (!j.is_object() || !j.contains("ev")) return;
    const std::string ev = j.value("ev", "");
    const std::string sid = j.value("session", std::string("main"));
    const int idx = indexOfSession(sid);
    ServerSession* s = (idx >= 0) ? sessions_[static_cast<size_t>(idx)].get() : nullptr;

    // ── 后端就绪 ──
    if (ev == "ready") {
        // 注意：不要用后端上报的 versions 覆盖界面列表。
        // 一个后端只认一个协议版本（Go 只报 1.20.1），覆盖完界面就只剩
        // auto + 当前后端那一个版本，用户根本没得选。列表是全局的，
        // 选具体版本时按需切换后端（见 sendConnect）。
        // 注意：这里必须传 resetAttempts=false。传 true 会把 auto 的试错记录清空
        // 并强制从 Go 重新开始，于是「切到下一个后端 → ready → 又切回 Go」死循环。
        // 只有用户主动点连接才该重置。
        for (auto& sp : sessions_) {
            if (sp->conn == ConnState::Idle && sp->wantConnected) sendConnect(*sp, false);
        }
        // 刚换完后端、等着重连的那个会话
        if (!pendingReconnectAfterRestart_.empty()) {
            const std::string id = pendingReconnectAfterRestart_;
            pendingReconnectAfterRestart_.clear();
            const int idx2 = indexOfSession(id);
            if (idx2 >= 0 && sessions_[idx2]->wantConnected) sendConnect(*sessions_[idx2], false);
        }
        // 刚切回 Go 后端、等着发正版登录请求的账户
        if (!pendingLoginAccount_.empty()) {
            const std::string acct = pendingLoginAccount_;
            pendingLoginAccount_.clear();
            requestLogin(acct);
        }
        statusRefreshWanted_ = true;
        dirty_ = true;
        return;
    }

    // ── 正版登录结果（不属于任何连接会话）──
    if (ev == "login") {
        const bool okVal = j.contains("ok") && j["ok"].is_boolean() && j["ok"].get<bool>();
        const std::string account = j.value("account", "");
        const bool started = j.value("stage", "") == "start";
        if (started) {
            loginPending_ = true;
            loginState_ = "正在登录 " + account;
            dirty_ = true;
            return;
        }
        loginPending_ = false;
        if (okVal) {
            const std::string name = j.value("name", account);
            const std::string uuid = j.value("uuid", "");
            for (auto& a : cfg_.accounts) {
                if (a.auth == "microsoft" && (a.email == account || a.name == account)) {
                    a.name = name;
                    a.email = account;
                    a.uuid = uuid;
                    a.loggedIn = true;
                }
            }
            for (auto& a : cfg_.accounts) {
                if (a.auth == "microsoft" && a.email == account) {
                    username_ = a.name;
                    auth_ = "microsoft";
                    accountEmail_ = a.email;
                    cfg_.lastAccount = a.name;
                }
            }
            saveCfg();
            // 登录成功≠缓存写成功。正版 token 落在 %APPDATA%\Mistcraft\msa-cache\azalea-auth.json，
            // 这个文件是 Rust 后端（1.21.11 / 1.21.8 / 26.x）连正版服的唯一凭证。
            // 它要是没写出来，用户就会遇到「刚登录完，切过去进服又说登录失效」。
            // 这里登录一成功就检查一次，缺失就直接在界面上报出来，不用等连接时才撞上。
            wchar_t appdata[MAX_PATH * 2]{};
            const DWORD n1 = GetEnvironmentVariableW(L"APPDATA", appdata, static_cast<DWORD>(std::size(appdata)));
            std::wstring cacheFile = (n1 > 0) ? std::wstring(appdata, n1) : std::wstring(L".");
            cacheFile += L"\\Mistcraft\\msa-cache\\azalea-auth.json";
            const bool cacheOk = GetFileAttributesW(cacheFile.c_str()) != INVALID_FILE_ATTRIBUTES;
            logx::write("app", std::string("login ok, azalea cache ") + (cacheOk ? "present" : "MISSING"));
            loginState_ = "正版登录成功：" + name + (uuid.empty() ? "" : "（" + uuid + "）") +
                          (cacheOk ? "，登录已保存" : "，但登录缓存没写成功（进正版服会提示失效）");
        } else {
            loginState_ = "正版登录失败：" + j.value("error", "未知错误");
            // 失败的占位账户删掉，避免列表里堆积无效项
            for (size_t i = 0; i < cfg_.accounts.size(); ++i) {
                if (cfg_.accounts[i].auth == "microsoft" && cfg_.accounts[i].email == account &&
                    !cfg_.accounts[i].loggedIn) {
                    cfg_.accounts.erase(cfg_.accounts.begin() + static_cast<long>(i));
                    if (accountSel_ >= static_cast<int>(cfg_.accounts.size())) {
                        accountSel_ = std::max(0, static_cast<int>(cfg_.accounts.size()) - 1);
                    }
                    break;
                }
            }
            saveCfg();
        }
        dirty_ = true;
        return;
    }

    // ── msaa 授权码 ──
    if (ev == "msa_code") {
        const std::string code = j.value("userCode", "");
        const std::string url = j.value("url", "https://microsoft.com/link");
        loginState_ = "请在浏览器打开 " + url + " 输入代码 " + code;
        if (s) {
            s->authCode = code;
            s->authUrl = url;
            s->statusText = "等待正版授权（代码 " + code + "）";
            addSystem(*s, "正版认证：浏览器打开 " + url + " 输入代码 " + code);
            addSystem(*s, "授权完成后会自动继续连接，不用手动重试");
        }
        dirty_ = true;
        return;
    }

    // ── 服务器状态查询结果 ──
    if (ev == "pong") {
        const std::string key = j.value("key", "");
        if (key.empty()) return;
        ServerStatus st;
        st.pending = false;
        const bool okVal = j.value("ok", false);
        st.ok = okVal;
        if (okVal && j.contains("data")) {
            const auto& d = j["data"];
            if (d.contains("version")) {
                const auto& v = d["version"];
                if (v.is_object()) {
                    st.version = v.value("name", "");
                    if (v.contains("protocol") && v["protocol"].is_number())
                        st.protocol = v["protocol"].get<int>();
                } else if (v.is_string()) st.version = v.get<std::string>();
            }
            if (d.contains("players") && d["players"].is_object()) {
                st.online = d["players"].value("online", 0);
                st.maxPlayers = d["players"].value("max", 0);
            }
            if (j.contains("motdAnsi") && j["motdAnsi"].is_string() &&
                !j["motdAnsi"].get<std::string>().empty()) {
                st.motd = j["motdAnsi"].get<std::string>();
            } else {
                st.motd = flattenMotd(d);
            }
        }
        st.latency = j.value("latency", -1);
        status_[key] = st;
        dirty_ = true;
        return;
    }

    // 以下事件都归属某个连接会话
    if (!s) return;

    if (ev == "state") {
        const std::string v = j.value("value", "");
        if (v == "connecting") {
            s->conn = ConnState::Connecting;
            s->statusText = "正在连接…";
            clearContainer(*s);
            clearHud(*s);
        } else if (v == "login") {
            s->conn = ConnState::Login;
            s->statusText = "已登录，等待进入世界…";
        } else if (v == "playing") {
            s->conn = ConnState::Playing;
            s->statusText = "游戏中";
            s->authCode.clear();
            s->authUrl.clear();
            s->reachedPlayingInAttempt = true;
            // 连上了说明这个后端是对的，清掉 auto 的试错记录，
            // 免得以后重连同一个服务器时跳过它
            s->autoTried.clear();
        } else if (v == "disconnected") {
            const bool wasConnected = s->wantConnected;
            s->conn = ConnState::Disconnected;
            s->statusText = "已断开";
            s->latency = -1;
            s->players.clear();
            clearContainer(*s);
            clearHud(*s);
            if (wasConnected) {
                if (s->conn == ConnState::Playing || s->conn == ConnState::Login ||
                    s->conn == ConnState::Connecting) {
                    // 意外掉线：5 秒后重连，最多 3 次
                }
                // fatalDisconnect：服务器已经明确拒绝（版本不符 / 被踢 / 封禁），
                // 重连只会得到同样的结果，不再排队。
                if (!s->fatalDisconnect) {
                    s->reconnectPending = true;
                    s->reconnectAt = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                }
            }
        }
        dirty_ = true;
        return;
    }

    if (ev == "version") {
        s->actualVersion = j.value("value", "?");
        if (s->actualVersion != "?") s->currentVersion = s->actualVersion;
        dirty_ = true;
        return;
    }

    if (ev == "log") {
        const std::string text = j.value("text", "");
        const std::string level = j.value("level", "info");
        if (level == "warn") addChat(*s, "\x1b[93m" + text + "\x1b[0m", text, 1, "");
        else addSystem(*s, text);
        return;
    }

    if (ev == "message") {
        const std::string type = j.value("type", "system");
        const std::string ansi = j.value("ansi", "");
        const std::string plain = j.value("plain", "");
        const std::string sender = (j.contains("sender") && j["sender"].is_string())
                                       ? j["sender"].get<std::string>() : "";
        if (type == "actionbar") {
            s->actionBar = plain;
            s->lastActionBarTs = static_cast<uint64_t>(std::time(nullptr));
            dirty_ = true;
            return;
        }
        const int t = (type == "chat") ? 0 : 1;
        std::string raw;
        if (j.contains("json") && !j["json"].is_null()) {
            try {
                raw = j["json"].dump();
            } catch (...) {
                raw.clear();
            }
        }
        addChat(*s, ansi.empty() ? plain : ansi, plain, t, sender, raw, true);
        return;
    }

    if (ev == "tab_header") {
        s->tabHeader = j.value("header", std::string(""));
        s->tabHeaderAnsi = j.value("headerAnsi", s->tabHeader);
        s->tabFooter = j.value("footer", std::string(""));
        s->tabFooterAnsi = j.value("footerAnsi", s->tabFooter);
        dirty_ = true;
        return;
    }

    if (ev == "scoreboard") {
        ScoreboardState st;
        st.present = j.value("present", false);
        st.objective = j.value("objective", std::string(""));
        st.title = j.value("title", std::string(""));
        st.titleAnsi = j.value("titleAnsi", st.title);
        if (j.contains("entries") && j["entries"].is_array()) {
            st.entries.reserve(std::min<size_t>(j["entries"].size(), 128));
            for (const auto& e : j["entries"]) {
                if (st.entries.size() >= 128) break;
                if (!e.is_object()) continue;
                ScoreRow r;
                r.text = e.value("text", std::string(""));
                r.textAnsi = e.value("textAnsi", r.text);
                r.value = e.value("value", 0);
                r.valueText = e.value("valueText", std::string(""));
                if (r.valueText.empty()) r.valueText = std::to_string(r.value);
                r.valueAnsi = e.value("valueAnsi", r.valueText);
                r.hideNumber = e.value("hideNumber", false);
                st.entries.push_back(std::move(r));
            }
        }
        s->scoreboard = std::move(st);
        dirty_ = true;
        return;
    }

    if (ev == "bossbars") {
        s->bossbars.clear();
        if (j.contains("list") && j["list"].is_array()) {
            for (const auto& b : j["list"]) {
                if (!b.is_object()) continue;
                BossBarEntry e;
                e.id = b.value("id", std::string(""));
                e.title = b.value("title", std::string(""));
                e.titleAnsi = b.value("titleAnsi", e.title);
                if (b.contains("health") && b["health"].is_number())
                    e.health = b["health"].get<double>();
                if (b.contains("color") && b["color"].is_number()) e.color = b["color"].get<int>();
                if (b.contains("overlay") && b["overlay"].is_number()) e.overlay = b["overlay"].get<int>();
                if (b.contains("flags") && b["flags"].is_number()) e.flags = b["flags"].get<int>();
                s->bossbars.push_back(std::move(e));
            }
        }
        dirty_ = true;
        return;
    }

    if (ev == "players") {
        s->players.clear();
        if (j.contains("list") && j["list"].is_array()) {
            for (const auto& p : j["list"]) {
                PlayerEntry e;
                e.name = p.value("name", std::string(""));
                e.uuid = p.value("uuid", std::string(""));
                if (p.contains("display") && p["display"].is_string())
                    e.display = p["display"].get<std::string>();
                if (p.contains("displayAnsi") && p["displayAnsi"].is_string())
                    e.displayAnsi = p["displayAnsi"].get<std::string>();
                if (e.displayAnsi.empty()) e.displayAnsi = e.display;
                if (p.contains("listed")) {
                    if (p["listed"].is_boolean()) e.listed = p["listed"].get<bool>();
                    else if (p["listed"].is_number()) e.listed = p["listed"].get<double>() != 0;
                }
                if (p.contains("order") && p["order"].is_number()) e.listOrder = p["order"].get<int>();
                else if (p.contains("listOrder") && p["listOrder"].is_number()) e.listOrder = p["listOrder"].get<int>();
                if (p.contains("ping") && p["ping"].is_number()) e.ping = p["ping"].get<int>();
                // gamemode：Go 后端发 int，Rust 后端发 "survival"/"creative" 这种字符串。
                // 之前直接 value("gamemode", -1) 按 int 取，碰上字符串会抛类型异常，
                // 而这里没有 catch —— 表现为一收到 players 进程就没了（0xc0000409）。
                if (p.contains("gamemode")) {
                    const auto& g = p["gamemode"];
                    if (g.is_number()) {
                        e.gamemode = g.get<int>();
                    } else if (g.is_string()) {
                        const std::string gs = g.get<std::string>();
                        if (gs == "survival") e.gamemode = 0;
                        else if (gs == "creative") e.gamemode = 1;
                        else if (gs == "adventure") e.gamemode = 2;
                        else if (gs == "spectator") e.gamemode = 3;
                    }
                }
                if (p.contains("self") && p["self"].is_boolean()) e.self = p["self"].get<bool>();
                s->players.push_back(std::move(e));
            }
        }
        dirty_ = true;
        return;
    }

    if (ev == "container_open") {
        ContainerState c;
        c.open = true;
        c.windowId = j.value("windowId", -1);
        c.inventoryType = j.value("inventoryType", 0);
        c.title = j.value("title", std::string(""));
        c.stateId = j.value("stateId", 0);
        s->container = std::move(c);
        s->inputFocused = false;
        if (s == fgPtr()) {
            panel_ = Panel::Container;
            showPlayers_ = false;
            focus_ = Focus::Left;
        }
        dirty_ = true;
        return;
    }

    if (ev == "container_items") {
        const int windowId = j.value("windowId", -1);
        if (!s->container.open || windowId != s->container.windowId) return;
        std::vector<ContainerItem> items;
        if (j.contains("items") && j["items"].is_array()) {
            items.reserve(std::min<size_t>(j["items"].size(), 512));
            for (const auto& p : j["items"]) {
                if (items.size() >= 512) break;
                items.push_back(readContainerItem(p));
            }
        }
        s->container.items = std::move(items);
        if (j.contains("stateId") && j["stateId"].is_number())
            s->container.stateId = j["stateId"].get<int>();
        if (j.contains("carried")) s->container.carried = readContainerItem(j["carried"]);
        if (s->container.selected >= static_cast<int>(s->container.items.size()))
            s->container.selected = std::max(0, static_cast<int>(s->container.items.size()) - 1);
        s->container.detailScroll = 0;
        dirty_ = true;
        return;
    }

    if (ev == "container_slot") {
        const int windowId = j.value("windowId", -1);
        const int slot = j.value("slot", -2);
        if (!s->container.open || windowId != s->container.windowId) return;
        if (j.contains("stateId") && j["stateId"].is_number())
            s->container.stateId = j["stateId"].get<int>();
        if (slot == -1) {
            if (j.contains("item")) s->container.carried = readContainerItem(j["item"]);
        } else if (slot >= 0 && slot < static_cast<int>(s->container.items.size())) {
            s->container.items[static_cast<size_t>(slot)] = readContainerItem(j["item"]);
        }
        dirty_ = true;
        return;
    }

    if (ev == "container_cursor") {
        if (s->container.open && j.contains("carried"))
            s->container.carried = readContainerItem(j["carried"]);
        dirty_ = true;
        return;
    }

    if (ev == "container_property") {
        // 熔炉进度等窗口属性：接受该事件，但界面目前不显示进度条。
        return;
    }

    if (ev == "container_close") {
        const int windowId = j.value("windowId", -1);
        if (s->container.open && (windowId < 0 || windowId == s->container.windowId))
            clearContainer(*s);
        dirty_ = true;
        return;
    }

    if (ev == "transfer") {
        const std::string host = j.value("host", std::string(""));
        const int port = j.value("port", 0);
        if (!host.empty() && port > 0) {
            s->host = host;
            s->port = port;
            s->statusText = "正在转移到 " + host + ":" + std::to_string(port);
            addSystem(*s, "服务器要求转移到 " + host + ":" + std::to_string(port) + "，正在重新连接…");
        }
        s->players.clear();
        clearContainer(*s);
        clearHud(*s);
        dirty_ = true;
        return;
    }

    if (ev == "health") {
        // 后端发的可能是 20.0 这种浮点，按 int 直接取会抛类型异常
        if (j.contains("health") && j["health"].is_number())
            s->health = static_cast<int>(j["health"].get<double>());
        if (j.contains("food") && j["food"].is_number())
            s->food = static_cast<int>(j["food"].get<double>());
        dirty_ = true;
        return;
    }

    if (ev == "stats") {
        s->gameMode = j.value("gamemode", std::string(""));
        s->dimension = j.value("dimension", std::string(""));
        s->xpLevel = j.value("level", 0);
        s->xpPoints = j.value("points", 0);
        s->xpProgress = j.value("progress", 0.0);
        s->serverTps = j.value("tps", -1.0);
        s->serverMspt = j.value("mspt", -1.0);
        s->serverBrand = j.value("brand", std::string(""));
        if (j.contains("health") && j["health"].is_number())
            s->health = static_cast<int>(j["health"].get<double>());
        if (j.contains("food") && j["food"].is_number())
            s->food = static_cast<int>(j["food"].get<double>());
        dirty_ = true;
        return;
    }

    if (ev == "position") {
        s->pos[0] = j.value("x", 0.0);
        s->pos[1] = j.value("y", 0.0);
        s->pos[2] = j.value("z", 0.0);
        dirty_ = true;
        return;
    }

    if (ev == "kicked") {
        addError(*s, "被服务器踢出：" + j.value("reason", ""));
        s->conn = ConnState::Disconnected;
        s->statusText = "已被踢出";
        s->wantConnected = false;
        clearContainer(*s);
        clearHud(*s);
        dirty_ = true;
        return;
    }

    if (ev == "error") {
        const std::string msg = j.value("message", "未知错误");
        addError(*s, msg);
#ifndef MISTCRAFT_NO_LOG
        // 进服前失败时，把后端日志尾部摊出来，省得用户再去翻 bridge.log。
        // 只附一次，避免自动降级把同样几行刷好几遍。
        if (!s->reachedPlayingInAttempt && !s->logTailAttached) {
            const std::string tail = tailOfBridgeLog(8);
            if (!tail.empty()) {
                s->logTailAttached = true;
                addSystem(*s, "后端日志尾部：\n" + tail);
            }
        }
#endif
        // 协议解析错位现在由后端「跳过坏包」兜底，这里只提示一句，不改版本
        if (msg.find("协议解析失败") != std::string::npos) {
            addSystem(*s, "收到无法解析的数据包，已跳过并保持连接");
        }

        // Only auto may try another protocol; never retry rejected credentials.
        if (s->version == "auto" && !s->reachedPlayingInAttempt && j.value("retryVersion", true)) {
            // 记住这个版本已经试过，下次自动往后降一级（26.3 → 1.21.11 → 1.20.1）
            if (!s->currentVersion.empty() && !containsStr(s->triedVersions, s->currentVersion)) {
                s->triedVersions.push_back(s->currentVersion);
            }
            const std::string nextVer = nextVersionAfter(s->currentVersion);
            if (!nextVer.empty()) {
                addSystem(*s, "用 " + s->currentVersion + " 连不上，自动改用 " + nextVer + " 协议重试…");
                s->fatalDisconnect = false;
                s->reconnectAttempts = 0;
                s->conn = ConnState::Connecting;
                s->statusText = "切换协议版本中…";
                s->wantConnected = true;
                dirty_ = true;
                // 立刻用新版本重连（不改用户选的版本，只影响本次尝试）
                pendingReconnectAfterRestart_ = s->id;
                sendConnect(*s, false);
                return;
            }
            const Bridge::Backend next = nextAutoBackend(*s);
            if (next != Bridge::Backend::Auto) {
                s->autoTried.push_back(bridge_.backendKind());
                addSystem(*s, std::string("用 ") + Bridge::versionOf(bridge_.backendKind()) +
                                  " 连不上，自动尝试 " + Bridge::versionOf(next) + " 后端…");
                s->fatalDisconnect = false;
                s->reconnectAttempts = 0;
                if (switchBackend(next)) {
                    pendingReconnectAfterRestart_ = s->id;
                    s->conn = ConnState::Connecting;
                    s->statusText = "切换后端中…";
                    s->wantConnected = true;
                    dirty_ = true;
                    return;
                }
            }
            // 所有后端都试过了
            s->fatalDisconnect = true;
            s->wantConnected = false;
            s->reconnectPending = false;
            addSystem(*s, "已试过所有后端都连不上这个服务器。");
            addSystem(*s, "检查一下地址和端口，或者确认服务器当前是否在线。");
            return;
        }

        if (!s->reachedPlayingInAttempt && !j.value("retryVersion", true)) {
            s->authCode.clear();
            s->authUrl.clear();
            s->fatalDisconnect = true;
            s->wantConnected = false;
            s->reconnectPending = false;
        }

        return;
    }

    if (ev == "tabcomplete") {
        updateCompletionFromResponse(*s, line);
        dirty_ = true;
        return;
    }

    if (ev == "bye") {
        quit_ = true;
        return;
    }
}

// ─────────────────────────── 聊天输入 ───────────────────────────

void App::submitInput() {
    ServerSession* sp = fgPtr();
    if (!sp) return;
    ServerSession& s = *sp;
    const std::string text = trim(s.input);
    s.input.clear();
    s.cursor = 0;
    s.completion = Completion{};
    s.scroll = 0;
    dirty_ = true;
    if (text.empty()) return;

    if (s.history.empty() || s.history.back() != text) {
        s.history.push_back(text);
        while (s.history.size() > 200) s.history.pop_front();
    }
    s.historyPos = -1;

    // 本地命令用 ! 前缀，/ 开头的一律原样发给服务器（与原版行为一致）
    if (text[0] == '!') {
        handleCommandLine(text.substr(1));
        return;
    }

    // 协议对聊天内容有 256 字符上限，超出会被服务端拒绝或踢出
    constexpr size_t kMaxChatChars = 256;
    auto limitLength = [&](const std::string& str) -> std::string {
        size_t count = 0;
        size_t pos = 0;
        while (pos < str.size() && count < kMaxChatChars) {
            pos = nextUtf8(str, pos);
            ++count;
        }
        if (pos < str.size()) {
            addSystem(s, "内容超过 " + std::to_string(kMaxChatChars) + " 字符，已截断");
            return str.substr(0, pos);
        }
        return str;
    };

    // 移除分节符（§）及其后的格式码，避免触发部分服务端的格式校验
    auto stripFormatCodes = [](const std::string& str) -> std::string {
        std::string out;
        out.reserve(str.size());
        for (size_t i = 0; i < str.size();) {
            if (i + 1 < str.size() && static_cast<unsigned char>(str[i]) == 0xC2 &&
                static_cast<unsigned char>(str[i + 1]) == 0xA7) {
                i += 2;
                if (i < str.size()) i = nextUtf8(str, i);
                continue;
            }
            out += str[i++];
        }
        return out;
    };

    if (text[0] == '/') {
        if (s.conn != ConnState::Playing) {
            if (!s.authCode.empty()) {
                addError(s, "正在等正版授权（代码 " + s.authCode + "），授权完成前不能执行指令");
            } else {
                addError(s, "未进入游戏，无法执行服务器指令");
            }
            return;
        }
        const std::string body = text.substr(1);
        if (body.empty() || body.find_first_of("\r\n") != std::string::npos) {
            addError(s, "指令不能为空或包含换行。");
            return;
        }
        json j;
        j["cmd"] = "command";
        j["session"] = s.id;
        j["text"] = body;   // 协议里的 command 字段不带前导斜杠
        sendJson(j.dump());
        return;
    }

    // 还没进游戏就发聊天，后端会直接报「未连接」，这里提前讲清楚原因
    if (s.conn != ConnState::Playing) {
        if (!s.authCode.empty()) {
            addError(s, "正在等正版授权（代码 " + s.authCode + "，浏览器打开 " + s.authUrl +
                            "），授权完成前不能发言");
        } else {
            addError(s, "还没进入游戏，消息未发送");
        }
        return;
    }

    const std::string body = stripFormatCodes(limitLength(text));
    json j;
    j["cmd"] = "chat";
    j["session"] = s.id;
    j["text"] = body;
    sendJson(j.dump());
}

void App::handleCommandLine(const std::string& body) {
    ServerSession* sp = fgPtr();
    if (!sp) return;
    ServerSession& s = *sp;
    const auto args = splitArgs(body);
    if (args.empty()) return;
    const std::string cmd = toLower(args[0]);

    if (cmd == "quit" || cmd == "exit") { quit_ = true; return; }
    if (cmd == "help" || cmd == "?") { panel_ = Panel::Help; return; }
    if (cmd == "servers" || cmd == "srv") { leaveChat(false); return; }
    if (cmd == "accounts" || cmd == "acc") { enterAccountList(); return; }
    if (cmd == "clear" || cmd == "cls") { s.chat.clear(); return; }
    if (cmd == "export" || cmd == "save") {
#ifdef MISTCRAFT_NO_LOG
        addSystem(s, "此发布版不保存或导出聊天记录。");
#else
        const std::string dir = dataDir();
        std::time_t t = std::time(nullptr);
        std::tm tm{};
        localtime_s(&tm, &t);
        char name[64]{};
        std::strftime(name, sizeof(name), "chat-%Y%m%d-%H%M%S.txt", &tm);
        const std::string full = dir + "\\" + name;
        FILE* fp = nullptr;
        if (_wfopen_s(&fp, utf8ToWide(full).c_str(), L"wb") != 0 || !fp) {
            addError(s, "导出失败，无法写入 " + full);
            return;
        }
        size_t count = 0;
        for (const auto& line : s.chat) {
            const std::string row = "[" + line.time + "] " + line.plain + "\r\n";
            std::fwrite(row.data(), 1, row.size(), fp);
            ++count;
        }
        std::fclose(fp);
        addSystem(s, "已导出 " + std::to_string(count) + " 条记录到 " + full);
#endif
        return;
    }
    if (cmd == "version" || cmd == "ver") {
        if (args.size() >= 2) {
            const std::string v = toLower(args[1]);
            s.version = v;
            addSystem(s, "目标版本设为 " + v + "（下次连接生效）");
        } else {
            addSystem(s, "当前目标版本 " + s.version + "，实际 " + s.actualVersion);
        }
        return;
    }
    if (cmd == "name") {
        if (args.size() >= 2) {
            username_ = args[1];
            s.account = args[1];
            addSystem(s, "用户名设为 " + args[1]);
        } else {
            addSystem(s, "当前用户名 " + username_);
        }
        return;
    }
    if (cmd == "auth") {
        if (args.size() >= 2) {
            const std::string a = toLower(args[1]);
            if (a == "offline") {
                auth_ = "offline";
                s.auth = "offline";
                addSystem(s, "已切换为离线模式");
            } else if (a == "microsoft") {
                auth_ = "microsoft";
                s.auth = "microsoft";
                addSystem(s, "已切换为正版模式（正版账户请在账户界面添加）");
            } else {
                addError(s, "认证方式只能是 offline 或 microsoft");
            }
        } else {
            addSystem(s, "当前认证方式 " + auth_);
        }
        return;
    }
    if (cmd == "connect") {
        if (args.size() >= 2) {
            parseAddress(args[1], s.host, s.port);
            addSystem(s, "连接 " + s.host + ":" + std::to_string(s.port));
            sendConnect(s);
        } else {
            addError(s, "用法 !connect <地址>[:端口]");
        }
        return;
    }
    if (cmd == "disconnect" || cmd == "dc") {
        disconnectSession(s, true);
        return;
    }
    if (cmd == "players" || cmd == "list") {
        panel_ = (panel_ == Panel::PlayerList) ? Panel::None : Panel::PlayerList;
        panelSel_ = 0;
        return;
    }
    if (cmd == "ping") {
        ServerEntry e;
        e.name = s.title;
        e.host = s.host;
        e.port = s.port;
        e.version = s.version;
        pingServer(e);
        addSystem(s, "正在查询服务器信息…");
        return;
    }
    if (cmd == "msg" || cmd == "w" || cmd == "tell") {
        if (args.size() >= 3) {
            std::string rest;
            for (size_t i = 2; i < args.size(); ++i) {
                if (i > 2) rest += " ";
                rest += args[i];
            }
            json j;
            j["cmd"] = "command";
            j["session"] = s.id;
            j["text"] = "msg " + args[1] + " " + rest;
            sendJson(j.dump());
        } else {
            addError(s, "用法 !msg <玩家> <内容>");
        }
        return;
    }
    if (s.conn == ConnState::Playing) {
        addError(s, "未知本地命令 " + cmd + "（服务器指令请直接以 / 开头）");
    } else {
        addError(s, "未知本地命令 " + cmd);
    }
}

// ─────────────────────────── 补全 ───────────────────────────

void App::requestCompletion(bool applyFirst) {
    ServerSession* sp = fgPtr();
    if (!sp) return;
    ServerSession& s = *sp;
    if (s.input.empty()) return;

    if (s.conn != ConnState::Playing) {
        static const std::vector<std::string> localCmds = {
            "!connect", "!disconnect", "!version", "!name", "!auth", "!servers",
            "!accounts", "!players", "!ping", "!msg",
#ifndef MISTCRAFT_NO_LOG
            "!export",
#endif
            "!clear", "!help", "!quit"};
        std::vector<std::string> hit;
        for (const auto& c : localCmds) {
            if (c.rfind(s.input, 0) == 0) hit.push_back(c);
        }
        if (hit.size() == 1 && applyFirst) {
            s.input = hit[0] + " ";
            s.cursor = s.input.size();
        } else if (!hit.empty()) {
            s.completion.active = true;
            s.completion.matches = std::move(hit);
            s.completion.selected = 0;
            s.completion.start = 0;
            s.completion.length = s.input.size();
            s.completion.prefix = s.input;
            s.completion.baseInput = s.input;
        }
        dirty_ = true;
        return;
    }

    const uint32_t id = nextCompleteId_++;
    s.completion.active = false;
    s.completion.matches.clear();
    s.completion.selected = 0;
    s.completion.prefix = s.input;
    s.completion.baseInput = s.input;   // 记下请求时的原文，后续切换候选都基于它
    s.completion.id = id;
    s.completionApplyOnResponse = applyFirst;

    json j;
    j["cmd"] = "tabcomplete";
    j["session"] = s.id;
    j["id"] = id;
    j["text"] = s.input;
    sendJson(j.dump());
}

void App::updateCompletionFromResponse(ServerSession& s, const std::string& jsonLine) {
    json j;
    try {
        j = json::parse(jsonLine);
    } catch (...) {
        return;
    }
    const uint32_t id = j.value("id", 0u);
    // 输入已经变过（或没有在等响应），这个结果是过期的，直接丢掉，
    // 否则会把用户刚粘贴进来的内容又替换掉。
    if (s.completion.id == 0 || id != s.completion.id) return;

    std::vector<std::string> matches;
    if (j.contains("matches") && j["matches"].is_array()) {
        for (const auto& m : j["matches"]) {
            if (m.is_string()) matches.push_back(m.get<std::string>());
            else if (m.is_object()) matches.push_back(m.value("match", ""));
        }
    }
    matches.erase(std::remove(matches.begin(), matches.end(), std::string()), matches.end());
    if (matches.empty()) {
        s.completion.active = false;
        s.completion.id = 0;
        return;
    }

    s.completion.start = j.value("start", 0u);
    s.completion.length = j.value("length", 0u);
    s.completion.matches = matches;
    s.completion.selected = 0;
    s.completion.active = true;

    // 只有「按 Tab 触发」的请求才自动把第一项填进输入框；
    // 输入字符时顺手发的请求只把候选面板打开，不能替用户改输入框，
    // 否则打 "/list" 的过程中会被自动填成 "/help list"。
    if (s.completionApplyOnResponse) {
        s.completionApplyOnResponse = false;
        applyCompletion(s.completion, s.completion.baseInput, 0);
        s.completion.active = true;
        if (matches.size() > 1) {
            s.completion.selected = 1 % static_cast<int>(matches.size());
        }
    }
    dirty_ = true;
}

void App::applyCompletion(Completion& c, const std::string& base, int index) {
    if (c.matches.empty()) return;
    if (index < 0 || index >= static_cast<int>(c.matches.size())) return;
    const std::string& chosen = c.matches[static_cast<size_t>(index)];

    // 连续切换候选时都基于请求补全时的原始输入替换，
    // 否则第二次替换会把上一次的结果再套一层。
    // Brigadier offsets are UTF-16 code units, while the terminal uses UTF-8 bytes.
    auto utf16Offset = [&](size_t target) {
        size_t byte = 0, units = 0;
        while (byte < base.size() && units < target) {
            size_t n = 0;
            const auto cp = utf8_decode(base.data() + byte, base.size() - byte, n);
            if (!n || units + (cp > 0xffff ? 2u : 1u) > target) break;
            units += cp > 0xffff ? 2u : 1u;
            byte += n;
        }
        return byte;
    };
    size_t sPos = utf16Offset(c.start);
    size_t len = utf16Offset(static_cast<size_t>(c.start) + c.length) - sPos;

    // 只有服务端既没给起点也没给长度时，才退回「替换最后一词」
    if (len == 0 && sPos == 0 && !base.empty()) {
        sPos = lastWordStart(base);
        len = base.size() - sPos;
    }
    if (sPos + len > base.size()) {
        sPos = lastWordStart(base);
        len = base.size() - sPos;
    }

    // 斜杠是命令前缀，任何情况下都不能被候选顶掉：
    // 服务端有时返回 start=0 / length=1（想把 "/" 一起替换），
    // 直接照做就会把用户的 "/" 弄没，输入框只剩 "help"。
    if (!base.empty() && base[0] == '/' && sPos == 0) {
        if (len > 0) len -= 1;
        sPos = 1;
    }

    ServerSession* sp = fgPtr();
    if (!sp) return;
    ServerSession& s = *sp;
    s.input = base.substr(0, sPos) + chosen + base.substr(std::min(sPos + len, base.size()));
    s.cursor = sPos + chosen.size();
    // 选中的是完整一项时补个空格，方便接着输入下一个参数
    if (chosen.find(' ') == std::string::npos && s.input.size() == s.cursor) {
        s.input += ' ';
        s.cursor = s.input.size();
    }
    c.selected = index;
    dirty_ = true;
}

// ─────────────────────────── 输入编辑 ───────────────────────────

void App::insertChar(ServerSession& s, wchar_t wc) {
    if (wc < 0x20) return;
    const std::string utf8 = wcharToUtf8(wc);
    if (utf8.empty()) return;
    s.input.insert(s.cursor, utf8);
    s.cursor += utf8.size();
    // 输入一变化，之前请求的补全结果就作废（id 置 0，响应回来会被丢弃）
    s.completion.active = false;
    s.completion.id = 0;
    s.completionApplyOnResponse = false;
    dirty_ = true;

    // 只要是在写命令（/ 或 ! 开头），每次改动都重新请求一次补全：
    // 这样 /gamemode c 只会筛出 creative，参数位置也能补。
    if (!s.input.empty() && (s.input[0] == '/' || s.input[0] == '!')) {
        scheduleCompletion();
    }
}

void App::insertText(ServerSession& s, const std::string& text) {
    if (text.empty()) return;
    // 剪贴板内容先整体规范化，再一次性插入：不能让补全请求在中间插队改写内容
    std::string buf = text;
    for (char& c : buf) {
        if (static_cast<unsigned char>(c) < 0x20 && c != '\t') c = ' ';
        if (c == '\t') c = ' ';
    }
    const int need = MultiByteToWideChar(CP_UTF8, 0, buf.data(), static_cast<int>(buf.size()),
                                         nullptr, 0);
    if (need <= 0) return;
    std::wstring wide(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, buf.data(), static_cast<int>(buf.size()), wide.data(), need);

    std::string out;
    out.reserve(buf.size());
    for (wchar_t wc : wide) {
        if (wc < 0x20) continue;
        const std::string one = wcharToUtf8(wc);
        if (!one.empty()) out += one;
    }
    if (out.empty()) return;

    s.input.insert(s.cursor, out);
    s.cursor += out.size();
    s.completion = Completion{};   // 粘贴后作废任何在途补全
    dirty_ = true;
}

void App::backspace(ServerSession& s) {
    if (s.cursor == 0) return;
    const size_t p = prevUtf8(s.input, s.cursor);
    s.input.erase(p, s.cursor - p);
    s.cursor = p;
    s.completion.active = false;
    s.completion.id = 0;
    s.completionApplyOnResponse = false;
    dirty_ = true;

    // 退格后候选也要重新筛一遍（原版行为）
    if (!s.input.empty() && (s.input[0] == '/' || s.input[0] == '!')) {
        scheduleCompletion();
    }
}

void App::moveCursor(ServerSession& s, int dir) {
    if (dir < 0) s.cursor = prevUtf8(s.input, s.cursor);
    else s.cursor = nextUtf8(s.input, s.cursor);
    dirty_ = true;
}

void App::historyPrev(ServerSession& s) {
    if (s.history.empty()) return;
    if (s.historyPos == -1) {
        s.historyDraft = s.input;
        s.historyPos = static_cast<int>(s.history.size()) - 1;
    } else if (s.historyPos > 0) {
        --s.historyPos;
    } else {
        return;
    }
    s.input = s.history[static_cast<size_t>(s.historyPos)];
    s.cursor = s.input.size();
    dirty_ = true;
}

void App::historyNext(ServerSession& s) {
    if (s.historyPos == -1) return;
    if (s.historyPos + 1 < static_cast<int>(s.history.size())) {
        ++s.historyPos;
        s.input = s.history[static_cast<size_t>(s.historyPos)];
    } else {
        s.historyPos = -1;
        s.input = s.historyDraft;
    }
    s.cursor = s.input.size();
    dirty_ = true;
}

void App::scheduleCompletion() {
    ServerSession* sp = fgPtr();
    if (!sp) return;
    ServerSession& s = *sp;
    if (s.input.empty()) return;
    if (s.input[0] == '!') {
        requestCompletion(false);
        return;
    }
    if (s.input[0] != '/') return;
    if (s.conn != ConnState::Playing) return;
    const auto now = std::chrono::steady_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastCompleteTime_).count();
    if (ms < 120) return;   // 防抖：连续打字时别每毫秒都发请求
    lastCompleteTime_ = now;
    requestCompletion(false);   // 自动请求只开面板，不替用户改输入框
}

// ─────────────────────────── 按键：进入点 ───────────────────────────

void App::onKey(const InputEvent& ev) {
    if (mcpControlled_ && ev.key != Key::Resize) {
        if (ev.key == Key::F12 && mcpActions_.empty()) mcpActions_.push_back(McpAction::Revoke);
        return;
    }
    if (mouseHitsValid_) dirty_ = true;
    mouseHitsValid_ = false;
    if (ev.key != Key::Resize && mouseMenuOpen_) {
        mouseMenuOpen_ = false;
        mouseKeyboard_ = false;
        dirty_ = true;
        if (ev.key == Key::Esc) return;
    }
    // 全局退出
    if (ev.key == Key::CtrlC) {
        quit_ = true;
        return;
    }

    if (ev.key == Key::Resize) {
        width_ = ev.width;
        height_ = ev.height;
        dirty_ = true;
        return;
    }

    // 对话框优先吃掉所有按键
    if (dialog_ != Dialog::None) {
        handleDialogKey(ev);
        return;
    }

    if (screen_ == Screen::ServerList && ev.key == Key::Char && (ev.ch == L'i' || ev.ch == L'I')) {
        enterSettings();
        return;
    }
    if (screen_ == Screen::ServerList && ev.key == Key::Char && (ev.ch == L'm' || ev.ch == L'M')) {
        focus_ = Focus::Left;
        mcpReturn_ = Screen::ServerList;
        screen_ = Screen::McpSettings;
        dirty_ = true;
        return;
    }

    // 焦点在右栏
    if (focus_ == Focus::Right) {
        handleRightBarKey(ev);
        return;
    }

    switch (screen_) {
        case Screen::ServerEdit: onKeyServerEdit(ev); return;
        case Screen::ServerList: onKeyServerList(ev); return;
        case Screen::AccountList: onKeyAccountList(ev); return;
        case Screen::Settings: onKeySettings(ev); return;
        case Screen::McpSettings: onKeyMcpSettings(ev); return;
        case Screen::Chat: onKeyChat(ev); return;
    }
}

void App::handleDialogKey(const InputEvent& ev) {
    if (ev.key == Key::Esc) {
        dialog_ = Dialog::None;
        dialogTargetId_.clear();
        pendingSwitchId_.clear();
        dirty_ = true;
        return;
    }
    if (ev.key != Key::Char) return;
    const wchar_t c = static_cast<wchar_t>(towlower(ev.ch));

    if (dialog_ == Dialog::SaveForm) {
        const std::string next = pendingSwitchId_;
        if (c == L'a') {
            saveServerForm();
            // 保存失败会停在表单页（form_.active 仍为 true），这时不继续切换
            if (form_.active) return;
        } else if (c == L'd') {
            form_.dirty = false;
            cancelServerForm();
        } else {
            return;
        }
        dialog_ = Dialog::None;
        pendingSwitchId_.clear();
        if (!next.empty()) switchToSession(next);
        dirty_ = true;
        return;
    }

    if (dialog_ == Dialog::SwitchTo) {
        const std::string target = dialogTargetId_;
        const std::string curId = fgPtr() ? fgPtr()->id : std::string();
        dialog_ = Dialog::None;
        dialogTargetId_.clear();

        if (c == L'a') {
            // 前台转后台：连接保持，只是不再显示
            fg_ = -1;
            screen_ = Screen::ServerList;
            const int ti = indexOfSession(target);
            if (ti >= 0) setForeground(ti);
        } else if (c == L'd') {
            // 直接关闭前台连接，再把目标切上来
            const int ci = indexOfSession(curId);
            if (ci >= 0) destroySession(ci);
            fg_ = -1;
            const int ti = indexOfSession(target);
            if (ti >= 0) setForeground(ti);
        }
        dirty_ = true;
        return;
    }
}

void App::switchToSession(const std::string& targetId) {
    // 调用者已经确认要切换，这里只把当前前台让开（连接保留在后台）
    if (fg_ >= 0) {
        fg_ = -1;
        screen_ = Screen::ServerList;
    }
    const int ti = indexOfSession(targetId);
    if (ti >= 0) setForeground(ti);
}

void App::activateRightSelection() {
    const auto bg = backgroundSessions();
    if (bg.empty()) return;
    int sel = rightSel_;
    if (sel < 0) sel = 0;
    if (sel >= static_cast<int>(bg.size())) sel = static_cast<int>(bg.size()) - 1;
    const std::string targetId = sessions_[static_cast<size_t>(bg[static_cast<size_t>(sel)])]->id;

    // 正在改服务器信息：先问保存还是舍弃，处理完再切
    if (screen_ == Screen::ServerEdit && form_.dirty) {
        pendingSwitchId_ = targetId;
        dialog_ = Dialog::SaveForm;
        dialogText_ = "服务器信息有未保存的修改：保存 <A> / 舍弃 <D>";
        dirty_ = true;
        return;
    }

    if (fg_ >= 0) {
        dialog_ = Dialog::SwitchTo;
        dialogTargetId_ = targetId;
        dialogText_ = "当前前台还挂着一个服务器：" +
                      std::string(fgPtr() ? fgPtr()->title : "") +
                      "    转移后台 <A>  /  直接关闭 <D>";
        dirty_ = true;
        return;
    }
    switchToSession(targetId);
}

void App::handleRightBarKey(const InputEvent& ev) {
    const auto bg = backgroundSessions();
    if (ev.key == Key::Esc) {
        focus_ = Focus::Left;
        dirty_ = true;
        return;
    }
    if (ev.key == Key::Char && (ev.ch == L'f' || ev.ch == L'F')) {
        focus_ = Focus::Left;
        dirty_ = true;
        return;
    }
    if (ev.key == Key::Up) {
        if (!bg.empty()) {
            rightSel_ = (rightSel_ - 1 + static_cast<int>(bg.size())) % static_cast<int>(bg.size());
            dirty_ = true;
        }
        return;
    }
    if (ev.key == Key::Down) {
        if (!bg.empty()) {
            rightSel_ = (rightSel_ + 1) % static_cast<int>(bg.size());
            dirty_ = true;
        }
        return;
    }
    if (ev.key == Key::Enter) {
        activateRightSelection();
        return;
    }
}

// ─────────────────────────── 按键：服务器列表 ───────────────────────────

void App::onKeyServerList(const InputEvent& ev) {
    switch (ev.key) {
        case Key::Up:
            if (!cfg_.servers.empty()) {
                serverSel_ = (serverSel_ - 1 + static_cast<int>(cfg_.servers.size())) %
                             static_cast<int>(cfg_.servers.size());
                dirty_ = true;
            }
            return;
        case Key::Down:
            if (!cfg_.servers.empty()) {
                serverSel_ = (serverSel_ + 1) % static_cast<int>(cfg_.servers.size());
                dirty_ = true;
            }
            return;
        case Key::Enter:
            connectSelectedServer();
            return;
        case Key::Char: {
            const wchar_t c = static_cast<wchar_t>(towlower(ev.ch));
            if (c == L'a') { openServerEditor(-1); return; }
            if (c == L'e') { openServerEditor(serverSel_); return; }
            if (c == L'd') { deleteSelectedServer(); return; }
            if (c == L'c') { enterAccountList(); return; }
            if (c == L'q') { quit_ = true; return; }
            if (c == L'r') { refreshAllServerStatus(); return; }   // 刷新所有服务器状态
            if (c == L'f') { focus_ = Focus::Right; rightSel_ = 0; dirty_ = true; return; }
            return;
        }
        default:
            return;
    }
}

// ─────────────────────────── 按键：设置 ───────────────────────────

void App::onKeySettings(const InputEvent& ev) {
    constexpr int kItems = 4; // MCP / NF字体 / 聊天页滚动行数 / 版本号

    if (settingsEditing_) {
        switch (ev.key) {
            case Key::Esc:
                settingsEditing_ = false;
                settingsEdit_.clear();
                dirty_ = true;
                return;
            case Key::Backspace:
                settingsEdit_.clear();
                dirty_ = true;
                return;
            case Key::Enter: {
                if (!settingsEdit_.empty()) {
                    int v = settingsEdit_[0] - '0';
                    if (v < 1) v = 1;
                    if (v > 8) v = 8;
                    cfg_.scrollStep = v;
                    saveCfg();
                }
                settingsEditing_ = false;
                settingsEdit_.clear();
                dirty_ = true;
                return;
            }
            case Key::Char:
                // 单数字输入：只接受 1~8，最高就是 8；再输入会替换当前数字。
                if (ev.ch >= L'1' && ev.ch <= L'8') {
                    settingsEdit_.assign(1, static_cast<char>('0' + (ev.ch - L'0')));
                    dirty_ = true;
                }
                return;
            default:
                return;
        }
    }

    auto activate = [&]() {
        if (settingsSel_ == 0) {
            mcpReturn_ = Screen::Settings;
            screen_ = Screen::McpSettings;
            focus_ = Focus::Left;
            dirty_ = true;
        } else if (settingsSel_ == 1) {
            cfg_.nfFont = !cfg_.nfFont;
            saveCfg();
            dirty_ = true;
        } else if (settingsSel_ == 2) {
            settingsEditing_ = true;
            settingsEdit_.clear();
            dirty_ = true;
        }
        // 3 = 版本号（只显示，Enter/Space 无操作）
    };
    switch (ev.key) {
        case Key::Esc:
            settingsEditing_ = false;
            settingsEdit_.clear();
            enterServerList();
            return;
        case Key::Up:
            settingsSel_ = (settingsSel_ + kItems - 1) % kItems;
            dirty_ = true;
            return;
        case Key::Down:
            settingsSel_ = (settingsSel_ + 1) % kItems;
            dirty_ = true;
            return;
        case Key::Enter:
            activate();
            return;
        case Key::Char:
            if (ev.ch == L' ') activate();
            return;
        default:
            return;
    }
}

// ─────────────────────────── 按键：服务器表单 ───────────────────────────

void App::onKeyServerEdit(const InputEvent& ev) {
    switch (ev.key) {
        case Key::Esc:
            requestLeaveForm();
            return;
        case Key::F6:
            requestLeaveForm();
            return;
        case Key::Enter:
            saveServerForm();
            return;
        case Key::Tab:
        case Key::Down:
            form_.focus = (form_.focus + 1) % 4;
            dirty_ = true;
            return;
        case Key::BackTab:
        case Key::Up:
            form_.focus = (form_.focus + 3) % 4;
            dirty_ = true;
            return;
        case Key::Left:
            if (form_.focus == 3) adjustFormVersion(-1);
            return;
        case Key::Right:
            if (form_.focus == 3) adjustFormVersion(1);
            return;
        case Key::CtrlV: {
            const std::string clip = getClipboardText();
            std::string* target = nullptr;
            switch (form_.focus) {
                case 0: target = &form_.name; break;
                case 1: target = &form_.host; break;
                case 2: target = &form_.port; break;
                default: break;
            }
            if (target) {
                const std::string t = trim(clip);
                if (!t.empty()) {
                    *target += t;
                    form_.dirty = true;
                    dirty_ = true;
                }
            }
            return;
        }
        case Key::Char: {
            const wchar_t c = towlower(ev.ch);
            // 表单要能输入字母，所以只有焦点不在文本字段（版本行）时 F 才切右栏
            if (c == L'f' && form_.focus == 3) {
                focus_ = Focus::Right;
                rightSel_ = 0;
                dirty_ = true;
                return;
            }
            const std::string ch = wcharToUtf8(ev.ch);
            if (ch.empty()) return;
            switch (form_.focus) {
                case 0: form_.name += ch; break;
                case 1: form_.host += ch; break;
                case 2:
                    if (ev.ch >= L'0' && ev.ch <= L'9') form_.port += ch;
                    break;
                default: break;
            }
            form_.dirty = true;
            dirty_ = true;
            return;
        }
        case Key::Backspace: {
            std::string* target = nullptr;
            switch (form_.focus) {
                case 0: target = &form_.name; break;
                case 1: target = &form_.host; break;
                case 2: target = &form_.port; break;
                default: break;
            }
            if (target && !target->empty()) {
                target->erase(prevUtf8(*target,target->size()));
                form_.dirty = true;
                dirty_ = true;
            }
            return;
        }
        default:
            return;
    }
}

// ─────────────────────────── 按键：账户列表 ───────────────────────────

void App::onKeyAccountList(const InputEvent& ev) {
    // 正在录入新账户（离线用户名或正版邮箱）
    if (accountAdding_) {
        switch (ev.key) {
            case Key::Esc:
                accountAdding_ = false;
                accountAddingMs_ = false;
                addBuffer_.clear();
                dirty_ = true;
                return;
            case Key::Tab:
                // 录入时按 Tab 在「离线 / 正版」之间切换
                accountAddingMs_ = !accountAddingMs_;
                addTypeLabel_ = accountAddingMs_ ? "正版（要填微软账户邮箱）" : "离线（自定玩家名）";
                dirty_ = true;
                return;
            case Key::CtrlV:
                addBuffer_ += trim(getClipboardText());
                dirty_ = true;
                return;
            case Key::Enter:
                commitAddAccount();
                return;
            case Key::Char: {
                const std::string ch = wcharToUtf8(ev.ch);
                if (!ch.empty()) {
                    addBuffer_ += ch;
                    dirty_ = true;
                }
                return;
            }
            case Key::Backspace:
                if (!addBuffer_.empty()) {
                    addBuffer_.erase(prevUtf8(addBuffer_,addBuffer_.size()));
                    dirty_ = true;
                }
                return;
            default:
                return;
        }
    }

    switch (ev.key) {
        case Key::Up:
            if (!cfg_.accounts.empty()) {
                accountSel_ = (accountSel_ - 1 + static_cast<int>(cfg_.accounts.size())) %
                              static_cast<int>(cfg_.accounts.size());
                dirty_ = true;
            }
            return;
        case Key::Down:
            if (!cfg_.accounts.empty()) {
                accountSel_ = (accountSel_ + 1) % static_cast<int>(cfg_.accounts.size());
                dirty_ = true;
            }
            return;
        case Key::Enter:
            applySelectedAccount();
            return;
        case Key::Esc:
            enterServerList();
            return;
        case Key::Char: {
            const wchar_t c = static_cast<wchar_t>(towlower(ev.ch));
            if (c == L'a') { beginAddAccount(false); return; }
            if (c == L'm') { beginAddAccount(true); return; }
            if (c == L'e') { editSelectedAccount(); return; }
            if (c == L'd') { deleteSelectedAccount(); return; }
            if (c == L'c' || c == L'r') { enterServerList(); return; }
            if (c == L'q') { quit_ = true; return; }
            if (c == L'f') { focus_ = Focus::Right; rightSel_ = 0; dirty_ = true; return; }
            return;
        }
        default:
            return;
    }
}

// ─────────────────────────── 按键：聊天 ───────────────────────────

void App::onKeyChat(const InputEvent& ev) {
    ServerSession* sp = fgPtr();
    if (!sp) {
        enterServerList();
        return;
    }
    if (sp->inputFocused) {
        onKeyChatInput(ev);
        return;
    }
    ServerSession& s = *sp;

    // 服务端容器打开时是模态面板：只处理选择 / 左右键点击 / 关闭，
    // 避免 Q、P 等单键聊天快捷键误触。
    if (panel_ == Panel::Container && s.container.open) {
        switch (ev.key) {
            case Key::Up: containerMoveSelection(0, -1); return;
            case Key::Down: containerMoveSelection(0, 1); return;
            case Key::Left: containerMoveSelection(-1, 0); return;
            case Key::Right: containerMoveSelection(1, 0); return;
            case Key::Enter: containerClick(s.container.selected, 0); return;
            case Key::PageUp: containerScrollDetail(-4); return;
            case Key::PageDown: containerScrollDetail(4); return;
            case Key::Tab:
                s.inputFocused = true;
                dirty_ = true;
                return;
            case Key::Esc:
                containerClose();
                return;
            case Key::Char: {
                const wchar_t c = static_cast<wchar_t>(towlower(ev.ch));
                if (c == L'x') { containerClick(s.container.selected, 1); return; }
                if (c == L't') { s.inputFocused = true; dirty_ = true; return; }
                return;
            }
            default:
                return;
        }
    }

    // 失焦时 Tab 打开/关闭完整 TAB 列表（输入框聚焦时的 Tab 仍是补全）。
    if (ev.key == Key::Tab) {
        showPlayers_ = false;
        panel_ = (panel_ == Panel::TabList) ? Panel::None : Panel::TabList;
        panelSel_ = 0;
        dirty_ = true;
        return;
    }

    // 新叠加面板：支持上下键滚动，Esc 关闭。
    if (panel_ == Panel::TabList || panel_ == Panel::Scoreboard) {
        const int page = std::max(1, height_ - 6);
        switch (ev.key) {
            case Key::Up: panelSel_ = std::max(0, panelSel_ - 1); dirty_ = true; return;
            case Key::Down: panelSel_ += 1; dirty_ = true; return;
            case Key::PageUp: panelSel_ = std::max(0, panelSel_ - page); dirty_ = true; return;
            case Key::PageDown: panelSel_ += page; dirty_ = true; return;
            case Key::Esc: panel_ = Panel::None; panelSel_ = 0; dirty_ = true; return;
            default: break;
        }
    }

    // 焦点不在输入框：单键快捷键生效
    if (panel_ != Panel::None && panel_ != Panel::TabList &&
        panel_ != Panel::Scoreboard) {
        switch (ev.key) {
            case Key::Up: movePanelSelImpl(-1); return;
            case Key::Down: movePanelSelImpl(1); return;
            case Key::Enter: confirmPanelSelectionImpl(); return;
            case Key::Esc: panel_ = Panel::None; dirty_ = true; return;
            default: break;
        }
    }

    switch (ev.key) {
        case Key::Enter:
            s.inputFocused = true;
            dirty_ = true;
            return;
        case Key::Up:
            s.scroll += 1;
            dirty_ = true;
            return;
        case Key::Down:
            if (s.scroll > 0) { --s.scroll; dirty_ = true; }
            return;
        case Key::PageUp:
            s.scroll += std::max(1, height_ - 6);
            dirty_ = true;
            return;
        case Key::PageDown:
            s.scroll = std::max(0, s.scroll - std::max(1, height_ - 6));
            dirty_ = true;
            return;
        case Key::Delete:
            if (s.cursor < s.input.size()) {
                const size_t n = nextUtf8(s.input, s.cursor);
                s.input.erase(s.cursor, n - s.cursor);
                dirty_ = true;
            }
            return;
        case Key::CtrlV:
            s.inputFocused = true;
            insertText(s, getClipboardText());
            return;
        case Key::Char: {
            const wchar_t c = static_cast<wchar_t>(towlower(ev.ch));
            if (c == L'q' || c == L'r') { leaveChat(true); return; }  // 退出服务器（断开）
            if (c == L'p') { leaveChat(false); return; }              // 挂到后台，回服务器列表
            if (c == L'c') { enterAccountList(); return; }
            if (c == L'f') { focus_ = Focus::Right; rightSel_ = 0; dirty_ = true; return; }
            if (c == L'k') {
                // 玩家侧栏（右侧那一条）
                panel_ = Panel::None;
                showPlayers_ = !showPlayers_;
                dirty_ = true;
                return;
            }
            if (c == L'l') {
                // 完整玩家列表（整块面板）
                showPlayers_ = false;
                panel_ = (panel_ == Panel::PlayerList) ? Panel::None : Panel::PlayerList;
                panelSel_ = 0;
                dirty_ = true;
                return;
            }
            if (c == L's') {
                showPlayers_ = false;
                panel_ = (panel_ == Panel::Scoreboard) ? Panel::None : Panel::Scoreboard;
                panelSel_ = 0;
                dirty_ = true;
                return;
            }
            if (c == L'b') {
                // BossBar 固定在聊天页最上方，打开时不离开聊天页面。
                showBossbars_ = !showBossbars_;
                dirty_ = true;
                return;
            }
            if (c == L'h') {
                showPlayers_ = false;
                panel_ = (panel_ == Panel::Help) ? Panel::None : Panel::Help;
                dirty_ = true;
                return;
            }
            return;
        }
        case Key::Esc:
            s.inputFocused = true;
            dirty_ = true;
            return;
        default:
            return;
    }
}

void App::onKeyChatInput(const InputEvent& ev) {
    ServerSession* sp = fgPtr();
    if (!sp) return;
    ServerSession& s = *sp;

    switch (ev.key) {
        case Key::Esc:
            // Esc 只负责「脱离输入框焦点」；玩家侧栏不归它管（那是 K 键的事），
            // 否则「退出侧栏」和「脱离输入框」会互相打架。
            if (s.container.open) {
                s.completion = Completion{};
                s.completionApplyOnResponse = false;
                s.inputFocused = false;
                if (panel_ != Panel::Container) panel_ = Panel::Container;
                dirty_ = true;
                return;
            }
            if (panel_ != Panel::None) { panel_ = Panel::None; dirty_ = true; return; }
            s.completion = Completion{};
            s.completionApplyOnResponse = false;
            s.inputFocused = false;
            dirty_ = true;
            return;

        case Key::Enter:
            // 补全在 Tab / ↑↓ 时就已经填进输入框了，这里不再重复采用，
            // 直接发送输入框里的内容。
            submitInput();
            return;

        case Key::Tab: {
            // 有候选：填入当前选中项，然后选中项轮巡到下一个
            if (s.completion.active && !s.completion.matches.empty()) {
                const int n = static_cast<int>(s.completion.matches.size());
                applyCompletion(s.completion, s.completion.baseInput, s.completion.selected);
                s.completion.active = true;
                s.completion.selected = (s.completion.selected + 1) % n;
                s.completion.id = 0;   // 不再接受这个请求的重复响应
                dirty_ = true;
                return;
            }
            // 没有候选：请一次补全，响应回来把第一项填进去。
            // 已经有在途请求（输入时顺手发的）时不再重复发，把它升级成「响应即填入」。
            if (s.completion.id != 0) {
                s.completionApplyOnResponse = true;
                return;
            }
            requestCompletion(true);
            return;
        }

        case Key::BackTab: {
            if (s.completion.active && !s.completion.matches.empty()) {
                const int n = static_cast<int>(s.completion.matches.size());
                s.completion.selected = (s.completion.selected - 1 + n) % n;
                applyCompletion(s.completion, s.completion.baseInput, s.completion.selected);
                s.completion.active = true;
                s.completion.id = 0;
                dirty_ = true;
                return;
            }
            showPlayers_ = !showPlayers_;
            dirty_ = true;
            return;
        }

        case Key::Up:
            if (s.completion.active && !s.completion.matches.empty()) {
                const int n = static_cast<int>(s.completion.matches.size());
                s.completion.selected = (s.completion.selected - 1 + n) % n;
                applyCompletion(s.completion, s.completion.baseInput, s.completion.selected);
                s.completion.active = true;
                s.completion.id = 0;
                dirty_ = true;
                return;
            }
            // 焦点在输入框时，↑↓ 只翻历史，不滚动聊天（滚动留给失焦后和滚轮）
            historyPrev(s);
            return;

        case Key::Down:
            if (s.completion.active && !s.completion.matches.empty()) {
                const int n = static_cast<int>(s.completion.matches.size());
                s.completion.selected = (s.completion.selected + 1) % n;
                applyCompletion(s.completion, s.completion.baseInput, s.completion.selected);
                s.completion.active = true;
                s.completion.id = 0;
                dirty_ = true;
                return;
            }
            historyNext(s);
            return;

        case Key::Char:
            if (ev.ch == 0x20) {
                // 空格是普通字符：不触发补全请求，也不采用候选
                s.completion.active = false;
                s.completion.id = 0;
            }
            insertChar(s, ev.ch);
            return;

        case Key::CtrlV:
            insertText(s, getClipboardText());
            return;

        case Key::Backspace:
            backspace(s);
            return;

        case Key::Delete: {
            if (s.cursor >= s.input.size()) return;
            const size_t n = nextUtf8(s.input, s.cursor);
            s.input.erase(s.cursor, n - s.cursor);
            s.completion.active = false;
            s.completion.id = 0;
            dirty_ = true;
            return;
        }

        case Key::Left:
            if (s.completion.active) { s.completion.active = false; s.completion.id = 0; }
            moveCursor(s, -1);
            return;

        case Key::Right:
            if (s.completion.active) { s.completion.active = false; s.completion.id = 0; }
            moveCursor(s, 1);
            return;

        case Key::Home:
        case Key::CtrlA:
            s.cursor = 0;
            dirty_ = true;
            return;

        case Key::End:
        case Key::CtrlE:
            s.cursor = s.input.size();
            dirty_ = true;
            return;

        case Key::CtrlU:
            s.input.clear();
            s.cursor = 0;
            s.completion = Completion{};
            dirty_ = true;
            return;

        case Key::CtrlW: {
            size_t i = s.cursor;
            while (i > 0 && s.input[prevUtf8(s.input, i)] == ' ') i = prevUtf8(s.input, i);
            while (i > 0 && s.input[prevUtf8(s.input, i)] != ' ') i = prevUtf8(s.input, i);
            s.input.erase(i, s.cursor - i);
            s.cursor = i;
            s.completion = Completion{};
            dirty_ = true;
            return;
        }

        case Key::CtrlD:
            if (s.input.empty()) quit_ = true;
            return;

        case Key::CtrlL:
            dirty_ = true;
            return;

        case Key::PageUp:
            s.scroll += std::max(1, height_ - 6);
            dirty_ = true;
            return;

        case Key::PageDown:
            s.scroll = std::max(0, s.scroll - std::max(1, height_ - 6));
            dirty_ = true;
            return;

        default:
            return;
    }
}

// ─────────────────────────── 面板导航 ───────────────────────────

void App::movePanelSelImpl(int delta) {
    if (panel_ == Panel::PlayerList) {
        const int n = static_cast<int>(players().size());
        if (n <= 0) return;
        panelSel_ = (panelSel_ + delta) % n;
        if (panelSel_ < 0) panelSel_ += n;
        dirty_ = true;
    }
}

void App::confirmPanelSelectionImpl() {
    if (panel_ == Panel::PlayerList && panelSel_ >= 0 &&
        panelSel_ < static_cast<int>(players().size())) {
        const PlayerEntry& p = players()[static_cast<size_t>(panelSel_)];
        panel_ = Panel::None;
        if (!p.self) {
            ServerSession* s = fgPtr();
            if (s) {
                s->input = "/msg " + p.name + " ";
                s->cursor = s->input.size();
                s->inputFocused = true;
            }
        }
        dirty_ = true;
    }
}

// ─────────────────────────── 鼠标 ───────────────────────────

void App::onMouse(const InputEvent& ev) {
    if (mcpControlled_) return;
    if (!ev.isMouse || !mouseHitsValid_ || (!ev.leftUp && !ev.rightUp && !ev.wheel)) return;
    const auto it = std::find_if(mouseHits_.rbegin(), mouseHits_.rend(), [&](const MouseHit& h) {
        return h.contains(ev.mouseX, ev.mouseY);
    });
    const bool hit = it != mouseHits_.rend();
    const MouseHit h = hit ? *it : MouseHit{};
    auto keyboard = [&](InputEvent key) { onKey(key); };
    auto press = [&](Key key) { InputEvent k{}; k.key=key; keyboard(k); };
    auto scroll = [&](ServerSession& s, int delta) {
        s.scroll = std::clamp(s.scroll + delta, 0, static_cast<int>(s.chat.size()));
    };
    if (ev.wheel) {
        if (mouseMenuOpen_ || dialog_ != Dialog::None) return;
        const int leftW = splitLeftWidth(width_);
        if (ev.mouseX >= leftW && width_ - leftW >= 12) {
            focus_=Focus::Right;
            press(ev.wheel>0 ? Key::Up : Key::Down);
        } else {
            focus_=Focus::Left;
            if (screen_ == Screen::Chat && panel_ == Panel::Container &&
                fgPtr() && fgPtr()->container.open) {
                containerScrollDetail(ev.wheel > 0 ? -1 : 1);
            } else if (screen_ == Screen::Chat && panel_ != Panel::PlayerList) {
                if (auto* s=fgPtr()) scroll(*s, ev.wheel * std::max(1,cfg_.scrollStep));
            } else press(ev.wheel>0 ? Key::Up : Key::Down);
        }
        dirty_=true; mouseHitsValid_=false;
        return;
    }
    if (!hit) {
        if (mouseMenuOpen_ && ev.leftUp) {
            mouseMenuOpen_=false; mouseKeyboard_=false; dirty_=true; mouseHitsValid_=false;
        }
        return;
    }
    if (ev.rightUp && h.action!=MouseAction::EditInput && h.action!=MouseAction::FormField &&
        h.action!=MouseAction::ChatLine && h.action!=MouseAction::ContainerSlot) return;
    mouseHitsValid_=false;
    dirty_=true;
    switch (h.action) {
        case MouseAction::Key: {
            const bool typing = mouseKeyboard_;
            mouseMenuOpen_ = false;
            mouseKeyboard_ = false;
            keyboard(h.key);
            if (typing) { mouseKeyboard_ = true; mouseMenuOpen_ = true; }
            break;
        }
        case MouseAction::Menu:
            mouseMenuOpen_=!mouseMenuOpen_; mouseKeyboard_=false; mouseMenuPage_=0; break;
        case MouseAction::MenuPage: mouseMenuPage_+=h.value; break;
        case MouseAction::Keyboard: mouseKeyboard_=!mouseKeyboard_; mouseMenuPage_=0; break;
        case MouseAction::LocalCommand:
            mouseMenuOpen_=false;
            if (h.value == 0) handleCommandLine("ping");
            if (h.value == 1) handleCommandLine("export");
            if (h.value == 2) handleCommandLine("clear");
            break;
        case MouseAction::LeftFocus: focus_=Focus::Left; break;
        case MouseAction::Server:
            focus_=Focus::Left;
            if (serverSel_==h.value) connectSelectedServer(); else serverSel_=h.value;
            break;
        case MouseAction::Account:
            focus_=Focus::Left;
            if (accountSel_==h.value) applySelectedAccount(); else accountSel_=h.value;
            break;
        case MouseAction::FormField:
            focus_=Focus::Left; form_.focus=h.value;
            if (ev.rightUp && h.value != 3) press(Key::CtrlV);
            break;
        case MouseAction::EditInput:
            focus_=Focus::Left;
            if (auto* s=fgPtr(); screen_==Screen::Chat && s) {
                panel_ = s->container.open ? Panel::Container : Panel::None;
                s->inputFocused=true;
                if (!ev.rightUp) {
                    size_t at=static_cast<size_t>(h.value);
                    int cols=ev.mouseX-h.x;
                    while (at<s->input.size() && cols>0) {
                        size_t n=0;
                        auto cp=utf8_decode(s->input.data()+at,s->input.size()-at,n);
                        if (!n || cp_width(cp)>cols) break;
                        cols-=cp_width(cp); at+=n;
                    }
                    s->cursor=at;
                    s->completion=Completion{};
                    s->completionApplyOnResponse=false;
                }
            }
            if (ev.rightUp) press(Key::CtrlV);
            break;
        case MouseAction::ContainerSlot:
            focus_ = Focus::Left;
            if (auto* s = fgPtr(); screen_ == Screen::Chat && s && s->container.open) {
                panel_ = Panel::Container;
                s->inputFocused = false;
                containerClick(h.value, ev.rightUp ? 1 : 0);
            }
            break;
        case MouseAction::Player:
            focus_=Focus::Left;
            if (h.value>=0 && h.value<static_cast<int>(players().size())) {
                auto* s=fgPtr(); const auto& p=players()[static_cast<size_t>(h.value)];
                if (s && !p.self) {
                    panel_=Panel::None; s->input="/msg "+p.name+" "; s->cursor=s->input.size();
                    s->inputFocused=true; s->completion=Completion{}; s->completionApplyOnResponse=false;
                }
            }
            break;
        case MouseAction::Completion:
            if (auto* s=fgPtr(); s && s->completion.active) {
                focus_=Focus::Left;
                applyCompletion(s->completion,s->completion.baseInput,h.value);
                s->completion.active=true; s->completion.selected=h.value;
                s->completion.id=0; s->completionApplyOnResponse=false;
            }
            break;
        case MouseAction::Background:
            if (h.value<0) { focus_=Focus::Right; break; }
            if (focus_==Focus::Right && rightSel_==h.value) activateRightSelection();
            else { focus_=Focus::Right; rightSel_=h.value; }
            break;
        case MouseAction::ChatLine:
            if (auto* s=fgPtr(); s && h.value>=0 && h.value<static_cast<int>(s->chat.size())) {
                const auto& line=s->chat[static_cast<size_t>(h.value)];
                const auto& text=ev.rightUp && !line.rawJson.empty() ? line.rawJson : line.plain;
                if (setClipboardText(text)) addSystem(*s,ev.rightUp ? "已复制原始消息到剪贴板" : "已复制文本到剪贴板");
                else addError(*s,"复制失败");
            }
            break;
    }
}

// ─────────────────────────── 定时任务 ───────────────────────────

void App::tick() {
    const auto now = std::chrono::steady_clock::now();

    // 时钟每秒都要重画
    static std::string lastClock;
    const std::string clock = nowClock();
    if (clock != lastClock) {
        lastClock = clock;
        dirty_ = true;
    }

    // 启动后第一次把服务器状态刷一遍
    if (statusRefreshWanted_) {
        statusRefreshWanted_ = false;
        refreshAllServerStatus();
    }

    for (auto& sp : sessions_) {
        ServerSession& s = *sp;

        // 连接卡死兜底：connecting/login 超过 35 秒还没进游戏，就当成失败。
        //
        // 版本不匹配时后端往往不报错 —— 包全解析失败（"failed to fill whole buffer"）
        // 只写进 stderr，前端一个 error 事件都收不到，界面就永远停在「正在连接」。
        // 超时后走和「连接失败」一样的降级逻辑：换下一个后端再试。
        if ((s.conn == ConnState::Connecting || s.conn == ConnState::Login) &&
            s.wantConnected && s.authCode.empty() && s.connectStartedMs != 0 && !s.reachedPlayingInAttempt) {
            const uint64_t nowMs2 = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            // 超时阈值：握手+认证+配置全流程。之前 35 秒，实测网络差一点的机器
            // （认证完成后服务器还在推区块/注册表）会被误判成版本不匹配，
            // 然后被自动降级去试更老的版本，越试越错。放到 60 秒。
            constexpr uint64_t kConnectTimeoutMs = 60000;
            if (nowMs2 > s.connectStartedMs && nowMs2 - s.connectStartedMs > kConnectTimeoutMs) {
                s.connectStartedMs = 0;
                addSystem(s, "连接超时（60 秒没进游戏），可能是版本不匹配。");
                addError(s, "连接超时");
                if (s.version != "auto") {
                    disconnectSession(s, false);
                    s.fatalDisconnect = true;
                    continue;
                }
                // 和「连接失败」一样：先记下这个版本，再按 26.3 → 1.21.11 → 1.20.1 降级
                if (!s.currentVersion.empty() && !containsStr(s.triedVersions, s.currentVersion)) {
                    s.triedVersions.push_back(s.currentVersion);
                }
                const std::string nextVer = nextVersionAfter(s.currentVersion);
                if (!nextVer.empty()) {
                    addSystem(s, "自动改用 " + nextVer + " 协议重试…");
                    s.fatalDisconnect = false;
                    s.reconnectAttempts = 0;
                    s.conn = ConnState::Connecting;
                    s.statusText = "切换协议版本中…";
                    s.wantConnected = true;
                    dirty_ = true;
                    pendingReconnectAfterRestart_ = s.id;
                    sendConnect(s, false);
                    continue;
                }
                const Bridge::Backend next = nextAutoBackend(s);
                if (next != Bridge::Backend::Auto) {
                    s.autoTried.push_back(bridge_.backendKind());
                    addSystem(s, std::string("自动改用 ") + Bridge::versionOf(next) + " 后端重试…");
                    s.fatalDisconnect = false;
                    s.reconnectAttempts = 0;
                    if (switchBackend(next)) {
                        pendingReconnectAfterRestart_ = s.id;
                        s.conn = ConnState::Connecting;
                        s.statusText = "切换后端中…";
                        s.wantConnected = true;
                        dirty_ = true;
                        continue;
                    }
                }
                s.fatalDisconnect = true;
                s.wantConnected = false;
                s.reconnectPending = false;
                addSystem(s, "已试过所有后端都连不上这个服务器。");
                dirty_ = true;
            }
        }

        // action bar 5 秒后淡出
        if (!s.actionBar.empty()) {
            const uint64_t t = static_cast<uint64_t>(std::time(nullptr));
            if (t - s.lastActionBarTs > 5) {
                s.actionBar.clear();
                dirty_ = true;
            }
        }

        // 前台会话定期查询延迟（30 秒）
        if (&s == fgPtr() && s.conn == ConnState::Playing) {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::seconds>(now - s.lastPing).count();
            if (s.lastPing.time_since_epoch().count() == 0 || elapsed >= 30) {
                s.lastPing = now;
                json j;
                j["cmd"] = "ping";
                j["session"] = "main";
                j["key"] = serverKey(s.host, s.port);
                j["host"] = s.host;
                j["port"] = s.port;
                j["version"] = s.version;
                sendJson(j.dump());
            }
        }

        // 断线自动重连（最多 3 次）
        if (s.reconnectPending && now >= s.reconnectAt) {
            s.reconnectPending = false;
            if (s.wantConnected && s.reconnectAttempts < 3) {
                ++s.reconnectAttempts;
                addSystem(s, "自动重连（第 " + std::to_string(s.reconnectAttempts) + "/3 次）");
                sendConnect(s, false);
            } else if (s.reconnectAttempts >= 3) {
                addError(s, "多次重连失败，已停止尝试");
                s.reconnectAttempts = 0;
                s.wantConnected = false;
            }
        }
    }
}

void App::saveCfg() {
    saveConfig(cfg_);
}

void App::noteBackendDown() {
#ifdef MISTCRAFT_NO_LOG
    loginState_ = "协议后端进程已退出，请重新启动客户端。";
#else
    loginState_ = "协议后端进程已退出，详见 bridge.log";
#endif
    for (auto& sp : sessions_) {
        ServerSession& s = *sp;
        s.conn = ConnState::Disconnected;
        s.statusText = "后端已退出";
        s.wantConnected = false;
        s.reconnectPending = false;
        addError(s, loginState_);
    }
    dirty_ = true;
}

// ─────────────────────────── 访问器 ───────────────────────────

const std::deque<ChatLine>& App::chat() const {
    static const std::deque<ChatLine> empty;
    const ServerSession* s = fgPtr();
    return s ? s->chat : empty;
}

const std::vector<PlayerEntry>& App::players() const {
    static const std::vector<PlayerEntry> empty;
    const ServerSession* s = fgPtr();
    return s ? s->players : empty;
}

const ContainerState& App::container() const {
    static const ContainerState empty;
    const ServerSession* s = fgPtr();
    return s ? s->container : empty;
}

const std::string& App::tabHeaderAnsi() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->tabHeaderAnsi : empty;
}

const std::string& App::tabFooterAnsi() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->tabFooterAnsi : empty;
}

const ScoreboardState& App::scoreboard() const {
    static const ScoreboardState empty;
    const ServerSession* s = fgPtr();
    return s ? s->scoreboard : empty;
}

const std::vector<BossBarEntry>& App::bossbars() const {
    static const std::vector<BossBarEntry> empty;
    const ServerSession* s = fgPtr();
    return s ? s->bossbars : empty;
}

const std::string& App::input() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->input : empty;
}

size_t App::cursor() const {
    const ServerSession* s = fgPtr();
    return s ? s->cursor : 0;
}

int App::scrollOffset() const {
    const ServerSession* s = fgPtr();
    return s ? s->scroll : 0;
}

const Completion& App::completion() const {
    static const Completion empty;
    const ServerSession* s = fgPtr();
    return s ? s->completion : empty;
}

bool App::inputFocused() const {
    const ServerSession* s = fgPtr();
    return s ? s->inputFocused : false;
}

ConnState App::connState() const {
    const ServerSession* s = fgPtr();
    return s ? s->conn : ConnState::Idle;
}

const std::string& App::statusText() const {
    static const std::string idle = "就绪";
    const ServerSession* s = fgPtr();
    return s ? s->statusText : idle;
}

const std::string& App::authCode() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->authCode : empty;
}

const std::string& App::serverName() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->title : empty;
}

const std::string& App::version() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->version : empty;
}

const std::string& App::username() const { return username_; }

const std::string& App::authMode() const { return auth_; }

int App::health() const {
    const ServerSession* s = fgPtr();
    return s ? s->health : 20;
}

int App::food() const {
    const ServerSession* s = fgPtr();
    return s ? s->food : 20;
}

int App::latency() const {
    const ServerSession* s = fgPtr();
    return s ? s->latency : -1;
}

double App::px() const { const ServerSession* s = fgPtr(); return s ? s->pos[0] : 0; }
double App::py() const { const ServerSession* s = fgPtr(); return s ? s->pos[1] : 0; }
double App::pz() const { const ServerSession* s = fgPtr(); return s ? s->pos[2] : 0; }

const std::string& App::actionBar() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->actionBar : empty;
}

const std::string& App::gameMode() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->gameMode : empty;
}

const std::string& App::dimension() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->dimension : empty;
}

int App::xpLevel() const { const ServerSession* s = fgPtr(); return s ? s->xpLevel : 0; }
int App::xpPoints() const { const ServerSession* s = fgPtr(); return s ? s->xpPoints : 0; }
double App::xpProgress() const { const ServerSession* s = fgPtr(); return s ? s->xpProgress : 0; }
double App::serverTps() const { const ServerSession* s = fgPtr(); return s ? s->serverTps : -1; }
double App::serverMspt() const { const ServerSession* s = fgPtr(); return s ? s->serverMspt : -1; }

const std::string& App::serverBrand() const {
    static const std::string empty;
    const ServerSession* s = fgPtr();
    return s ? s->serverBrand : empty;
}

}  // namespace mist