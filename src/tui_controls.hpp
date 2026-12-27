#pragma once
#include "app.hpp"

namespace mist::tui {

struct Control {
    std::string label;
    MouseAction action = MouseAction::Key;
    InputEvent key{};
    int value = 0;
};
inline Control button(std::string label, Key key, wchar_t ch = 0) {
    InputEvent ev{}; ev.key=key; ev.ch=ch;
    return {std::move(label),MouseAction::Key,ev};
}
inline Control action(std::string label, MouseAction what, int value = 0) {
    return {std::move(label),what,{},value};
}

// Derive the visible hint from the same event a mouse click dispatches.
inline std::string shortcutFor(const InputEvent& ev) {
    switch (ev.key) {
        case Key::Char: {
            auto ch = ev.ch;
            if (ch >= L'a' && ch <= L'z') ch = ch - L'a' + L'A';
            if (ch >= L'!' && ch <= L'~') return std::string(1, static_cast<char>(ch));
            return {};
        }
        case Key::Enter: return "Enter";
        case Key::Esc: return "Esc";
        case Key::Tab: return "Tab";
        case Key::BackTab: return "Shift+Tab";
        case Key::Up: return "↑";
        case Key::Down: return "↓";
        case Key::Left: return "←";
        case Key::Right: return "→";
        case Key::PageUp: return "PgUp";
        case Key::PageDown: return "PgDn";
        case Key::Home: return "Home";
        case Key::End: return "End";
        case Key::Backspace: return "Bksp";
        case Key::Delete: return "Del";
        case Key::F6: return "F6";
        case Key::CtrlC: return "Ctrl+C";
        case Key::CtrlD: return "Ctrl+D";
        case Key::CtrlL: return "Ctrl+L";
        case Key::CtrlU: return "Ctrl+U";
        case Key::CtrlV: return "Ctrl+V";
        case Key::CtrlW: return "Ctrl+W";
        default: return {};
    }
}

inline std::vector<Control> controlsFor(const App& app) {
    auto key=[](std::string s, Key v, wchar_t ch=0){return button(std::move(s),v,ch);};
    if (app.dialog()!=Dialog::None) return {
        key(app.dialog()==Dialog::SaveForm ? "保存" : "挂到后台",Key::Char,L'a'),
        key(app.dialog()==Dialog::SaveForm ? "舍弃" : "断开并切换",Key::Char,L'd'),key("取消",Key::Esc)};
    if (app.focus()==Focus::Right) {
        std::vector<Control> v = {key("切回前台",Key::Enter),key("回左栏",Key::Esc)};
        if (app.screen() == Screen::ServerList) v.push_back(key("MCP",Key::Char,L'm'));
        v.insert(v.end(), {key("上项",Key::Up),key("下项",Key::Down),key("退出程序",Key::CtrlC)});
        return v;
    }
    switch (app.screen()) {
    case Screen::ServerList:
        return {key("连接",Key::Enter),key("设置",Key::Char,L'i'),key("MCP",Key::Char,L'm'),key("添加",Key::Char,L'a'),key("账户",Key::Char,L'c'),
                key("编辑",Key::Char,L'e'),key("删除",Key::Char,L'd'),key("刷新",Key::Char,L'r'),
                key("后台",Key::Char,L'f'),key("退出",Key::Char,L'q'),key("上项",Key::Up),key("下项",Key::Down)};
    case Screen::ServerEdit: {
        std::vector<Control> v={key("保存",Key::Enter),key("取消",Key::F6)};
        if(app.form().focus==3) {v.push_back(key("上一版本",Key::Left));v.push_back(key("下一版本",Key::Right));v.push_back(key("后台",Key::Char,L'f'));}
        else {v.push_back(key("粘贴",Key::CtrlV));v.push_back(key("退格",Key::Backspace));v.push_back(action("屏幕键盘",MouseAction::Keyboard));}
        v.push_back(key("上字段",Key::BackTab));v.push_back(key("下字段",Key::Tab));v.push_back(key("退出程序",Key::CtrlC));return v;
    }
    case Screen::AccountList:
        if(app.accountAdding()) return {key("确认",Key::Enter),key("切换认证",Key::Tab),key("粘贴",Key::CtrlV),
            key("取消",Key::Esc),action("屏幕键盘",MouseAction::Keyboard),key("退格",Key::Backspace),key("退出程序",Key::CtrlC)};
        return {key("使用",Key::Enter),key("添加离线",Key::Char,L'a'),key("添加正版",Key::Char,L'm'),key("编辑 / 重登",Key::Char,L'e'),
                key("删除",Key::Char,L'd'),key("返回",Key::Esc),key("后台",Key::Char,L'f'),key("退出",Key::Char,L'q'),
                key("上项",Key::Up),key("下项",Key::Down)};
    case Screen::Settings:
        return {key("选择",Key::Enter),key("空格",Key::Char,L' '),key("上项",Key::Up),key("下项",Key::Down),
                key("返回",Key::Esc),key("退出程序",Key::CtrlC)};
    case Screen::McpSettings:
        if (app.mcpEnabled()) return {key("复制配置",Key::Char,L'c'),key("关闭 MCP",Key::Enter),key("返回",Key::Esc)};
        return {key("启用 MCP",Key::Enter),key("返回",Key::Esc)};
    case Screen::Chat:
        if(app.panel()==Panel::Container && app.container().open && !app.inputFocused())
            return {key("左键",Key::Enter),key("右键",Key::Char,L'x'),key("上项",Key::Up),key("下项",Key::Down),
                    key("左项",Key::Left),key("右项",Key::Right),key("详情上翻",Key::PageUp),key("详情下翻",Key::PageDown),
                    key("关闭容器",Key::Esc),key("聊天",Key::Tab),key("退出程序",Key::CtrlC)};
        if(app.panel()==Panel::PlayerList) return {key("私聊",Key::Enter),key("关闭列表",Key::Esc),key("上项",Key::Up),key("下项",Key::Down),key("退出程序",Key::CtrlC)};
        if(app.panel()==Panel::TabList) return {key("关闭 TAB 列表",Key::Esc),key("上滚",Key::Up),key("下滚",Key::Down),key("退出程序",Key::CtrlC)};
        if(app.panel()==Panel::Scoreboard) return {key("关闭计分板",Key::Esc),key("上滚",Key::Up),key("下滚",Key::Down),key("退出程序",Key::CtrlC)};
        if(app.panel()==Panel::Help) return {key("关闭帮助",Key::Esc),key("退出程序",Key::CtrlC)};
        if(app.inputFocused()) return {key("发送",Key::Enter),key("补全",Key::Tab),key("聊天操作",Key::Esc),key("粘贴",Key::CtrlV),key("历史↑",Key::Up),key("历史↓",Key::Down),key("上一候选 / 侧栏",Key::BackTab),key("光标←",Key::Left),key("光标→",Key::Right),
            key("到行首",Key::Home),key("到行尾",Key::End),key("退格",Key::Backspace),key("删除字符",Key::Delete),
            key("删前一词",Key::CtrlW),key("清空输入",Key::CtrlU),key("向上翻页",Key::PageUp),key("向下翻页",Key::PageDown),
            action("屏幕键盘",MouseAction::Keyboard),key("重绘",Key::CtrlL),key("空输入时退出",Key::CtrlD),key("退出程序",Key::CtrlC)};
        return {key("输入",Key::Enter),key("TAB列表",Key::Tab),key("计分板",Key::Char,L's'),key("Boss栏",Key::Char,L'b'),key("帮助",Key::Char,L'h'),
            key("玩家侧栏",Key::Char,L'k'),key("玩家列表",Key::Char,L'l'),
            key("挂后台",Key::Char,L'p'),key("账户",Key::Char,L'c'),key("断开",Key::Char,L'q'),key("后台栏",Key::Char,L'f'),
            key("上一行",Key::Up),key("下一行",Key::Down),key("向上翻页",Key::PageUp),key("向下翻页",Key::PageDown),
            key("粘贴",Key::CtrlV),key("删除字符",Key::Delete),action("查询状态",MouseAction::LocalCommand,0),
#ifndef MISTCRAFT_NO_LOG
            action("导出聊天",MouseAction::LocalCommand,1),
#endif
            action("清空聊天",MouseAction::LocalCommand,2),key("退出程序",Key::CtrlC)};
    }
    return {};
}

// 底栏只展示本客户端自定义的快捷键，自动过滤通用编辑/导航键
// （PgUp/PgDn/Ctrl+V/方向键等），完整操作仍可在 [菜单] 里找到。
inline std::vector<Control> bottomControlsFor(const App& app) {
    auto key=[](std::string s, Key v, wchar_t ch=0){return button(std::move(s),v,ch);};
    if (app.dialog()!=Dialog::None) {
        return {key(app.dialog()==Dialog::SaveForm ? "保存" : "挂到后台",Key::Char,L'a'),
                key(app.dialog()==Dialog::SaveForm ? "舍弃" : "断开并切换",Key::Char,L'd'),
                key("取消",Key::Esc)};
    }
    if (app.focus()==Focus::Right) {
        return {key("切回前台",Key::Enter),key("回左栏",Key::Esc)};
    }
    switch (app.screen()) {
    case Screen::ServerList:
        return {key("连接",Key::Enter),key("设置",Key::Char,L'i'),key("MCP",Key::Char,L'm'),
                key("添加",Key::Char,L'a'),key("账户",Key::Char,L'c'),key("编辑",Key::Char,L'e'),
                key("删除",Key::Char,L'd'),key("刷新",Key::Char,L'r'),key("后台",Key::Char,L'f'),
                key("退出",Key::Char,L'q')};
    case Screen::ServerEdit: {
        std::vector<Control> v={key("保存",Key::Enter),key("取消",Key::F6),
                                key("下字段",Key::Tab),key("上字段",Key::BackTab)};
        if (app.form().focus==3) {
            v.push_back(key("上一版本",Key::Left));
            v.push_back(key("下一版本",Key::Right));
        }
        return v;
    }
    case Screen::AccountList:
        if (app.accountAdding()) return {key("确认",Key::Enter),key("切换认证",Key::Tab),
            action("屏幕键盘",MouseAction::Keyboard),key("取消",Key::Esc)};
        return {key("使用",Key::Enter),key("添加离线",Key::Char,L'a'),key("添加正版",Key::Char,L'm'),
                key("编辑 / 重登",Key::Char,L'e'),key("删除",Key::Char,L'd'),key("返回",Key::Esc),
                key("后台",Key::Char,L'f'),key("退出",Key::Char,L'q')};
    case Screen::Settings:
        return {key("进入/切换",Key::Enter),key("空格",Key::Char,L' '),key("返回",Key::Esc)};
    case Screen::McpSettings:
        if (app.mcpEnabled()) return {key("复制配置",Key::Char,L'c'),key("关闭 MCP",Key::Enter),key("返回",Key::Esc)};
        return {key("启用 MCP",Key::Enter),key("返回",Key::Esc)};
    case Screen::Chat:
        if (app.panel()==Panel::Container && app.container().open && !app.inputFocused())
            return {key("左键",Key::Enter),key("右键",Key::Char,L'x'),key("关闭容器",Key::Esc),key("聊天",Key::Tab)};
        if (app.inputFocused())
            return {key("发送",Key::Enter),key("补全",Key::Tab),key("聊天操作",Key::Esc)};
        return {key("输入",Key::Enter),key("TAB列表",Key::Tab),key("计分板",Key::Char,L's'),
                key("Boss栏",Key::Char,L'b'),key("帮助",Key::Char,L'h'),key("玩家侧栏",Key::Char,L'k'),
                key("玩家列表",Key::Char,L'l'),key("挂后台",Key::Char,L'p'),key("账户",Key::Char,L'c'),
                key("断开",Key::Char,L'q'),key("右栏",Key::Char,L'f')};
    }
    return {};
}

} // namespace mist::tui
