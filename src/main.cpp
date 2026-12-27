// Mistcraft Client —— 入口与主循环
//
// 主循环很朴素：读输入 → 读后端事件 → 渲染。
// 后端如果意外退出，会给出明确提示而不是静默卡死。
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <chrono>
#include <string>

#include "app.hpp"
#include "bridge.hpp"
#include "log.hpp"
#include "mcp.hpp"
#include "term.hpp"
#include "tui.hpp"

namespace {

// 输出到控制台用 WriteConsoleW，避免 printf 与代码页之间的编码错乱；
// 被重定向到管道/文件时退回原始 UTF-8 字节。
void printUtf8(const std::string& utf8) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        const int need = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
        if (need > 0) {
            std::wstring w(static_cast<size_t>(need), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, w.data(), need);
            DWORD written = 0;
            WriteConsoleW(h, w.c_str(), static_cast<DWORD>(w.size() - 1), &written, nullptr);
            return;
        }
    }
    std::fwrite(utf8.data(), 1, utf8.size(), stdout);
    std::fflush(stdout);
}

// 给经典控制台窗口设置图标；exe 资源图标由 Windows 资源管理器/快捷方式使用。
void applyConsoleIcon() {
    HWND hwnd = GetConsoleWindow();
    if (!hwnd) return;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HICON bigIcon = static_cast<HICON>(LoadImageW(
        inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
    HICON smallIcon = static_cast<HICON>(LoadImageW(
        inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    if (bigIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(bigIcon));
    if (smallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}

// 取 exe 所在目录
std::wstring exeDir() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    std::wstring path(buf, n);
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return L".";
    return path.substr(0, pos);
}

#ifndef MISTCRAFT_NO_LOG
bool fileExists(const std::wstring& p) {
    return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// 上一次运行的日志留一份，方便「重启后再来查」时还有现场
void rotateLog(const std::wstring& path, const std::wstring& oldPath) {
    if (!fileExists(path)) return;
    if (fileExists(oldPath)) DeleteFileW(oldPath.c_str());
    MoveFileW(path.c_str(), oldPath.c_str());
}

// 依次尝试几个可能的 bridge 目录，返回空表示没找到。
//
// 新布局：bin\mistcraft.exe + res\bridge-777.exe（与 bin 同级）
// 旧布局：build\mistcraft.exe + bridge\mistcraft-bridge.exe（与 build 同级）
// 两种都要能找到，避免用户只拷了部分文件就启动不了。
std::wstring locateBridgeDir() {
    const std::wstring exe = exeDir();
    const std::wstring candidates[] = {
        exe + L"\\res",          // 主程序在 bin\，res 与 bin 同级 → 从 bin 启动时这里是 bin\res
        exe + L"\\..\\res",      // 主程序在 bin\，res 在上一层
        exe + L"\\..\\..\\res",
        exe + L"\\bridge",       // 旧布局兜底
        exe + L"\\..\\bridge",
        exe + L"\\..\\..\\bridge",
    };
    for (const auto& c : candidates) {
        if (!mist::Bridge::firstExisting(c, { L"\\bridge-777.exe", L"\\mistcraft-bridge.exe" }).empty()) return c;
        if (!mist::Bridge::firstExisting(c, { L"\\bridge.js" }).empty()) return c;
    }
    return {};
}
#endif

// 把内嵌在 exe 资源里的 Go 协议后端解包出来，返回它所在目录。
//
// 单文件发布：build.bat 把 Go 后端作为 RCDATA 资源（BRIDGE_EXE）打进 mistcraft.exe。
// 解到 %LOCALAPPDATA%\Mistcraft\bin\bridge-<指纹>\mistcraft-bridge.exe，按内容指纹区分版本：
// 同一个后端只解包一次；换成新后端时目录名会变，不会撞上正在运行的旧文件。
std::wstring extractEmbeddedBridge() {
    HRSRC res = FindResourceW(nullptr, L"BRIDGE_EXE", MAKEINTRESOURCEW(10));  // RT_RCDATA
    if (!res) return {};
    const DWORD size = SizeofResource(nullptr, res);
    if (size == 0) return {};
    HGLOBAL hres = LoadResource(nullptr, res);
    if (!hres) return {};
    const void* data = LockResource(hres);
    if (!data) return {};

    std::wstring root;
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) {
        root.assign(buf, n);
    } else {
        wchar_t tmp[MAX_PATH]{};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        if (tn > 0 && tn < std::size(tmp)) root.assign(tmp, tn);
        while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
    }
    if (root.empty()) return {};

    const std::wstring base = root + L"\\Mistcraft";
    const std::wstring binDir = base + L"\\bin";
    const auto* bytes = static_cast<const unsigned char*>(data);
    uint64_t fingerprint = 14695981039346656037ull;
    for (DWORD i = 0; i < size; ++i) fingerprint = (fingerprint ^ bytes[i]) * 1099511628211ull;
    const std::wstring dir = binDir + L"\\bridge-" + std::to_wstring(fingerprint);
    CreateDirectoryW(base.c_str(), nullptr);
    CreateDirectoryW(binDir.c_str(), nullptr);
    CreateDirectoryW(dir.c_str(), nullptr);

    const std::wstring file = dir + L"\\mistcraft-bridge.exe";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad) &&
        fad.nFileSizeLow == size && fad.nFileSizeHigh == 0) {
        HANDLE cached = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (cached != INVALID_HANDLE_VALUE) {
            unsigned char buf[8192];
            bool matches = true;
            for (DWORD at = 0; at < size;) {
                const DWORD block = (std::min)(size - at, static_cast<DWORD>(sizeof(buf)));
                DWORD read = 0;
                if (!ReadFile(cached, buf, block, &read, nullptr) || read != block ||
                    std::memcmp(buf, bytes + at, block) != 0) { matches = false; break; }
                at += block;
            }
            CloseHandle(cached);
            if (matches) return dir;
        }
    }

    const std::wstring tmp = file + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    DWORD written = 0;
    const BOOL wok = WriteFile(h, data, size, &written, nullptr);
    CloseHandle(h);
    if (!wok || written != size) {
        DeleteFileW(tmp.c_str());
        return {};
    }
    if (!MoveFileExW(tmp.c_str(), file.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return {};
    }
    return dir;
}

}  // namespace

int main(int argc, char** argv) {
    // MCP stdout is reserved for JSON-RPC. Do not initialize a terminal or
    // start a second game backend in this process.
    if (argc > 1 && std::strcmp(argv[1], "--mcp-stdio") == 0)
        return mist::runMcpStdio(argc, argv);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);

    std::string target;     // --connect
    std::string userName;   // --name
    std::string mcVersion;  // --mcver
    int exitAfterSec = 0;   // --exit-after（自动化测试用）
    std::string backendArg; // --backend go|node|auto

    // 非交互参数（用于脚本/自检，不需要终端）
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--version" || a == "-v") {
            printUtf8("Mistcraft Client 0.1.0\n");
            printUtf8("协议目标版本: 1.17 ~ 26.x（默认自动探测）\n");
            return 0;
        }
        if (a == "--help" || a == "-h") {
            printUtf8("Mistcraft Client - Minecraft Java 版终端客户端\n\n");
            printUtf8("用法: mistcraft.exe [选项]\n\n");
            printUtf8("选项:\n");
            printUtf8("  --connect <地址>[:端口]  启动后自动连接\n");
            printUtf8("  --name <用户名>          登录用户名\n");
            printUtf8("  --mcver <版本>           如 1.21.4 / 1.20.1 / 26.1 / auto\n");
            printUtf8("  --mcp-stdio --attach <值>  stdio MCP，配置在主页按 M 复制\n");
#ifdef MISTCRAFT_NO_LOG
            printUtf8("  --backend <go|auto>       使用内嵌 Go 后端\n");
#else
            printUtf8("  --backend <go|node|rust> 协议后端选择（默认 auto：有 Go 用 Go）\n");
            printUtf8("                           go   轻量（约 9MB / 14MB 内存），支持 1.20.x\n");
            printUtf8("                           rust 支持 26.x（约 16MB），需 bridge\\mistcraft-bridge-rust.exe\n");
            printUtf8("                           node 支持 1.17 ~ 26.x，需 bridge\\node_modules\n");
#endif
            printUtf8("  --version, -v            显示版本信息\n");
            printUtf8("  --help, -h               显示本帮助\n\n");
            printUtf8("直接运行（不带参数）进入交互界面。\n");
            return 0;
        }
        if (a == "--bridge-dir") {
            // 诊断/测试用：打印实际会用到的协议后端路径（先找外部目录，找不到再解包内嵌的）
#ifdef MISTCRAFT_NO_LOG
            const auto dir = extractEmbeddedBridge();
            constexpr bool embedded = true;
#else
            std::wstring dir = locateBridgeDir();
            const bool embedded = dir.empty();
            if (embedded) dir = extractEmbeddedBridge();
#endif
            if (dir.empty()) {
                printUtf8("找不到协议后端\n");
                return 1;
            }
            const std::wstring file =
                mist::Bridge::firstExisting(dir, { L"\\bridge-777.exe", L"\\mistcraft-bridge.exe" });
            std::string out;
            for (wchar_t c : file) out += (c < 128 ? static_cast<char>(c) : '?');
            printUtf8(std::string(embedded ? "[embedded] " : "[external] ") + out + "\n");
            return 0;
        }
        if (a == "--connect" && i + 1 < argc) {
            target = argv[++i];
            continue;
        }
        if (a == "--name" && i + 1 < argc) {
            userName = argv[++i];
            continue;
        }
        if (a == "--mcver" && i + 1 < argc) {
            mcVersion = argv[++i];
            continue;
        }
        if (a == "--backend" && i + 1 < argc) {
            backendArg = argv[++i];
            continue;
        }
        if (a == "--exit-after" && i + 1 < argc) {
            // 自动化测试用：跑够秒数就自己退出，不用人按快捷键
            exitAfterSec = std::atoi(argv[++i]);
            continue;
        }
    }

    // 让退出时一定恢复终端（异常路径也尽量兜住）
    mist::Terminal term;
    if (!term.init()) {
        printUtf8("无法初始化终端（需要 Windows 10 及以上，且必须在真实控制台里运行）\n");
        return 1;
    }
    applyConsoleIcon();

    // 本地 Client ID（config.json 的 msaClientId）只在运行时注入给后端，
    // 不写进源码或发行包；已有环境变量时优先使用环境变量。
    mist::applyLocalClientIdEnv();
    mist::Bridge bridge;
#ifdef MISTCRAFT_NO_LOG
    if (!backendArg.empty() && backendArg != "auto" && backendArg != "go") {
        term.shutdown();
        printUtf8("此发布版只使用内嵌 Go 后端。\n");
        return 1;
    }
    const auto bridgeDir = extractEmbeddedBridge();
    if (bridgeDir.empty()) {
        term.shutdown();
        printUtf8("无法解包内嵌协议后端，请检查本地缓存目录是否可写。\n");
        return 1;
    }
    if (!bridge.start(bridgeDir, L"", L"", mist::Bridge::Backend::Go)) {
        term.shutdown();
        printUtf8("无法启动内嵌协议后端。\n");
        return 1;
    }
#else
    std::wstring bridgeDir = locateBridgeDir();
    if (bridgeDir.empty()) bridgeDir = extractEmbeddedBridge();  // 单文件模式：用内嵌后端
    if (bridgeDir.empty()) {
        term.shutdown();
        printUtf8("找不到协议后端：既没有外部 res\\bridge-777.exe / bridge\\mistcraft-bridge.exe，\n");
        printUtf8("这个 exe 里也没有内嵌后端（请用完整构建产物 mistcraft.exe）\n");
        return 1;
    }

    mist::Bridge::Backend backend = mist::Bridge::Backend::Auto;
    if (backendArg == "go") backend = mist::Bridge::Backend::Go;
    else if (backendArg == "node") backend = mist::Bridge::Backend::Node;
    else if (backendArg == "rust") backend = mist::Bridge::Backend::Rust;
    else if (backendArg == "12111" || backendArg == "1.21.11") backend = mist::Bridge::Backend::Rust12111;
    else if (!backendArg.empty() && backendArg != "auto") {
        // 1.21.8 / 1.21.5 的后端暂时编不出来（依赖链上游不可复现），先不给入口
        printUtf8("--backend 可选值：auto / go（1.20.x） / rust（26.x） / 12111（1.21.11）\n");
        return 1;
    }
    const std::wstring exe = exeDir();
    const std::wstring logPath = exe + L"\\bridge.log";
    // 每次启动换新日志，上一次保留为 *.old.log，避免重启后现场没了
    rotateLog(logPath, exe + L"\\bridge.old.log");
    const std::wstring clientLogPath = exe + L"\\client.log";
    rotateLog(clientLogPath, exe + L"\\client.old.log");

    auto narrow = [](const std::wstring& w) {
        if (w.empty()) return std::string();
        const int need = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                             nullptr, 0, nullptr, nullptr);
        if (need <= 0) return std::string();
        std::string out(static_cast<size_t>(need), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), need,
                            nullptr, nullptr);
        return out;
    };

    mist::logx::open(clientLogPath);
    mist::logx::write("init", "Mistcraft Client 0.1.0 start");
    mist::logx::write("init", "exe dir = " + narrow(exe));
    mist::logx::write("init", "bridge dir = " + narrow(bridgeDir));
    mist::logx::write("init", "bridge log = " + narrow(logPath));
    if (!target.empty()) mist::logx::write("init", "auto connect target = " + target);
    if (!userName.empty()) mist::logx::write("init", "name = " + userName);
    if (!mcVersion.empty()) mist::logx::write("init", "mcver = " + mcVersion);

    if (!bridge.start(bridgeDir, L"bridge.js", logPath, backend)) {
        mist::logx::write("fatal", "bridge start failed backend=" + backendArg);
        mist::logx::close();
        term.shutdown();
        printUtf8("无法启动协议后端。\n");
        printUtf8("  Go 后端：确认 bridge\\mistcraft-bridge.exe 存在\n");
        printUtf8("  Node 后端：确认已安装 Node.js 且 bridge\\bridge.js 与 node_modules 存在\n");
        return 1;
    }
    mist::logx::write("init", std::string("bridge backend = ") + bridge.backendName());

#endif

    mist::App app(bridge);
    mist::McpEndpoint mcp;
    app.startup();
    if (!target.empty()) {
        app.configure(target, userName, mcVersion);
        app.autoConnect();
    }

    int lastW = -1;
    int lastH = -1;
    bool backendDeadNotified = false;
    const auto runStart = std::chrono::steady_clock::now();

    while (!app.shouldQuit()) {
        // --exit-after：跑够时间自动收工，方便脚本/自动化测试
        if (exitAfterSec > 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - runStart)
                                     .count();
            if (elapsed >= exitAfterSec) app.requestQuit();
        }
        // ── 输入 ──
        mist::InputEvent ev;
        if (term.pollEvent(ev, 16)) {
            if (ev.isMouse) app.onMouse(ev);
            else app.onKey(ev);
            // 尽量一次排空输入队列，手感更跟手
            int guard = 0;
            while (guard++ < 64 && term.pollEvent(ev, 0)) {
                if (ev.isMouse) app.onMouse(ev);
                else app.onKey(ev);
            }
        }

        // Local opt-in/revoke is processed before any pending Agent command.
        mist::App::McpAction action;
        while (app.takeMcpAction(action)) {
            if (action == mist::App::McpAction::Revoke ||
                (action == mist::App::McpAction::Toggle && app.mcpEnabled())) {
                mcp.disable();
                app.setMcpState(false, false, false, "已关闭 MCP，旧接入配置已失效");
                if (action == mist::App::McpAction::Revoke) term.discardInput();
            } else if (action == mist::App::McpAction::Toggle) {
                if (mcp.enable()) app.setMcpState(true, false, false, "按 C 复制 command 和 args");
                else app.setMcpState(false, false, false, "无法开启本地 MCP，请重试");
            } else if (app.mcpEnabled()) {
                const bool copied = mist::setClipboardText(mcp.connectionConfig());
                app.setMcpState(true, app.mcpAttached(), app.mcpControlled(),
                                copied ? "已复制 MCP 配置，请粘贴到 Agent 客户端" : "无法写入剪贴板，请重试");
            }
        }

        // ── 后端事件 ──
        std::string line;
        int drained = 0;
        while (drained++ < 512 && bridge.tryPop(line)) {
            mist::logx::write("recv", line);
            app.onBackendEvent(line);
        }

        app.tick();

        // ── 后端进程状态 ──
        if (!bridge.alive() && !backendDeadNotified) {
            backendDeadNotified = true;
            app.noteBackendDown();
        }

        const bool wasControlled = app.mcpControlled();
        if (!app.shouldQuit()) mcp.tick(app);
        if (wasControlled && !app.mcpControlled()) term.discardInput();

        // ── 渲染 ──
        int w = 0, h = 0;
        term.getSize(w, h);
        if (w != lastW || h != lastH) {
            lastW = w;
            lastH = h;
            app.setSize(w, h);
            term.put("\x1b[2J");  // 尺寸变了，整屏重绘
            app.onBackendEvent("{}");  // 触发一次 dirty
        }

        if (app.dirty()) {
            term.put("\x1b[?25l");
            std::vector<int> lineMap(static_cast<size_t>(h), -1);
            std::vector<mist::MouseHit> hits;
            term.put(mist::tui::render(app, w, h, &lineMap, &hits));
            app.setChatLineMap(std::move(lineMap));
            app.setMouseHits(std::move(hits));
            term.flush();
            app.clearDirty();
        }
    }

    // ── 收尾 ──
    mcp.disable();
    mist::logx::write("exit", "client shutting down");
    bridge.send("{\"cmd\":\"quit\"}");
    bridge.stop();
    term.shutdown();
    mist::logx::close();
    printUtf8("Mistcraft Client 已退出。\n");
    return 0;
}
