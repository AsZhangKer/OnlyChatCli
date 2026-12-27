// TUI 渲染自检：不依赖真实终端和网络，直接构造状态看排版
// 编译：g++ -std=c++20 -O1 -Isrc -I. -o build\selftest.exe src\selftest.cpp src\app.cpp src\app_mcp.cpp src\config.cpp -luser32
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <string>

#include "app.hpp"
#include "bridge.hpp"
#include "tui.hpp"
#include "utf8.hpp"

namespace {

// 去掉 ANSI，并把光标定位序列变成换行，便于在普通输出里看布局
std::string plainize(const std::string& s) {
    std::string out;
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        if (s[i] == '\x1b') {
            if (i + 1 < n && s[i + 1] == '[') {
                size_t j = i + 2;
                bool isCup = false;
                std::string params;
                while (j < n) {
                    const char c = s[j];
                    if (c == 'H') { isCup = params.find(';') != std::string::npos; ++j; break; }
                    if ((c >= '0' && c <= '9') || c == ';' || c == '?') { params += c; ++j; continue; }
                    ++j;
                    break;
                }
                i = j;
                if (isCup) out += '\n';
                continue;
            }
            ++i;
            continue;
        }
        out += s[i++];
    }
    return out;
}

void inject(mist::App& app, const char* json) { app.onBackendEvent(json); }

// 往输入框里打一段 UTF-8 文本（按真实按键路径）
void typeText(mist::App& app, const std::string& text) {
    const int need = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                         static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        wide.data(), need);
    for (wchar_t wc : wide) {
        mist::InputEvent ce;
        ce.key = mist::Key::Char;
        ce.ch = wc;
        app.onKey(ce);
    }
}

void press(mist::App& app, mist::Key k) {
    mist::InputEvent ev;
    ev.key = k;
    app.onKey(ev);
}

void typeChar(mist::App& app, wchar_t c) {
    mist::InputEvent ev;
    ev.key = mist::Key::Char;
    ev.ch = c;
    app.onKey(ev);
}

// 注入一次补全响应。id 未知时逐个试（客户端只认自己发出去的那个 id）。
bool injectTab(mist::App& app, int start, int len, const char* matchesJson) {
    const std::string before = app.input();
    for (int id = 1; id <= 24; ++id) {
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      R"({"ev":"tabcomplete","session":"s1","id":%d,"start":%d,"length":%d,"matches":%s})",
                      id, start, len, matchesJson);
        app.onBackendEvent(buf);
        if (app.input() != before) return true;
    }
    return false;
}

bool mouseClick(mist::App& app, int width, int height, mist::MouseAction action,
                int value = -999, mist::Key key = mist::Key::None, wchar_t ch = 0) {
    std::vector<mist::MouseHit> hits;
    mist::tui::render(app,width,height,nullptr,&hits);
    for(auto i=hits.rbegin();i!=hits.rend();++i) {
        if(i->action!=action || (value!=-999 && i->value!=value) ||
           (key!=mist::Key::None && i->key.key!=key) || (ch && i->key.ch!=ch)) continue;
        const auto h=*i;
        app.setMouseHits(std::move(hits));
        mist::InputEvent ev{};ev.isMouse=ev.leftUp=true;ev.mouseX=h.x;ev.mouseY=h.y;
        app.onMouse(ev);
        return true;
    }
    return false;
}

}  // namespace

int main() {
    // 自检用临时目录隔离配置，绝不碰用户真实的 %APPDATA%\Mistcraft
    {
        wchar_t tmp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring dir = std::wstring(tmp) + L"mistcraft-selftest";
        CreateDirectoryW(dir.c_str(), nullptr);
        DeleteFileW((dir + L"\\config.json").c_str());
        SetEnvironmentVariableW(L"MISTCRAFT_DATA_DIR", dir.c_str());
    }

    mist::Bridge bridge;  // 不启动，只是占位
    mist::App app(bridge);

    const int W = 110;
    const int H = 28;
    app.setSize(W, H);
    app.startup();

    // 场景零：先在一个干净的列表页里加一台服务器，看两行信息怎么排
    typeChar(app, L'a');
    typeText(app, "mc.example.com");
    press(app, mist::Key::Enter);
    // 用真实服务器的嵌套描述结构：多层 extra + color + 换行 + 带 § 的版本名
    inject(app, R"({"ev":"pong","ok":true,"key":"mc.example.com:25565","latency":58,"data":{
        "version":{"name":"§r§6Mi§fk §aCasual§r 26.3"},
        "players":{"online":3,"max":2026},
        "description":{"text":"   ","extra":[
            {"text":"米","color":"gold","extra":[
                {"text":"| ","color":"gray","extra":[
                    {"text":"26.3","color":"green"}
                ]}
            ]},
            "\n",
            {"text":"创造","color":"white","extra":[
                {"text":" | ","color":"gray","extra":[
                    {"text":"休闲养老","color":"aqua"}
                ]}
            ]}
        ]}
    }})");
    std::cout << "════════ 场景零：服务器列表信息（110x28）════════\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    {
        const std::string raw = mist::tui::render(app, W, H);
        size_t count = 0, pos = 0;
        while ((pos = raw.find("38;5;", pos)) != std::string::npos) {
            ++count;
            pos += 5;
        }
        std::cout << "  § 转 ANSI 颜色序列数=" << count << "（>0 说明 MOTD/版本名已着色）\n";
    }

    // 用 --connect 的路径建一个会话（id 固定是 s1）
    app.configure("play.example.com", "Steve", "1.21.11");
    app.autoConnect();

    inject(app, R"({"ev":"ready","node":"v26.13.1"})");
    inject(app, R"({"ev":"state","session":"s1","value":"playing"})");
    inject(app, R"({"ev":"version","session":"s1","value":"1.21.11"})");
    inject(app, R"({"ev":"log","session":"s1","level":"info","text":"已进入游戏，实际版本 1.21.11"})");
    inject(app,
           R"({"ev":"message","session":"s1","type":"system","ansi":"\u001b[90m欢迎来到测试服\u001b[0m","plain":"欢迎来到测试服","sender":null})");
    inject(app,
           R"({"ev":"message","session":"s1","type":"chat","ansi":"\u001b[37m<Steve>\u001b[0m 有人在吗？这是一条比较长的聊天消息，用来测试自动换行是否正确处理中英文混排 long english words too","plain":"<Steve> 有人在吗？","sender":"Steve"})");
    inject(app,
           R"({"ev":"message","session":"s1","type":"chat","ansi":"\u001b[37m<Alex>\u001b[0m 在的，这服不错","plain":"<Alex> 在的","sender":"Alex"})");
    inject(app, R"({"ev":"players","session":"s1","list":[
        {"name":"Steve","uuid":"aaaaaaaa-0000-0000-0000-000000000001","ping":12,"gamemode":0,"self":true},
        {"name":"Alex","uuid":"cccccccc-0000-0000-0000-000000000003","ping":230,"gamemode":1,"self":false}
    ]})");
    inject(app, R"({"ev":"health","session":"s1","health":17,"food":14})");
    inject(app, R"({"ev":"position","session":"s1","x":128.53,"y":64.0,"z":-37.21})");
    inject(app, R"({"ev":"stats","session":"s1","gamemode":"survival","level":12,"tps":19.8,"mspt":50.5,"brand":"Paper"})");
    inject(app, R"({"ev":"message","session":"s1","type":"actionbar","plain":"当前区域：主城","sender":null})");
    inject(app, R"({"ev":"pong","ok":true,"key":"play.example.com:25565","latency":42,"data":{"version":{"name":"Paper 1.21.4"},"players":{"online":12,"max":100},"description":"§a欢迎 §f来到 §b测试服"}})");

    std::cout << "════════ 场景一：聊天 + 右栏（110x28）════════\n";
    std::cout << plainize(mist::tui::render(app, W, H));

    // 场景一·二：正版授权中的状态栏（授权码不许被聊天刷走）
    std::cout << "\n════════ 正版授权中的状态栏（110x28）════════\n";
    inject(app, R"({"ev":"state","session":"s1","value":"connecting"})");
    inject(app, R"({"ev":"msa_code","session":"s1","userCode":"ABCD1234","url":"https://www.microsoft.com/link"})");
    std::cout << plainize(mist::tui::render(app, W, H));
    inject(app, R"({"ev":"state","session":"s1","value":"playing"})");

    // 场景一·五：只输入 "/" 时的补全。
    // 真实服务器（example.com）返回 start=1 / length=0，斜杠必须保留。
    std::cout << "\n════════ 斜杠保护：输入 / 后补全（110x28）════════\n";
    {
        // 先验证：输入触发的自动补全不能替用户改输入框
        press(app, mist::Key::CtrlU);
        typeText(app, "/");
        injectTab(app, 1, 0, R"([{"match":"help"},{"match":"list"}])");
        std::cout << "  自动补全不改写输入框: [" << app.input() << "] 期望 [/] -> "
                  << (app.input() == "/" ? "PASS" : "FAIL") << "\n";

        // 再验证：按 Tab 后应填入第一项，且斜杠保留
        press(app, mist::Key::CtrlU);
        typeText(app, "/");
        press(app, mist::Key::Tab);
        const bool ok = injectTab(app, 1, 0, R"([{"match":"help"},{"match":"list"}])");
        std::cout << "  注入结果: " << (ok ? "已应用" : "未应用") << "，输入框=["
                  << app.input() << "]\n";
        std::cout << "  期望 [/help] -> " << (app.input() == "/help " ? "PASS" : "FAIL") << "\n";
        // 再来一次：故意让服务端给 start=0 / length=1（想把斜杠一起替换）
        press(app, mist::Key::CtrlU);
        typeText(app, "/");
        press(app, mist::Key::Tab);   // 防抖窗口内自动请求不会重发，按 Tab 强制再来一次
        injectTab(app, 0, 1, R"([{"match":"spawn"},{"match":"time"}])");
        std::cout << "  服务端覆盖斜杠时: [" << app.input() << "] 期望 [/spawn ] -> "
                  << (app.input() == "/spawn " ? "PASS" : "FAIL") << "\n";
        press(app, mist::Key::CtrlU);
    }

    // 场景二：Tab 补全（模拟服务端返回 /gamemode 的候选）
    std::cout << "\n════════ 场景二：/gamemode + Tab 补全（110x28）════════\n";
    typeText(app, "/gamemode ");
    press(app, mist::Key::Tab);
    inject(app, R"({"ev":"tabcomplete","session":"s1","id":2,"start":10,"length":0,"matches":[
        {"match":"creative"},{"match":"adventure"},{"match":"survival"},{"match":"spectator"}
    ]})");
    std::cout << plainize(mist::tui::render(app, W, H));

    std::cout << "\n── 再按一次 Tab（应切到 adventure）──\n";
    press(app, mist::Key::Tab);
    std::cout << plainize(mist::tui::render(app, W, H));

    // 场景三：把服务器挂到后台，看右栏
    std::cout << "\n════════ 场景三：Esc 脱离输入框后按 P 挂后台（110x28）════════\n";
    press(app, mist::Key::Esc);
    std::cout << "── Esc 脱离焦点后（输入行应提示 Enter 可以回去，Tab 打开 TAB 列表）──\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    typeChar(app, L'k');
    std::cout << "── 按 K：玩家侧栏 ──\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    // Esc 只脱离输入框，不应该把 K 打开的侧栏关掉
    press(app, mist::Key::Enter); // 回到输入框
    press(app, mist::Key::Esc);   // 再脱离
    std::cout << "── Esc 后侧栏应保留（只有 K 能关它）──\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    typeChar(app, L'k');
    typeChar(app, L'l');
    std::cout << "── 按 L：完整玩家列表 ──\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    press(app, mist::Key::Esc);
    typeChar(app, L'h');
    std::cout << "── 按 H：帮助 ──\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    press(app, mist::Key::Esc);
    typeChar(app, L'p');
    std::cout << "── 按 P：挂后台回列表 ──\n";
    std::cout << plainize(mist::tui::render(app, W, H));

    // 场景四：窄窗口
    std::cout << "\n════════ 场景四：窄窗口（70x16）════════\n";
    app.setSize(70, 16);
    std::cout << plainize(mist::tui::render(app, 70, 16));

    // 场景五：账户页 + 添加正版账户（A 进入录入，Tab 切类型）
    std::cout << "\n════════ 场景五：账户页 + 添加正版账户（110x28）════════\n";
    app.setSize(W, H);
    typeChar(app, L'c');        // 回服务器列表后打开账户页
    typeChar(app, L'a');        // 添加账户
    press(app, mist::Key::Tab); // 切到「正版（微软账户）」
    typeText(app, "someone@outlook.com");
    std::cout << plainize(mist::tui::render(app, W, H));
    press(app, mist::Key::Esc); // 取消录入，别真的发登录
    std::cout << "── 取消录入后的账户页（提示栏应变成账户操作）──\n";
    std::cout << plainize(mist::tui::render(app, W, H));

    // 场景六：表单未保存时切右栏并回车 → 保存询问弹窗
    std::cout << "\n════════ 场景六：未保存的表单 + 切前台（110x28）════════\n";
    typeChar(app, L'c');        // 回服务器列表
    typeChar(app, L'a');        // 新建服务器表单
    typeText(app, "mc.example.com");
    press(app, mist::Key::Tab); // 焦点：地址 -> 端口
    press(app, mist::Key::Tab); // 焦点：端口 -> 版本（版本行才响应 F）
    std::cout << "── 表单页（提示栏应是表单快捷键）──\n";
    std::cout << plainize(mist::tui::render(app, W, H));
    typeChar(app, L'f');        // 焦点切右栏
    press(app, mist::Key::Enter);   // 选中后台会话，回车
    std::cout << "── 回车后（应弹保存询问）──\n";
    std::cout << plainize(mist::tui::render(app, W, H));

    // 场景八：同一台服务器、两个不同账户的连接（右栏要分别显示账户）
    std::cout << "\n════════ 场景八：同服多账户在右栏（110x28）════════\n";
    typeChar(app, L'd');            // 处理上面的保存询问：舍弃，回到列表
    app.setSize(W, H);
    {
        // 清掉之前的会话，从干净状态开始
        press(app, mist::Key::Esc);
        app.configure("", "Player", "");
        app.autoConnect();
        press(app, mist::Key::Esc);      // 脱离输入框焦点
        typeChar(app, L'p');             // 挂后台
        app.configure("", "AltAcc", "");
        app.autoConnect();
        press(app, mist::Key::Esc);
        typeChar(app, L'p');             // 也挂后台
        std::cout << plainize(mist::tui::render(app, W, H));
    }

    // 场景九：输入框聚焦时 ↑↓ 翻历史（不滚动聊天）
    std::cout << "\n════════ 场景九：输入框内 ↑↓ 翻历史（110x28）════════\n";
    app.configure("", "Player", "");
    press(app, mist::Key::Enter);   // 进入 Player 那个会话
    {
        press(app, mist::Key::CtrlU);
        typeText(app, "history-line-1");
        press(app, mist::Key::Enter);   // 提交，进入历史
        press(app, mist::Key::CtrlU);
        press(app, mist::Key::Up);
        std::cout << "  按 ↑ 后输入框=[" << app.input() << "] 期望 [history-line-1] -> "
                  << (app.input() == "history-line-1" ? "PASS" : "FAIL") << "\n";
        std::cout << "  聊天滚动偏移=" << app.scrollOffset() << " 期望 0 -> "
                  << (app.scrollOffset() == 0 ? "PASS" : "FAIL") << "\n";
    }

    // 场景十：账户全删掉之后按 A，输入行必须还在（这条曾经被挤掉过）
    std::cout << "\n════════ 场景十：删光账户后按 A 添加（110x28）════════\n";
    {
        press(app, mist::Key::Esc);        // 脱离输入框
        typeChar(app, L'c');               // 进账户页
        for (int i = 0; i < 6; ++i) typeChar(app, L'd');   // 全部删除
        typeChar(app, L'a');               // 添加离线账户
        std::cout << "  accountAdding=" << (app.accountAdding() ? "true" : "false")
                  << " 期望 true -> " << (app.accountAdding() ? "PASS" : "FAIL") << "\n";
        std::cout << "  账户数=" << app.config().accounts.size() << " 期望 0 -> "
                  << (app.config().accounts.empty() ? "PASS" : "FAIL") << "\n";
        std::cout << plainize(mist::tui::render(app, W, H));
    }

    const auto styled = mist::tui::mcTextToAnsi("§L粗§A色§x§1§2§3§4§5§6彩");
    const auto lines = mist::wrap_to_width(styled, 2);
    const bool formatOK = styled.find("\x1b[1m") != std::string::npos &&
        styled.find("\x1b[38;2;85;255;85m") != std::string::npos &&
        styled.find("\x1b[38;2;18;52;86m") != std::string::npos &&
        mist::tui::mcTextToAnsi("§?保留") == "§?保留" &&
        mist::tui::mcTextToAnsi("\x1b[2J文本") == "文本";
    const auto continued = mist::wrap_to_width("\x1b[31m甲乙\n丙", 2);
    const bool wrapOK = lines.size() == 3 && continued.size() == 3 &&
        continued[1].starts_with("\x1b[31m") && continued[2].starts_with("\x1b[31m");
    std::cout << "legacy/RGB formatting: " << (formatOK ? "PASS" : "FAIL") << '\n';
    std::cout << "style after wrapping: " << (wrapOK ? "PASS" : "FAIL") << '\n';
    if (!formatOK || !wrapOK) return 1;
    using MA = mist::MouseAction;
    using K = mist::Key;
    mist::App mouse(bridge);
    constexpr int narrowWidth = 22;
    int mouseW = narrowWidth, mouseH = 8;
    mouse.setSize(mouseW, mouseH);
    mouse.startup();
    auto click = [&](MA a, int v=-999, K k=K::None, wchar_t c=0) {return mouseClick(mouse,mouseW,mouseH,a,v,k,c);};
    auto key = [&](K k,wchar_t c=0){return click(MA::Key,-999,k,c);};
    const bool hintOK = mist::tui::render(mouse,110,28).find("[C]账户") != std::string::npos &&
        mist::tui::buttonText(mist::tui::button("连接", K::Enter)) == "[Enter]连接" &&
        mist::tui::buttonText(mist::tui::button("粘贴", K::CtrlV)) == "[Ctrl+V]粘贴" &&
        mist::tui::buttonText(mist::tui::button("A", K::Char,L'A'),false) == "[A]";
    bool menuOK = click(MA::Menu) && mouse.mouseMenuOpen() &&
        mist::tui::render(mouse,narrowWidth,8).find("[C]账户") != std::string::npos &&
        click(MA::MenuPage,1) && click(MA::MenuPage,-1) &&
        key(K::Char,L'a') && mouse.screen()==mist::Screen::ServerEdit;
    mouseW = 96; mouseH = 28;
    mouse.setSize(mouseW, mouseH);
    bool formOK=click(MA::FormField,3) && mouse.form().focus==3 && click(MA::Menu) && key(K::Right) && mouse.form().version!="auto";
    formOK=formOK && click(MA::Menu) && key(K::F6) && mouse.dialog()==mist::Dialog::SaveForm &&
        click(MA::Menu) && key(K::Char,L'd') && mouse.dialog()==mist::Dialog::None && mouse.screen()==mist::Screen::ServerList;
    const bool accountOK=click(MA::Menu) && key(K::Char,L'c') && mouse.screen()==mist::Screen::AccountList &&
        click(MA::Menu) && key(K::Char,L'a') && mouse.accountAdding() &&
        click(MA::Menu) && click(MA::Keyboard) && mouse.mouseKeyboard() && key(K::Char,L'!') && mouse.addBuffer()=="!" &&
        click(MA::Keyboard) && key(K::Esc) && !mouse.accountAdding();
    mouse.configure("example.invalid", "MouseTest", "26.3");
    mouse.autoConnect();
    inject(mouse, R"({"ev":"state","session":"s1","value":"playing"})");
    inject(mouse, R"({"ev":"players","session":"s1","list":[{"name":"Other","uuid":"abc","self":false}]})");
    // On a narrow terminal less-used chat controls may be on a later page.
    auto menuKey = [&](K k, wchar_t c=0) {
        if (!click(MA::Menu)) return false;
        do { if (key(k,c)) return true; } while (click(MA::MenuPage,1));
        return false;
    };
    bool chatOK=click(MA::EditInput) && mouse.inputFocused() && click(MA::Menu) && key(K::Esc) && !mouse.inputFocused() &&
        menuKey(K::Char,L'l') && click(MA::Player,0) && mouse.input() == "/msg Other ";
    chatOK=chatOK && click(MA::Menu) && key(K::Esc) && menuKey(K::Char,L'p') && mouse.screen()==mist::Screen::ServerList;
    mouse.setSize(110,28);
    chatOK=chatOK && mouseClick(mouse,110,28,MA::Background,0) && mouseClick(mouse,110,28,MA::Background,0) && mouse.screen()==mist::Screen::Chat;
    std::cout << "keyboard hints on mouse buttons: " << (hintOK ? "PASS" : "FAIL") << std::endl;
    std::cout << "mouse overflow: " << (menuOK ? "PASS" : "FAIL") << std::endl;
    std::cout << "mouse form and dialog: " << (formOK ? "PASS" : "FAIL") << std::endl;
    std::cout << "mouse account and on-screen keyboard: " << (accountOK ? "PASS" : "FAIL") << std::endl;
    std::cout << "mouse chat, player selection, background: " << (chatOK ? "PASS" : "FAIL") << std::endl;
    if (!hintOK || !menuOK || !formOK || !accountOK || !chatOK) return 1;

    mist::App agent(bridge);
    agent.startup();
    mist::App::McpAction action{};
    const bool opens = mouseClick(agent, W, H, MA::Key, -999, K::Char, L'm') &&
                       agent.screen() == mist::Screen::McpSettings;
    press(agent, K::Enter);
    const bool settingsOK = opens && agent.takeMcpAction(action) && action == mist::App::McpAction::Toggle;
    agent.setMcpState(true, true, false);
    typeChar(agent, L'c');
    const bool copyOK = agent.takeMcpAction(action) && action == mist::App::McpAction::Copy;
    press(agent, K::Esc);
    agent.configure("example.invalid", "AgentTest", "1.20.1");
    agent.autoConnect();
    typeText(agent, "unsent draft");
    const auto draft = agent.input();
    std::vector<mist::MouseHit> unlockedHits;
    mist::tui::render(agent, W, H, nullptr, &unlockedHits);
    agent.setMcpState(true, true, true);
    // Even a hit left over from a previous render must not run.
    agent.setMouseHits(std::move(unlockedHits));
    mist::InputEvent lockedMouse{};
    lockedMouse.isMouse = lockedMouse.leftUp = true;
    lockedMouse.mouseX = 1; lockedMouse.mouseY = H - 1;
    agent.onMouse(lockedMouse);
    press(agent, K::CtrlC);
    press(agent, K::Enter);
    typeText(agent, "ignore this");
    std::vector<mist::MouseHit> lockedHits;
    const auto orange = mist::tui::render(agent, W, H, nullptr, &lockedHits);
    press(agent, K::F12);
    const bool lockOK = !agent.shouldQuit() && !agent.mouseMenuOpen() && agent.input() == draft &&
        lockedHits.empty() && orange.find("\x1b[48;5;208m") != std::string::npos &&
        orange.find("AI 接管中") != std::string::npos && agent.takeMcpAction(action) &&
        action == mist::App::McpAction::Revoke;
    agent.setMcpState(false, false, false);
    typeChar(agent, L'x');
    const bool unlockOK = agent.input() == draft + "x" &&
        mist::tui::render(agent, W, H).find("\x1b[48;5;208m") == std::string::npos;
    std::cout << "MCP settings, orange footer, keyboard/mouse lock, and revoke: "
              << (settingsOK && copyOK && lockOK && unlockOK ? "PASS" : "FAIL") << std::endl;

    mist::App gui(bridge);
    gui.setSize(W, H);
    gui.startup();
    gui.configure("example.invalid", "ContainerTest", "1.20");
    gui.autoConnect();
    inject(gui, R"({"ev":"state","session":"s1","value":"playing"})");
    inject(gui, R"({"ev":"container_open","session":"s1","windowId":1,"inventoryType":3,"title":"请选择服区"})");
    inject(gui, R"({"ev":"container_items","session":"s1","windowId":1,"stateId":9,"items":[
        null,null,null,null,null,null,null,null,null,
        null,null,{"id":14,"count":1,"item":"grass_block","name":"[原版生存]","lore":["三区","高版本原版生存"],"details":["附魔 #0 Lv1"]},
        null,null,{"id":15,"count":1,"item":"dirt"}
    ]})");
    const auto guiText = plainize(mist::tui::render(gui, W, H));
    std::vector<mist::MouseHit> containerHits;
    mist::tui::render(gui, W, H, nullptr, &containerHits);
    const bool containerRender = gui.panel() == mist::Panel::Container &&
        guiText.find("请选择服区") != std::string::npos && guiText.find("原版") != std::string::npos &&
        std::any_of(containerHits.begin(), containerHits.end(), [](const mist::MouseHit& h) {
            return h.action == mist::MouseAction::ContainerSlot && h.value == 11;
        });
    bool containerClick = false;
    for (auto it = containerHits.rbegin(); it != containerHits.rend(); ++it) {
        if (it->action != mist::MouseAction::ContainerSlot || it->value != 11) continue;
        const auto h = *it;
        gui.setMouseHits(containerHits);
        mist::InputEvent click{}; click.isMouse = true; click.leftUp = true;
        click.mouseX = h.x; click.mouseY = h.y;
        gui.onMouse(click);
        containerClick = gui.container().selected == 11;
        break;
    }
    const auto detailText = plainize(mist::tui::render(gui, W, H));
    const bool containerDetail = detailText.find("三区") != std::string::npos &&
        detailText.find("高版本原版生存") != std::string::npos && detailText.find("grass_block") != std::string::npos &&
        detailText.find("附魔 #0 Lv1") != std::string::npos && detailText.find("dirt") != std::string::npos;
    mist::tui::render(gui, W, H, nullptr, &containerHits);
    bool rightAllowed = false;
    for (auto it = containerHits.rbegin(); it != containerHits.rend(); ++it) {
        if (it->action != mist::MouseAction::ContainerSlot || it->value != 11) continue;
        const auto h = *it;
        gui.setMouseHits(containerHits);
        mist::InputEvent click{}; click.isMouse = true; click.rightUp = true;
        click.mouseX = h.x; click.mouseY = h.y;
        gui.onMouse(click);
        rightAllowed = gui.container().selected == 11;
        break;
    }
    inject(gui, R"({"ev":"container_close","session":"s1","windowId":1})");
    const bool containerClose = !gui.container().open && gui.panel() == mist::Panel::None;
    const bool containerOK = containerRender && containerClick && containerDetail && rightAllowed && containerClose;
    std::cout << "container render/mouse left+right/lore/close: "
              << (containerOK ? "PASS" : "FAIL") << std::endl;

    // 完整 TAB / 计分板 / BossBar 叠加面板
    mist::App hud(bridge);
    hud.setSize(W, H);
    hud.startup();
    hud.configure("example.invalid", "HudTest", "1.20.1");
    hud.autoConnect();
    inject(hud, R"({"ev":"state","session":"s1","value":"playing"})");
    inject(hud, R"({"ev":"players","session":"s1","list":[
        {"name":"Steve","uuid":"1","ping":12,"gamemode":0,"listed":true,"display":"[VIP] Steve","displayAnsi":"\u001b[38;2;255;170;0m[VIP] \u001b[39mSteve"},
        {"name":"Hidden","uuid":"2","ping":9,"gamemode":0,"listed":false,"display":"不该显示"},
        {"name":"Alex","uuid":"3","ping":30,"gamemode":1,"listed":true,"display":"Alex"}
    ]})");
    inject(hud, R"({"ev":"tab_header","session":"s1","header":"STAR加入了游戏","headerAnsi":"\u001b[38;2;255;170;0mSTAR\u001b[39m加入了游戏","footer":"欢迎来到测试服","footerAnsi":"\u001b[38;2;85;255;255m欢迎来到测试服\u001b[39m"})");
    inject(hud, R"({"ev":"scoreboard","session":"s1","present":false,"entries":[]})");
    press(hud, mist::Key::Esc); // 让输入框失焦，单键快捷键生效
    const bool initiallyFocused = hud.inputFocused();
    press(hud, mist::Key::Tab);
    const auto tabRender = mist::tui::render(hud, W, H);
    const auto tabText = plainize(tabRender);
    const bool tabOK = !initiallyFocused && hud.panel() == mist::Panel::TabList &&
        tabText.find("STAR加入了游戏") != std::string::npos &&
        tabText.find("欢迎来到测试服") != std::string::npos &&
        tabText.find("[VIP] Steve") != std::string::npos &&
        tabText.find("Alex") != std::string::npos &&
        tabText.find("不该显示") == std::string::npos &&
        tabRender.find("255;170;0") != std::string::npos;

    typeChar(hud, L's');
    const auto emptyScore = plainize(mist::tui::render(hud, W, H));
    const bool scoreEmptyOK = hud.panel() == mist::Panel::Scoreboard &&
        emptyScore.find("(空)") != std::string::npos;
    inject(hud, R"({"ev":"scoreboard","session":"s1","present":true,"objective":"side","title":"新标题","titleAnsi":"\u001b[38;2;255;170;0m新标题\u001b[39m","entries":[
        {"text":"Iron","textAnsi":"Iron","value":25,"valueAnsi":"25","valueText":"25"},
        {"text":"Gold","textAnsi":"Gold","value":10,"valueAnsi":"10","valueText":"10","hideNumber":true}
    ]})");
    const auto scoreRender = mist::tui::render(hud, W, H);
    const auto scoreText = plainize(scoreRender);
    const bool scoreOK = scoreText.find("新标题") != std::string::npos &&
        scoreText.find("Iron") != std::string::npos && scoreText.find("25") != std::string::npos &&
        scoreText.find("Gold") != std::string::npos;

    press(hud, mist::Key::Esc); // 关闭计分板，回到普通聊天页
    inject(hud, R"({"ev":"message","session":"s1","type":"system","plain":"聊天内容仍在","ansi":"聊天内容仍在","sender":null})");
    typeChar(hud, L'b');
    const auto emptyBossRender = mist::tui::render(hud, W, H);
    const auto emptyBossText = plainize(emptyBossRender);
    const bool bossEmptyOK = hud.showBossbars() && hud.panel() == mist::Panel::None &&
        emptyBossText.find("(空)") != std::string::npos &&
        emptyBossText.find("聊天内容仍在") != std::string::npos;
    inject(hud, R"({"ev":"bossbars","session":"s1","list":[
        {"id":"b1","title":"末影龙","titleAnsi":"\u001b[38;2;255;85;85m末影龙\u001b[39m","health":0.75,"color":2,"overlay":1,"flags":0},
        {"id":"b2","title":"第二条","titleAnsi":"\u001b[38;2;85;85;255m第二条\u001b[39m","health":0.25,"color":1,"overlay":0,"flags":0}
    ]})");
    const auto bossRender = mist::tui::render(hud, W, H);
    const auto bossText = plainize(bossRender);
    const size_t p1 = bossText.find("末影龙"), p2 = bossText.find("第二条");
    const size_t chatPos = bossText.find("聊天内容仍在");
    const bool bossOK = hud.showBossbars() && hud.panel() == mist::Panel::None &&
        p1 != std::string::npos && p2 != std::string::npos && p1 < p2 &&
        chatPos != std::string::npos && p2 < chatPos &&
        bossRender.find("48;2;255;85;85m") != std::string::npos &&
        bossRender.find("48;2;85;85;255m") != std::string::npos &&
        bossText.find("75%") != std::string::npos && bossText.find("25%") != std::string::npos;

    // 底栏：只留自定义快捷键、可折成两行、窄屏显示省略号
    const auto wideFooter = plainize(mist::tui::render(hud, W, H));
    const auto narrowFooter = plainize(mist::tui::render(hud, 42, H));
    const bool footerOK = wideFooter.find("[Tab]TAB列表") != std::string::npos &&
        wideFooter.find("[S]计分板") != std::string::npos &&
        wideFooter.find("[B]Boss栏") != std::string::npos &&
        wideFooter.find("[P]挂后台") != std::string::npos &&
        wideFooter.find("[PgUp]") == std::string::npos &&
        wideFooter.find("[Ctrl+V]") == std::string::npos &&
        narrowFooter.find("…") != std::string::npos;

    const bool hudOK = tabOK && scoreEmptyOK && scoreOK && bossEmptyOK && bossOK && footerOK;
    if (!hudOK) {
        std::cout << "  hud detail: tab=" << tabOK << " scoreEmpty=" << scoreEmptyOK
                  << " score=" << scoreOK << " bossEmpty=" << bossEmptyOK << " boss=" << bossOK
                  << " footer=" << footerOK
                  << " panel=" << static_cast<int>(hud.panel()) << " inputFocused=" << hud.inputFocused()
                  << std::endl;
        std::cout << "  tabText=[" << tabText.substr(0, 200) << "]\n";
        std::cout << "  scoreText=[" << scoreText.substr(0, 200) << "]\n";
        std::cout << "  bossText=[" << bossText.substr(0, 200) << "]\n";
    }
    std::cout << "TAB list, scoreboard (empty/rows), bossbar pinned top, footer wrap: "
              << (hudOK ? "PASS" : "FAIL") << std::endl;

    // 设置界面：主页 I 进入，MCP / NF 字体两项，上下键 + Enter/Space
    mist::App setApp(bridge);
    setApp.setSize(W, H);
    setApp.startup();
    typeChar(setApp, L'i');
    const auto settingsText = plainize(mist::tui::render(setApp, W, H));
    const bool settingsOpen = setApp.screen() == mist::Screen::Settings &&
        setApp.settingsSel() == 0 && settingsText.find("MCP") != std::string::npos &&
        settingsText.find("NF字体") != std::string::npos && settingsText.find("关") != std::string::npos &&
        settingsText.find("聊天页滚动行数") != std::string::npos &&
        settingsText.find("版本号") != std::string::npos &&
        settingsText.find("0.1.0") != std::string::npos &&
        setApp.config().scrollStep == 1;
    press(setApp, mist::Key::Down);
    const bool settingsDown = setApp.settingsSel() == 1;
    typeChar(setApp, L' ');
    const auto nfRender = mist::tui::render(setApp, W, H);
    const bool nfOn = settingsDown && setApp.nfFont() &&
        nfRender.find("\xEF\x80\x93") != std::string::npos &&
        nfRender.find("\xEF\x84\xA0") != std::string::npos &&
        mist::loadConfig().nfFont;
    press(setApp, mist::Key::Up);
    press(setApp, mist::Key::Enter);
    const bool mcpFromSettings = setApp.screen() == mist::Screen::McpSettings;
    press(setApp, mist::Key::Esc);
    const bool mcpBackToSettings = setApp.screen() == mist::Screen::Settings;
    press(setApp, mist::Key::Esc);
    const bool backHome = setApp.screen() == mist::Screen::ServerList;
    typeChar(setApp, L'i');
    press(setApp, mist::Key::Down);
    press(setApp, mist::Key::Enter);
    const bool nfOffSaved = !setApp.nfFont() && !mist::loadConfig().nfFont;
    // 聊天页滚动行数：默认 1，只能输入 1~8，Enter/Space 进入编辑
    press(setApp, mist::Key::Down);
    const bool scrollRowSelected = setApp.settingsSel() == 2;
    press(setApp, mist::Key::Enter);
    const bool scrollEditOpen = setApp.settingsEditing();
    typeChar(setApp, L'9');
    const bool scrollReject9 = setApp.settingsEditBuffer().empty();
    typeChar(setApp, L'8');
    press(setApp, mist::Key::Enter);
    const bool scrollSet8 = !setApp.settingsEditing() && setApp.config().scrollStep == 8 &&
        mist::loadConfig().scrollStep == 8;
    typeChar(setApp, L' ');
    const bool spaceEditsScroll = setApp.settingsEditing();
    typeChar(setApp, L'1');
    press(setApp, mist::Key::Enter);
    const bool scrollRestore1 = setApp.config().scrollStep == 1 && mist::loadConfig().scrollStep == 1;
    press(setApp, mist::Key::Down);
    const auto versionRowText = plainize(mist::tui::render(setApp, W, H));
    const bool versionRow = setApp.settingsSel() == 3 &&
        versionRowText.find("版本号") != std::string::npos &&
        versionRowText.find("0.1.0") != std::string::npos;
    press(setApp, mist::Key::Enter);
    const bool versionReadOnly = setApp.screen() == mist::Screen::Settings;
    const bool scrollSettingsOK = scrollRowSelected && scrollEditOpen && scrollReject9 && scrollSet8 &&
        spaceEditsScroll && scrollRestore1 && versionRow && versionReadOnly;
    const bool settingsPageOK = settingsOpen && nfOn && mcpFromSettings && mcpBackToSettings &&
        backHome && nfOffSaved && scrollSettingsOK;
    if (!settingsPageOK) {
        std::cout << "  settings detail: open=" << settingsOpen << " nfOn=" << nfOn
                  << " mcpFrom=" << mcpFromSettings << " backSettings=" << mcpBackToSettings
                  << " home=" << backHome << " nfOff=" << nfOffSaved
                  << " scroll=" << scrollSettingsOK << " sel=" << setApp.settingsSel()
                  << " step=" << setApp.config().scrollStep << std::endl;
        std::cout << "  settingsText=[" << settingsText.substr(0, 240) << "]\n";
    }
    std::cout << "settings page (I, MCP, NF font, scroll rows 1-8, version, Up/Down, Enter/Space): "
              << (settingsPageOK ? "PASS" : "FAIL") << std::endl;
    return settingsOK && copyOK && lockOK && unlockOK && containerOK && hudOK && settingsPageOK ? 0 : 1;
}
