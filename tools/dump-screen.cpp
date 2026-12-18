// 把 TUI 渲染结果转成纯文本，方便核对界面内容
#include <cstdio>
#include <string>

#include "app.hpp"
#include "bridge.hpp"
#include "term.hpp"
#include "tui.hpp"

using mist::App;
using mist::InputEvent;
using mist::Key;

static std::string stripAnsi(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '\x1b') {
            ++i;
            if (i < s.size() && s[i] == '[') {
                ++i;
                while (i < s.size() && !(s[i] >= '@' && s[i] <= '~')) ++i;
                if (i < s.size()) ++i;
            }
            continue;
        }
        out += s[i++];
    }
    return out;
}

static void key(App& app, wchar_t ch) {
    InputEvent ev;
    ev.key = Key::Char;
    ev.ch = ch;
    app.onKey(ev);
}

int main(int argc, char** argv) {
    const int w = 100, h = 30;
    mist::Bridge bridge;
    App app(bridge);
    app.setSize(w, h);

    const std::string scene = argc > 1 ? argv[1] : "accounts";

    if (scene == "accounts") {
        key(app, L'c');
    } else if (scene == "servers") {
        // 已经是服务器列表
    } else if (scene == "chat") {
        app.configure("127.0.0.1:1", "Tester", "1.21.4");
        app.autoConnect();
        app.onBackendEvent(R"({"ev":"state","value":"playing"})");
    }

    const std::string out = mist::tui::render(app, w, h);
    std::printf("%s\n", stripAnsi(out).c_str());
    return 0;
}
