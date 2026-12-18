// 验证账户列表：按 C 进入、选中第 0 项按 Enter 应进入正版邮箱录入
#include <cstdio>

#include "app.hpp"
#include "bridge.hpp"
#include "term.hpp"

using mist::App;
using mist::InputEvent;
using mist::Key;
using mist::Screen;

int main() {
    mist::Bridge bridge;
    App app(bridge);

    InputEvent c;
    c.key = Key::Char;
    c.ch = L'c';
    app.onKey(c);
    std::printf("按 C 后界面: %s\n", app.screen() == Screen::AccountList ? "AccountList" : "其他");

    std::printf("选中项: %d\n", app.accountSel());

    InputEvent enter;
    enter.key = Key::Enter;
    app.onKey(enter);
    std::printf("第 0 项按 Enter: adding=%d addingMs=%d\n", app.accountAdding() ? 1 : 0,
                app.accountAddingMs() ? 1 : 0);

    // 输入邮箱
    for (wchar_t ch : std::wstring(L"test@example.com")) {
        InputEvent ev;
        ev.key = Key::Char;
        ev.ch = ch;
        app.onKey(ev);
    }
    std::printf("输入后: [%s]\n", app.input().c_str());

    app.onKey(enter);
    std::printf("确认后账户数: %zu\n", app.config().accounts.size());
    if (!app.config().accounts.empty()) {
        const auto& a = app.config().accounts.back();
        std::printf("最后一个账户: %s  类型: %s\n", a.name.c_str(), a.auth.c_str());
    }

    // 测试 R 返回
    InputEvent r;
    r.key = Key::Char;
    r.ch = L'r';
    app.onKey(r);
    std::printf("按 R 后界面: %s\n", app.screen() == Screen::ServerList ? "ServerList" : "其他");

    return 0;
}
