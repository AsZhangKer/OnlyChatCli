// 内部验证 Tab 补全逻辑：走真实的「请求 → 响应 → 应用」流程
#include <cstdio>
#include <string>

#include "app.hpp"
#include "bridge.hpp"
#include "term.hpp"

using mist::App;
using mist::InputEvent;
using mist::Key;
using mist::Screen;

static void typeText(App& app, const std::wstring& s) {
    for (wchar_t c : s) {
        InputEvent ev;
        ev.key = Key::Char;
        ev.ch = c;
        app.onKey(ev);
    }
}

int main() {
    mist::Bridge bridge;
    App app(bridge);

    app.configure("127.0.0.1:1", "TabTest", "1.21.4");
    app.autoConnect();
    // 模拟已进入游戏
    app.onBackendEvent(R"({"ev":"state","value":"playing"})");

    std::printf("界面: %s\n", app.screen() == Screen::Chat ? "Chat" : "其他");

    typeText(app, L"/gamemode ");
    std::printf("输入后: [%s]\n", app.input().c_str());

    InputEvent tab;
    tab.key = Key::Tab;

    // 第一次 Tab：没有候选，应该发起请求
    app.onKey(tab);
    const unsigned id = app.completion().id;
    std::printf("Tab 后发出请求 id=%u\n", id);

    // 模拟服务器回应
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  R"({"ev":"tabcomplete","id":%u,"start":10,"length":0,)"
                  R"("matches":["survival","creative","adventure","spectator"]})",
                  id);
    app.onBackendEvent(buf);
    std::printf("响应后: [%s]  selected=%d\n", app.input().c_str(), app.completion().selected);

    // 第二次 Tab：应该切到下一个候选
    app.onKey(tab);
    std::printf("Tab#2 -> [%s]  selected=%d\n", app.input().c_str(), app.completion().selected);

    app.onKey(tab);
    std::printf("Tab#3 -> [%s]  selected=%d\n", app.input().c_str(), app.completion().selected);

    InputEvent up;
    up.key = Key::Up;
    app.onKey(up);
    std::printf("Up     -> [%s]  selected=%d\n", app.input().c_str(), app.completion().selected);

    InputEvent down;
    down.key = Key::Down;
    app.onKey(down);
    std::printf("Down   -> [%s]  selected=%d\n", app.input().c_str(), app.completion().selected);

    return 0;
}
