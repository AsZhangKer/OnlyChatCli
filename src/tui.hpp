// Mistcraft Client —— 渲染层
//
// 每帧构造整屏内容，一次写入终端（减少系统调用、避免闪烁）。
// 所有行都严格按显示宽度截断，中文占两列这一点由 utf8.hpp 负责。
//
// 布局：整屏按 7:3 切成左右两栏。
//   左栏 —— 服务器列表 / 表单 / 账户 / 聊天（原来的全部内容）
//   右栏 —— 日期、时间、系统版本、后台服务器连接列表（常驻）
// 弹出层（保存询问、切换询问）直接覆盖在整屏中央，是 TUI 内的叠加层，
// 不涉及 Win32 窗口。
#pragma once

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "app.hpp"
#include "term.hpp"
#include "utf8.hpp"
#include "tui_controls.hpp"

namespace mist {

namespace tui {

// ── 颜色常量 ─────────────────────────────────────────────────
inline const char* kReset = "\x1b[0m";
inline const char* kBar = "\x1b[48;5;24m\x1b[97m";      // 状态栏：深蓝底白字
inline const char* kAgentBar = "\x1b[48;5;208m\x1b[30m"; // Agent 接管：橙底黑字
inline const char* kDim = "\x1b[90m";
inline const char* kAccent = "\x1b[38;5;39m";           // 强调色（青蓝）
inline const char* kOk = "\x1b[38;5;40m";
inline const char* kWarn = "\x1b[38;5;214m";
inline const char* kErr = "\x1b[38;5;203m";
inline const char* kGold = "\x1b[38;5;220m";            // 正版账户
inline const char* kGreen = "\x1b[38;5;40m";            // 离线账户
inline const char* kSel = "\x1b[48;5;238m\x1b[97m";     // 选中项
inline const char* kPanel = "\x1b[48;5;236m";           // 面板背景
inline const char* kRightBg = "\x1b[48;5;234m";         // 右栏背景

// ── NF（Nerd Font）图标 ─────────────────────────────────────
// 只在设置里打开 NF 字体后使用；全部是 BMP 私有区单列宽字符。
namespace nf {
inline constexpr const char* terminal = "\xEF\x84\xA0"; // nf-fa-terminal U+F120
inline constexpr const char* server   = "\xEF\x88\xB3"; // nf-fa-server U+F233
inline constexpr const char* users    = "\xEF\x83\x80"; // nf-fa-users U+F0C0
inline constexpr const char* cog      = "\xEF\x80\x93"; // nf-fa-cog U+F013
inline constexpr const char* plug     = "\xEF\x87\xA6"; // nf-fa-plug U+F1E6
inline constexpr const char* font     = "\xEF\x80\xB1"; // nf-fa-font U+F031
inline constexpr const char* cube     = "\xEF\x86\xB2"; // nf-fa-cube U+F1B2
inline constexpr const char* info     = "\xEF\x81\x9A"; // nf-fa-info_circle U+F05A
inline constexpr const char* heart    = "\xEF\x80\x84"; // nf-fa-heart U+F004
inline constexpr const char* food     = "\xEF\x83\xB5"; // nf-fa-cutlery U+F0F5
inline constexpr const char* wifi     = "\xEF\x87\xAB"; // nf-fa-wifi U+F1EB
inline constexpr const char* chevron  = "\xEF\x84\x85"; // nf-fa-angle_right U+F105

inline std::string icon(const App& app, const char* glyph) {
    return app.nfFont() ? std::string(glyph) : std::string();
}
inline std::string prefixed(const App& app, const char* glyph, const std::string& text) {
    return app.nfFont() ? std::string(glyph) + " " + text : text;
}
} // namespace nf

// 把字符串右侧补空格到指定显示宽度
inline std::string padRight(const std::string& s, size_t width) {
    const size_t w = display_width(s);
    if (w >= width) return s;
    return s + std::string(width - w, ' ');
}

// 截断或补齐到恰好 width 列
inline std::string fitTo(const std::string& s, size_t width) {
    if (display_width(s) > width) return truncate_to_width(s, width, true);
    return padRight(s, width);
}

// 游戏模式的显示名
inline std::string gameModeLabel(const std::string& gm) {
    if (gm == "survival" || gm == "0") return "生存";
    if (gm == "creative" || gm == "1") return "创造";
    if (gm == "adventure" || gm == "2") return "冒险";
    if (gm == "spectator" || gm == "3") return "旁观";
    return gm;
}

// ── § 格式码 → ANSI 颜色 ────────────────────────────────────
// 服务端的 MOTD 和版本名里常带 §a/§6 这类格式码，直接输出会显示成乱码文本。
inline int mcHex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline std::string mcTextToAnsi(const std::string& in) {
    static constexpr unsigned colors[] = {
        0x000000, 0x0000aa, 0x00aa00, 0x00aaaa, 0xaa0000, 0xaa00aa, 0xffaa00, 0xaaaaaa,
        0x555555, 0x5555ff, 0x55ff55, 0x55ffff, 0xff5555, 0xff55ff, 0xffff55, 0xffffff};
    constexpr auto reset = "\x1b[22;23;24;25;27;28;29;39m"; // leave the panel background intact
    auto marker = [&](size_t i) { return in.compare(i, 2, "\xc2\xa7") == 0; };
    std::string out;
    auto color = [&](unsigned rgb) {
        out += reset;
        out += "\x1b[38;2;" + std::to_string(rgb >> 16) + ";" +
               std::to_string((rgb >> 8) & 255) + ";" + std::to_string(rgb & 255) + "m";
    };
    for (size_t i = 0; i < in.size();) {
        if (in[i] == '\x1b') {
            const auto len = ansi_seq_len(in.data() + i, in.size() - i);
            if (len >= 3 && in[i+len-1] == 'm' &&
                in.substr(i+2,len-3).find_first_not_of("0123456789;:") == std::string::npos)
                out.append(in,i,len);
            i += len ? len : 1;
            continue;
        }
        if (static_cast<unsigned char>(in[i]) < 0x20 && in[i] != '\n' && in[i] != '\r') {
            if (in[i] == '\t') out += ' ';
            ++i;
            continue;
        }
        if (!marker(i) || i + 2 >= in.size()) { out += in[i++]; continue; }
        const char c0 = in[i + 2];
        const char c = c0 >= 'A' && c0 <= 'Z' ? c0 - 'A' + 'a' : c0;
        if (c == 'x') {
            size_t j = i + 3;
            unsigned rgb = 0;
            for (int n = 0; n < 6 && j + 2 < in.size() && marker(j) && mcHex(in[j+2]) >= 0; ++n, j += 3)
                rgb = (rgb << 4) | static_cast<unsigned>(mcHex(in[j+2]));
            if (j == i + 21) { color(rgb); i = j; continue; }
        }
        const int n = mcHex(c);
        if (n >= 0) color(colors[n]);
        else if (c == 'r') out += reset;
        else if (c == 'l') out += "\x1b[1m";
        else if (c == 'o') out += "\x1b[3m";
        else if (c == 'n') out += "\x1b[4m";
        else if (c == 'm') out += "\x1b[9m";
        else if (c != 'k') { out.append(in,i,2); i += 2; continue; }
        i += 3;
    }
    return out;
}

// 把 MOTD 规整成单行：保留 § 码、换行转成 " | "、压缩空格、去掉控制字符
inline std::string normalizeMcText(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size();) {
        if (in[i] == '\x1b') {
            const size_t al = ansi_seq_len(in.data() + i, in.size() - i);
            if (al > 0) {
                out.append(in, i, al);
                i += al;
                continue;
            }
            ++i;
            continue;
        }
        size_t consumed = 0;
        const uint32_t cp = utf8_decode(in.data() + i, in.size() - i, consumed);
        if (consumed == 0) break;
        if (cp == '\n' || cp == '\r') {
            out += " | ";
        } else if (cp == '\t') {
            out += ' ';
        } else if (cp < 0x20) {
            // 其他控制字符丢掉
        } else {
            out.append(in, i, consumed);
        }
        i += consumed;
    }
    // 连续空格压成一个（保留 § 码前的空格语义即可）
    std::string squeezed;
    bool lastSpace = false;
    for (char c : out) {
        if (c == ' ') {
            if (lastSpace) continue;
            lastSpace = true;
        } else {
            lastSpace = false;
        }
        squeezed += c;
    }
    while (!squeezed.empty() && squeezed.front() == ' ') squeezed.erase(squeezed.begin());
    while (!squeezed.empty() && squeezed.back() == ' ') squeezed.pop_back();
    return squeezed;
}

// ── 状态栏（左栏第一行）───────────────────────────────────────
inline std::string buildStatusBar(const App& app, int width) {
    std::string left = std::string(kBar) + " " + nf::icon(app, nf::terminal) +
                       (app.nfFont() ? " Mistcraft" : "Mistcraft") + kReset + kBar;

    auto sep = [&]() { left += std::string(kDim) + "|" + kReset + kBar; };

    const ConnState cs = app.connState();
    if (app.fg()) {
        sep();
        left += " ";
        switch (cs) {
            case ConnState::Playing: left += kOk; break;
            case ConnState::Connecting:
            case ConnState::Login: left += kWarn; break;
            case ConnState::Disconnected: left += kErr; break;
            default: left += kBar; break;
        }
        left += connStateName(cs);
        left += kReset;
        left += kBar;
        left += " ";
    }

    // 正版授权码优先占位：它比任何状态都重要，不能被聊天刷走
    if (!app.authCode().empty()) {
        sep();
        left += std::string(kWarn) + " 授权码 " + app.authCode() + " " + kReset + kBar;
        sep();
        left += " 浏览器打开 microsoft.com/link ";
    }

    if (cs == ConnState::Playing && app.fg()) {
        if (app.latency() >= 0) {
            sep();
            left += " " + nf::icon(app, nf::wifi) + (app.nfFont() ? " " : "") +
                    std::to_string(app.latency()) + "ms ";
        }
        if (!app.gameMode().empty()) {
            sep();
            left += " " + gameModeLabel(app.gameMode()) + " ";
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), " %.0f,%.0f,%.0f ", app.px(), app.py(), app.pz());
        sep();
        left += buf;
        {
            sep();
            if (app.nfFont()) {
                left += " " + std::string(nf::heart) + " HP" + std::to_string(app.health()) +
                        " " + nf::food + " FD" + std::to_string(app.food()) + " ";
            } else {
                char hb[48];
                std::snprintf(hb, sizeof(hb), " HP%d FD%d ", app.health(), app.food());
                left += hb;
            }
        }
        if (app.serverTps() > 0) {
            char tb[32];
            std::snprintf(tb, sizeof(tb), " TPS%.1f ", app.serverTps());
            sep();
            left += tb;
        }
        sep();
        left += " " + nf::icon(app, nf::users) + (app.nfFont() ? " " : "") +
                std::to_string(app.players().size()) + "人 ";
    }

    left += kReset;

    // 右侧：服务器名 / 焦点提示
    std::string right;
    if (app.focus() == Focus::Right) {
        right = " 右栏 ↑↓选择 Enter切前台 F返回 ";
    } else if (app.screen() == Screen::Chat && app.fg()) {
        right = " " + app.serverName() + " ";
    } else {
        switch (app.screen()) {
            case Screen::ServerList: right = " 服务器列表 "; break;
            case Screen::ServerEdit: right = " 编辑服务器 "; break;
            case Screen::AccountList: right = " 账户 "; break;
            case Screen::Settings: right = " 设置 "; break;
            case Screen::McpSettings: right = " MCP 设置 "; break;
            case Screen::Chat: right = " 服务器列表 "; break;
        }
    }
    const size_t lw = display_width(left);
    const size_t rw = display_width(right);
    std::string out;
    if (lw + rw > static_cast<size_t>(width)) {
        out = truncate_to_width(left, static_cast<size_t>(width), true);
    } else {
        out = left + std::string(static_cast<size_t>(width) - lw - rw, ' ') + right;
    }
    return fitTo(out, static_cast<size_t>(width));
}

inline void mouseRow(std::vector<MouseHit>* hits, int x, int y, int w, int h,
                     MouseAction action, int value = 0) {
    if (hits && w>0 && h>0) hits->push_back({x,y,w,h,action,value});
}

// ── 玩家列表侧栏 ─────────────────────────────────────────────
inline std::vector<std::string> buildPlayerPanel(const App& app, int panelW, int panelH, std::vector<MouseHit>* hits = nullptr, int x = 0, int yOffset = 0) {
    std::vector<std::string> lines;
    const size_t w = static_cast<size_t>(panelW);

    std::string title = app.nfFont()
                            ? " " + std::string(nf::users) + " 玩家 (" + std::to_string(app.players().size()) + ") "
                            : " 玩家 (" + std::to_string(app.players().size()) + ") ";
    lines.push_back(fitTo(std::string(kPanel) + kAccent + title + kReset, w));

    int shown = 0;
    const int total = static_cast<int>(app.players().size());
    const int capacity = panelH - 2;
    for (const auto& p : app.players()) {
        if (shown >= capacity) break;
        if (total > capacity && shown == capacity - 1) break;
        std::string line = " ";
        line += p.self ? kAccent : kReset;
        line += p.self ? "*" : " ";
        line += p.name;
        line += kReset;
        line += kPanel;
        std::string right;
        if (p.ping >= 0) right = std::to_string(p.ping) + "ms ";
        const size_t used = display_width(line);
        const size_t rw = display_width(right);
        line += (w > used + rw) ? std::string(w - used - rw, ' ') : std::string(1, ' ');
        line += kDim + right + kReset + kPanel;
        mouseRow(hits,x,yOffset+1+static_cast<int>(lines.size()),panelW,1,MouseAction::Player,shown);
        lines.push_back(fitTo(line, w));
        ++shown;
    }
    if (total > capacity) {
        const int rest = total - shown;
        std::string more = " …还有 " + std::to_string(rest) + " 人（L 查看全部） ";
        lines.push_back(fitTo(std::string(kPanel) + kDim + more + kReset, w));
    }
    while (static_cast<int>(lines.size()) < panelH) {
        lines.push_back(fitTo(std::string(kPanel) + kReset, w));
    }
    return lines;
}

// ── 补全面板 ─────────────────────────────────────────────────
inline std::vector<std::string> buildCompletionPanel(const App& app, int width, int limit = 5, int* first = nullptr) {
    std::vector<std::string> lines;
    const auto& c = app.completion();
    if (!c.active || c.matches.empty()) return lines;

    const int maxShow = std::clamp(limit,1,5);
    const int total = static_cast<int>(c.matches.size());
    int startIdx = 0;
    if (total > maxShow) {
        startIdx = std::max(0, c.selected - maxShow / 2);
        if (startIdx + maxShow > total) startIdx = total - maxShow;
    }
    if (first) *first = startIdx;
    const int end = std::min(total, startIdx + maxShow);

    for (int i = startIdx; i < end; ++i) {
        const bool sel = (i == c.selected);
        std::string line = " ";
        line += sel ? kSel : kPanel;
        line += " ";
        line += c.matches[static_cast<size_t>(i)];
        line += kReset;
        lines.push_back(fitTo(line, static_cast<size_t>(width)));
    }
    if (total > maxShow && limit > 5) {
        std::string more = " … 共 " + std::to_string(total) + " 项，Tab 切换 ";
        lines.push_back(fitTo(std::string(kPanel) + kDim + more + kReset,
                              static_cast<size_t>(width)));
    }
    return lines;
}

// ── 聊天内的玩家列表面板 ─────────────────────────────────────
inline std::vector<std::string> buildModalPanel(const App& app, int width, int height, std::vector<MouseHit>* hits = nullptr, int yOffset = 0) {
    std::vector<std::string> lines;
    if (app.panel() != Panel::PlayerList) return lines;

    const size_t w = static_cast<size_t>(std::max(20, width));

    auto makeLine = [&](const std::string& prefix, const std::string& body,
                        const char* bg) -> std::string {
        std::string line = bg;
        line += prefix;
        line += body;
        const size_t cur = display_width(line);
        if (cur < w) line += std::string(w - cur, ' ');
        line += kReset;
        return line;
    };

    const std::string title = "玩家列表（共 " + std::to_string(app.players().size()) + " 人）";
    lines.push_back(makeLine(" ", std::string(kAccent) + title + " ", kPanel));
    lines.push_back(makeLine(" ", std::string(kDim) + std::string(w > 4 ? w - 4 : 0, '-') + " ",
                             kPanel));

    const int limit = std::max(1, height - 3);
    const int sel = app.panelSel();
    const int total = static_cast<int>(app.players().size());
    int start = 0;
    if (total > limit && sel >= limit) start = sel - limit + 1;

    for (int i = start; i < total && i < start + limit; ++i) {
        const PlayerEntry& p = app.players()[static_cast<size_t>(i)];
        const bool selected = (i == sel);
        std::string body = p.self ? "* " : "  ";
        body += p.name;
        if (p.ping >= 0) body += "  " + std::to_string(p.ping) + "ms";
        if (p.gamemode >= 0) {
            static const char* gm[] = {"生存", "创造", "冒险", "旁观"};
            if (p.gamemode < 4) {
                body += "  ";
                body += gm[p.gamemode];
            }
        }
        if (static_cast<int>(lines.size()) < height) mouseRow(hits,0,yOffset+1+static_cast<int>(lines.size()),width,1,MouseAction::Player,i);
        lines.push_back(makeLine(selected ? " > " : "   ", body, selected ? kSel : kPanel));
    }
    if (total == 0) {
        lines.push_back(makeLine("   ", std::string(kDim) + "（暂无其他玩家）" + kReset, kPanel));
    }
    while (static_cast<int>(lines.size()) < limit + 1) {
        lines.push_back(makeLine("", "", kPanel));
    }
    lines.push_back(makeLine(" ", std::string(kDim) + "Enter 私聊    ↑↓ 选择    Esc 关闭 " + kReset,
                             kPanel));
    return lines;
}

// ── 服务端容器面板（箱子菜单等）──────────────────────────────
inline std::vector<std::string> buildContainerPanel(const App& app, int width, int height,
                                                    std::vector<MouseHit>* hits = nullptr, int x = 0, int yOffset = 0) {
    const auto& c = app.container();
    if (!c.open) return {};
    const int w = std::max(20, width);
    const int h = std::max(3, height);
    std::vector<std::string> lines;

    auto fullLine = [&](const std::string& prefix) {
        std::string line = std::string(kPanel) + prefix;
        const size_t used = display_width(line);
        if (used < static_cast<size_t>(w)) line += std::string(static_cast<size_t>(w) - used, ' ');
        return line + kReset;
    };

    const int total = static_cast<int>(c.items.size());
    const int invCount = total > 36 ? 36 : 0;
    const int containerSlots = total > 36 ? total - 36 : total;
    const int invStart = containerSlots;
    const int sel = std::clamp(c.selected, 0, std::max(0, total - 1));

    std::string title = app.nfFont()
                            ? " " + std::string(nf::cube) + " 容器: " + (c.title.empty() ? std::string("菜单") : c.title)
                            : " 容器: " + (c.title.empty() ? std::string("菜单") : c.title);
    title += "  [" + std::to_string(sel + 1) + "/" + std::to_string(std::max(1, total)) + "]";
    lines.push_back(fullLine(std::string(kAccent) + title + kReset + kPanel));

    struct CRow {
        int start = -1;
        int count = 0;
        std::string label;
    };
    const int narrowBlock = 4;
    const int detailReserve = h >= 14 ? 4 : (h >= 9 ? 2 : 1);
    const bool grid = w >= 45;

    if (grid) {
        std::vector<CRow> rows;
        for (int start = 0; start < containerSlots; start += 9)
            rows.push_back({start, std::min(9, containerSlots - start), {}});
        if (invCount > 0) {
            rows.push_back({-1, 0, "背包"});
            for (int start = invStart; start < total; start += 9)
                rows.push_back({start, std::min(9, total - start), {}});
        }
        auto rowOf = [&](int slot) {
            for (int i = 0; i < static_cast<int>(rows.size()); ++i)
                if (rows[static_cast<size_t>(i)].start >= 0 && slot >= rows[static_cast<size_t>(i)].start &&
                    slot < rows[static_cast<size_t>(i)].start + rows[static_cast<size_t>(i)].count) return i;
            return 0;
        };
        const int maxGrid = std::max(1, h - 1 - detailReserve);
        int firstRow = 0;
        if (static_cast<int>(rows.size()) > maxGrid) {
            const int sr = rowOf(sel);
            firstRow = std::clamp(sr - maxGrid / 2, 0, static_cast<int>(rows.size()) - maxGrid);
        }
        const int cellW = std::max(4, w / 9);
        const int lastRow = std::min(static_cast<int>(rows.size()), firstRow + maxGrid);
        for (int ri = firstRow; ri < lastRow; ++ri) {
            const CRow& row = rows[static_cast<size_t>(ri)];
            if (row.start < 0) {
                lines.push_back(fullLine(std::string(kDim) + " " + row.label + kReset + kPanel));
                continue;
            }
            std::string line = kPanel;
            for (int col = 0; col < row.count; ++col) {
                const int slot = row.start + col;
                const ContainerItem& it = c.items[static_cast<size_t>(slot)];
                std::string label = it.present
                    ? (!it.name.empty() ? it.name
                                        : (!it.item.empty() ? it.item : "#" + std::to_string(it.id)))
                    : std::string("·");
                if (it.present && it.count > 1) label += "x" + std::to_string(it.count);
                label = truncate_to_width(label, static_cast<size_t>(std::max(1, cellW - 1)), true);
                const std::string cell = padRight(" " + label, static_cast<size_t>(cellW));
                if (slot == sel) {
                    line += kSel;
                    line += cell;
                    line += kReset;
                    line += kPanel;
                } else {
                    line += cell;
                }
                if (hits) mouseRow(hits, x + col * cellW, yOffset + 1 + static_cast<int>(lines.size()),
                                   cellW, 1, MouseAction::ContainerSlot, slot);
            }
            const size_t used = display_width(line);
            if (used < static_cast<size_t>(w)) line += std::string(static_cast<size_t>(w) - used, ' ');
            lines.push_back(line + kReset);
        }
    } else {
        const int maxItems = std::max(1, h - 1 - std::max(detailReserve, narrowBlock));
        int first = 0;
        if (total > maxItems) first = std::clamp(sel - maxItems / 2, 0, total - maxItems);
        const int last = std::min(total, first + maxItems);
        for (int slot = first; slot < last; ++slot) {
            const ContainerItem& it = c.items[static_cast<size_t>(slot)];
            std::string body = " " + std::to_string(slot) + ". ";
            if (it.present) {
                body += !it.name.empty() ? it.name : (!it.item.empty() ? it.item : "#" + std::to_string(it.id));
                if (it.count > 1) body += " x" + std::to_string(it.count);
            } else {
                body += "·";
            }
            body = truncate_to_width(body, static_cast<size_t>(std::max(1, w - 1)), true);
            body = padRight(body, static_cast<size_t>(std::max(1, w - 1)));
            if (slot == sel) lines.push_back(std::string(kSel) + body + kReset);
            else lines.push_back(std::string(kPanel) + body + kReset);
            if (hits) mouseRow(hits, x, yOffset + 1 + static_cast<int>(lines.size()),
                               w, 1, MouseAction::ContainerSlot, slot);
        }
    }

    std::vector<std::pair<const char*, std::string>> detail;
    auto pushWrapped = [&](const char* style, const std::string& text, const std::string& prefix) {
        const int availInt = std::max(4, w - 2 - static_cast<int>(display_width(prefix)));
        const size_t avail = static_cast<size_t>(availInt);
        for (const auto& part : wrap_to_width(text, avail)) detail.emplace_back(style, prefix + part);
    };
    const ContainerItem* item = (total > 0 && sel >= 0 && sel < total && c.items[static_cast<size_t>(sel)].present)
                                    ? &c.items[static_cast<size_t>(sel)] : nullptr;
    if (!item) {
        detail.emplace_back(kDim, " 槽位 " + std::to_string(sel) + " · 空");
    } else {
        const std::string itemKey = !item->item.empty() ? item->item : "ID " + std::to_string(item->id);
        detail.emplace_back(kAccent, " 槽位 " + std::to_string(sel) + " · " + itemKey +
                                         " · 数量 " + std::to_string(item->count));
        if (!item->name.empty()) {
            pushWrapped("\x1b[38;5;255m", item->name, " 名称: ");
        }
        for (const auto& d : item->details) pushWrapped(kDim, d, " ");
        if (!item->lore.empty()) {
            detail.emplace_back(kDim, " Lore:");
            for (const auto& l : item->lore) pushWrapped("\x1b[38;5;252m", l, " ");
        }
    }

    const int avail = h - static_cast<int>(lines.size());
    if (avail > 0) {
        const int maxScroll = std::max(0, static_cast<int>(detail.size()) - avail);
        const int start = std::clamp(c.detailScroll, 0, maxScroll);
        for (int i = start; i < static_cast<int>(detail.size()) && i < start + avail; ++i) {
            const auto& [style, text] = detail[static_cast<size_t>(i)];
            std::string line = std::string(kPanel) + style + text;
            const size_t used = display_width(line);
            if (used < static_cast<size_t>(w)) line += std::string(static_cast<size_t>(w) - used, ' ');
            lines.push_back(line + kReset);
        }
    }
    while (static_cast<int>(lines.size()) < h) lines.push_back(fullLine(""));
    if (static_cast<int>(lines.size()) > h) lines.resize(static_cast<size_t>(h));
    return lines;
}

// ── 通用：把带样式的行居中/包窗口 ─────────────────────────────
inline std::string centerStyledLine(const std::string& line, size_t width) {
    std::string t = line;
    if (display_width(t) > width) t = truncate_to_width(t, width, true);
    const size_t w = display_width(t);
    if (w >= width) return t + kReset;
    const size_t left = (width - w) / 2;
    return std::string(left, ' ') + t + std::string(width - left - w, ' ') + kReset;
}

inline std::vector<std::string> styledWrapped(const std::string& raw, size_t width) {
    if (raw.empty()) return {};
    return wrap_to_width(mcTextToAnsi(raw), std::max<size_t>(1, width));
}

inline std::vector<std::string> windowLines(const std::vector<std::string>& all,
                                            int height, int offset) {
    const int h = std::max(1, height);
    const int total = static_cast<int>(all.size());
    const int start = std::clamp(offset, 0, std::max(0, total - h));
    std::vector<std::string> out;
    out.reserve(static_cast<size_t>(h));
    for (int i = 0; i < h && start + i < total; ++i)
        out.push_back(all[static_cast<size_t>(start + i)]);
    while (static_cast<int>(out.size()) < h)
        out.emplace_back();
    return out;
}

// ── 完整 TAB 列表（服务端原样：header + 成员显示名 + footer）────
inline std::vector<std::string> buildTabPanel(const App& app, int width, int height) {
    const int w = std::max(20, width);
    const int h = std::max(3, height);
    std::vector<std::string> out;

    auto header = styledWrapped(app.tabHeaderAnsi(), static_cast<size_t>(std::max(1, w - 2)));
    auto footer = styledWrapped(app.tabFooterAnsi(), static_cast<size_t>(std::max(1, w - 2)));

    std::vector<const PlayerEntry*> entries;
    for (const auto& p : app.players()) {
        if (!p.listed) continue;
        entries.push_back(&p);
    }

    // Reserve room for header/footer and one blank separator when possible.
    int hdrH = std::min<int>(static_cast<int>(header.size()), std::max(0, h / 3));
    int ftrH = std::min<int>(static_cast<int>(footer.size()), std::max(0, h / 3));
    if (hdrH + ftrH > h - 1) {
        if (hdrH > h / 2) hdrH = h / 2;
        ftrH = std::min(ftrH, std::max(0, h - 1 - hdrH));
    }
    const bool hdrGap = hdrH > 0 && h - hdrH - ftrH > 1;
    const bool ftrGap = ftrH > 0 && h - hdrH - ftrH - (hdrGap ? 1 : 0) > 1;
    const int fixed = hdrH + ftrH + (hdrGap ? 1 : 0) + (ftrGap ? 1 : 0);
    const int rows = std::max(1, h - fixed);

    for (int i = 0; i < hdrH; ++i)
        out.push_back(centerStyledLine(header[static_cast<size_t>(i)], static_cast<size_t>(w)));
    if (hdrGap) out.push_back(std::string(static_cast<size_t>(w), ' '));
    if (entries.empty()) {
        out.push_back(centerStyledLine(std::string(kDim) + "(空)" + kReset, static_cast<size_t>(w)));
    } else {
        const int total = static_cast<int>(entries.size());
        int cols = std::min(4, std::max(1, (total + rows - 1) / rows));
        // when scrolling is needed (more than 4*rows players) keep 4 columns
        if (total > rows * 4) cols = 4;
        const int colRows = std::max(1, (total + cols - 1) / cols);

        // build styled cell texts once
        std::vector<std::string> cells;
        cells.reserve(entries.size());
        size_t maxNatural = 4;
        for (const PlayerEntry* p : entries) {
            std::string base = !p->displayAnsi.empty() ? p->displayAnsi
                                                      : (!p->display.empty() ? p->display : p->name);
            std::string txt = mcTextToAnsi(base);
            if (p->ping >= 0) {
                txt += std::string(kDim) + " " + std::to_string(p->ping) + "ms" + kReset;
            }
            maxNatural = std::max(maxNatural, display_width(txt));
            cells.push_back(std::move(txt));
        }
        const int gap = cols > 1 ? 2 : 0;
        const int maxCell = std::max(4, (w - gap * (cols - 1)) / cols);
        const int cellW = std::min<int>(maxCell, std::max<int>(6, static_cast<int>(maxNatural)));
        const int gridW = cols * cellW + gap * (cols - 1);
        const int leftPad = std::max(0, (w - gridW) / 2);
        const int maxScroll = std::max(0, colRows - rows);
        const int rowOff = std::clamp(app.panelSel(), 0, maxScroll);
        for (int r = 0; r < rows; ++r) {
            const int rr = rowOff + r;
            if (rr >= colRows) break;
            std::string line(static_cast<size_t>(leftPad), ' ');
            for (int c = 0; c < cols; ++c) {
                const int idx = c * colRows + rr;
                std::string cell;
                if (idx < total)
                    cell = truncate_to_width(cells[static_cast<size_t>(idx)], static_cast<size_t>(cellW), true);
                line += fitTo(cell, static_cast<size_t>(cellW));
                if (c + 1 < cols) line += std::string(static_cast<size_t>(gap), ' ');
            }
            out.push_back(fitTo(line, static_cast<size_t>(w)) + kReset);
        }
    }
    if (!entries.empty()) {
        const int footerNeed = ftrH + (ftrGap ? 1 : 0);
        while (static_cast<int>(out.size()) + footerNeed < h)
            out.emplace_back(std::string(static_cast<size_t>(w), ' '));
    }
    if (ftrGap) out.push_back(std::string(static_cast<size_t>(w), ' '));
    for (int i = 0; i < ftrH; ++i)
        out.push_back(centerStyledLine(footer[static_cast<size_t>(i)], static_cast<size_t>(w)));

    // height is enforced by the caller; pad/truncate here so panels look even
    // when scrolled entries don't fill the screen.
    if (static_cast<int>(out.size()) > h) out.resize(static_cast<size_t>(h));
    while (static_cast<int>(out.size()) < h)
        out.emplace_back(std::string(static_cast<size_t>(w), ' '));
    return out;
}

// ── 计分板面板（默认收起，S 打开；无计分板显示 (空)）──────────
inline std::vector<std::string> buildScoreboardPanel(const App& app, int width, int height) {
    const int w = std::max(20, width);
    const int h = std::max(3, height);
    const auto& sb = app.scoreboard();
    std::vector<std::string> all;
    if (!sb.present || (sb.titleAnsi.empty() && sb.title.empty() && sb.entries.empty())) {
        all.push_back(centerStyledLine(std::string(kDim) + "(空)" + kReset, static_cast<size_t>(w)));
    } else {
        const auto titleLines = styledWrapped(sb.titleAnsi.empty() ? sb.title : sb.titleAnsi,
                                              static_cast<size_t>(std::max(1, w - 4)));
        for (const auto& t : titleLines)
            all.push_back(centerStyledLine(t, static_cast<size_t>(w)));
        const size_t inner = static_cast<size_t>(std::max(8, w - 4));
        for (const auto& row : sb.entries) {
            std::string left = mcTextToAnsi(row.textAnsi.empty() ? row.text : row.textAnsi);
            std::string right = row.hideNumber ? std::string()
                                               : mcTextToAnsi(row.valueAnsi.empty() ? row.valueText : row.valueAnsi);
            const size_t rw = display_width(right);
            const size_t lw = display_width(left);
            if (lw + rw + 1 > inner && lw > 0) {
                const size_t keep = inner > rw + 1 ? inner - rw - 1 : 1;
                left = truncate_to_width(left, keep, true);
            }
            const size_t used = display_width(left) + rw;
            std::string line = " " + left;
            if (used < inner) line += std::string(inner - used, ' ');
            line += right + " ";
            all.push_back(centerStyledLine(line, static_cast<size_t>(w)));
        }
    }
    return windowLines(all, h, app.panelSel());
}

// ── BossBar 固定顶部区域（默认隐藏，B 打开；多条上下堆叠）──────
inline std::vector<std::string> buildBossbarLines(const App& app, int width) {
    const int w = std::max(20, width);
    const auto& bars = app.bossbars();
    std::vector<std::string> all;
    if (bars.empty()) {
        all.push_back(centerStyledLine(std::string(kDim) + "(空)" + kReset, static_cast<size_t>(w)));
    } else {
        static constexpr int palette[7][3] = {
            {255, 85, 255}, {85, 85, 255}, {255, 85, 85}, {85, 255, 85},
            {255, 255, 85}, {170, 0, 170}, {255, 255, 255}};
        for (size_t bi = 0; bi < bars.size(); ++bi) {
            const BossBarEntry& bar = bars[bi];
            const auto titleLines = styledWrapped(bar.titleAnsi.empty() ? bar.title : bar.titleAnsi,
                                                  static_cast<size_t>(std::max(1, w - 2)));
            for (const auto& t : titleLines)
                all.push_back(centerStyledLine(t, static_cast<size_t>(w)));
            const double pct = std::clamp(bar.health, 0.0, 1.0);
            const bool showPct = w >= 24;
            const int labelW = showPct ? 5 : 0;
            const int barW = std::max(8, w - 8);
            const int filled = std::clamp(static_cast<int>(pct * barW + 0.5), 0, barW);
            const int ci = std::clamp(bar.color, 0, 6);
            const int r = palette[ci][0], g = palette[ci][1], b = palette[ci][2];
            std::string line = std::string(static_cast<size_t>(std::max(0, (w - barW - labelW) / 2)), ' ');
            const int segs = bar.overlay == 1 ? 6 : bar.overlay == 2 ? 10 : bar.overlay == 3 ? 12
                           : bar.overlay == 4 ? 20 : 0;
            for (int col = 0; col < barW; ++col) {
                bool notch = false;
                if (segs > 1) {
                    for (int k = 1; k < segs; ++k) {
                        if (col == (k * barW) / segs) { notch = true; break; }
                    }
                }
                if (notch) {
                    line += "\x1b[48;5;235m ";
                } else if (col < filled) {
                    line += "\x1b[48;2;" + std::to_string(r) + ";" + std::to_string(g) + ";" +
                            std::to_string(b) + "m ";
                } else {
                    line += "\x1b[48;5;236m ";
                }
            }
            line += kReset;
            if (showPct) {
                char buf[24];
                std::snprintf(buf, sizeof(buf), " %3d%%", static_cast<int>(pct * 100.0 + 0.5));
                line += std::string(kDim) + buf + kReset;
            }
            all.push_back(fitTo(line, static_cast<size_t>(w)));
            if (bi + 1 < bars.size()) all.emplace_back();
        }
    }
    return all;
}

// ── 帮助面板 ─────────────────────────────────────────────────
inline std::vector<std::string> buildHelpPanel(const App& app, int width, int height) {
    std::vector<std::string> lines;
    const std::vector<std::pair<std::string, std::string>> items = {
        {"Esc", "脱离聊天框焦点，之后单键快捷键才生效"},
        {"Tab", "聚焦时补全；失焦时打开/关闭完整 TAB 列表"},
        {"Enter", "发送；失焦时回到聊天输入框"},
        {"↑ / ↓", "补全面板里切换候选（同时填入）；否则翻历史 / 面板滚动"},
        {"Tab（补全中）", "把下一项直接填进输入框，可连续按"},
        {"空格", "普通字符，不会触发补全"},
        {"Ctrl+V", "粘贴剪贴板（输入行上右键也可以粘贴）"},
        {"← / → / Home / End", "移动输入光标"},
        {"Ctrl+U / Ctrl+W", "清空输入 / 删除前一个词"},
        {"S", "打开或关闭计分板（失焦时，无计分板显示 (空)）"},
        {"B", "打开或关闭顶部 BossBar 区域（失焦时，压缩聊天区高度）"},
        {"K", "玩家侧栏（焦点不在输入框时）"},
        {"L", "完整玩家列表（焦点不在输入框时）"},
        {"H", "打开或关闭本帮助（焦点不在输入框时）"},
        {"容器菜单", "方向键选择，Enter 左键，X 右键，PgUp/PgDn 翻详情，Esc 关闭；鼠标可直接左右键点击"},
        {"C", "账户管理（连接保持）"},
        {"P", "挂后台，回服务器列表（连接保持）"},
        {"Q / R", "退出当前服务器（断开连接）"},
        {"F", "把焦点切到右侧栏"},
        {"", ""},
        {"列表页按键", ""},
        {"A / E / D", "添加 / 编辑 / 删除"},
        {"C / Q", "账户 / 退出客户端"},
        {"R", "刷新所有服务器的状态"},
        {"R（账户页）", "返回服务器列表"},
        {"", ""},
        {"本地命令（! 开头）", ""},
        {"!connect <地址>[:端口]", "连接服务器"},
        {"!disconnect", "断开当前连接"},
        {"!version <版本>", "设置目标协议版本"},
        {"!name <用户名>", "设置登录用户名"},
        {"!auth <offline|microsoft>", "选择认证方式"},
        {"!ping", "查询服务器状态（不登录）"},
        {"!msg <玩家> <内容>", "发送私聊"},
#ifndef MISTCRAFT_NO_LOG
        {"!export", "导出聊天记录到配置目录"},
#endif
        {"!clear", "清空聊天记录"},
        {"!help", "打开本帮助"},
        {"!quit", "退出客户端"},
        {"", ""},
        {"服务器指令", "直接以 / 开头，例如 /list /help /spawn"}};

    lines.push_back(fitTo(std::string(kPanel) + kAccent +
                              nf::prefixed(app, nf::info, "帮助 —— 按 H 或 Esc 关闭 ") + kReset,
                         static_cast<size_t>(width)));
    for (const auto& [k, v] : items) {
        if (static_cast<int>(lines.size()) >= height - 1) break;
        std::string line = std::string(kPanel) + "  ";
        line += kOk;
        line += k;
        line += kReset;
        line += kPanel;
        if (!v.empty()) {
            const size_t kw = display_width(k);
            const size_t target = 26;
            if (kw < target) line += std::string(target - kw, ' ');
            else line += " ";
            line += kDim;
            line += v;
        }
        line += kReset;
        lines.push_back(fitTo(line, static_cast<size_t>(width)));
    }
    return lines;
}

// ── 输入行 ───────────────────────────────────────────────────
inline std::string buildInputLine(const App& app, int width, size_t* inputStart = nullptr) {
    if (!app.fg()) {
        return fitTo(std::string(kDim) + "  没有打开的服务器" + kReset,
                     static_cast<size_t>(width));
    }
    const std::string& in = app.input();
    const size_t cursor = app.cursor();
    const bool focused = app.inputFocused();

    const std::string prompt = app.nfFont() ? std::string(nf::chevron) + " " : std::string("> ");
    const size_t promptW = display_width(prompt);
    const size_t avail = (width > static_cast<int>(promptW + 1))
                             ? static_cast<size_t>(width) - promptW
                             : 1;

    const size_t leftW = display_width(in.substr(0, cursor));
    size_t skipW = 0;
    if (leftW >= avail) skipW = leftW - avail + 1;

    size_t start = 0, skipped = 0;
    while (start < cursor && skipped < skipW) {
        size_t consumed = 0;
        const auto cp = utf8_decode(in.data()+start,in.size()-start,consumed);
        if (!consumed) break;
        start += consumed;
        skipped += static_cast<size_t>(cp_width(cp));
    }
    if (inputStart) *inputStart = start;
    const std::string shown = in.substr(start);
    const size_t shownLeft = leftW - std::min(leftW,skipped);
    std::string before;
    std::string after;
    {
        size_t i = 0;
        size_t w = 0;
        const size_t n = shown.size();
        while (i < n && w < shownLeft) {
            const size_t al = ansi_seq_len(shown.data() + i, n - i);
            if (al > 0) {
                before.append(shown, i, al);
                i += al;
                continue;
            }
            size_t consumed = 0;
            const uint32_t cp = utf8_decode(shown.data() + i, n - i, consumed);
            if (consumed == 0) break;
            before.append(shown, i, consumed);
            w += static_cast<size_t>(cp_width(cp));
            i += consumed;
        }
        after = shown.substr(i);
    }

    std::string cursorChar = " ";
    if (!after.empty()) {
        const size_t al = ansi_seq_len(after.data(), after.size());
        if (al == 0) {
            size_t consumed = 0;
            utf8_decode(after.data(), after.size(), consumed);
            if (consumed > 0) {
                cursorChar = after.substr(0, consumed);
                after.erase(0, consumed);
            }
        }
    }

    std::string line = std::string(focused ? kAccent : kDim) + prompt + kReset;
    line += before;
    if (focused) {
        line += "\x1b[7m";
        line += cursorChar;
        line += "\x1b[0m";
    } else {
        line += cursorChar;
    }
    line += after;
    if (!focused) {
        // 失焦时明确告诉用户为什么打字没反应
        const std::string hint = "  [Enter 回到输入框]";
        const size_t used = display_width(line);
        const size_t hw = display_width(hint);
        if (used + hw < static_cast<size_t>(width)) {
            line += std::string(static_cast<size_t>(width) - used - hw, ' ');
            line += std::string(kDim) + hint + kReset;
        }
    }
    return fitTo(line, static_cast<size_t>(width));
}

// 认证方式的显示名
inline std::string authLabel(const std::string& auth) {
    if (auth == "microsoft") return "正版";
    return "离线";
}

// ── 界面一：服务器列表（左栏）────────────────────────────────
inline std::vector<std::string> renderServerList(const App& app, int width, int height, std::vector<MouseHit>* hits = nullptr) {
    const size_t w = static_cast<size_t>(std::max(40, width));
    std::vector<std::string> lines;

    auto pad = [&](const std::string& s) -> std::string {
        std::string t = s;
        const size_t cur = display_width(t);
        if (cur < w) t += std::string(w - cur, ' ');
        return t + kReset;
    };

    lines.push_back(buildStatusBar(app, width));

    {
        std::string t = std::string(kPanel) + kAccent + "  " +
                        nf::prefixed(app, nf::server, "服务器列表");
        const std::string r = "共 " + std::to_string(app.config().servers.size()) + " 个  ";
        const size_t lw = display_width(t);
        const size_t rw = display_width(r);
        if (lw + rw < w) t += std::string(w - lw - rw, ' ') + r;
        lines.push_back(pad(t + kReset));
    }
    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));

    const int reservedBottom = 2;   // 分隔线 + 当前账户行
    const int rows = std::max(2, height - static_cast<int>(lines.size()) - reservedBottom);
    const int perItem = 2;
    const int canShow = rows / perItem;
    const auto& servers = app.config().servers;
    const int total = static_cast<int>(servers.size());
    int start = 0;
    if (total > canShow && app.serverSel() >= canShow) start = app.serverSel() - canShow + 1;

    if (total == 0) {
        lines.push_back(pad(std::string(kPanel) + kDim + "   还没有添加服务器" + kReset));
        lines.push_back(pad(std::string(kPanel) + kDim + "   按 A 添加一个服务器" + kReset));
        while (static_cast<int>(lines.size()) < height - reservedBottom) {
            lines.push_back(pad(std::string(kPanel) + kReset));
        }
    } else {
        for (int i = 0; i < canShow; ++i) {
            const int idx = start + i;
            if (idx >= total) {
                lines.push_back(pad(std::string(kPanel) + kReset));
                lines.push_back(pad(std::string(kPanel) + kReset));
                continue;
            }
            const ServerEntry& s = servers[static_cast<size_t>(idx)];
            const bool sel = (idx == app.serverSel());
            const std::string name = s.name.empty() ? s.host : s.name;
            const std::string addr = s.host + ":" + std::to_string(s.port);
            const ServerStatus* st = app.statusFor(s);

            // 第一行：名称 + 地址 + 版本
            std::string l1 = sel ? "  > " : "    ";
            l1 += sel ? kSel : kPanel;
            l1 += name;
            const size_t colAddr = 26;
            if (display_width(l1) < colAddr) l1 += std::string(colAddr - display_width(l1), ' ');
            else l1 += " ";
            l1 += std::string(kDim) + addr + kReset + (sel ? kSel : kPanel);
            // 版本右对齐（服务端版本名常带 § 格式码，先转 ANSI 再截断）
            std::string ver = s.version.empty() ? "auto" : s.version;
            if (st && st->ok && !st->version.empty()) ver = st->version;
            std::string verAnsi = mcTextToAnsi(normalizeMcText(ver));
            const size_t maxVerW = 18;
            if (display_width(verAnsi) > maxVerW) {
                verAnsi = truncate_to_width(verAnsi, maxVerW, true);
            }
            const size_t used = display_width(l1);
            const size_t vw = display_width(verAnsi);
            if (used + vw + 2 < w) {
                l1 += std::string(w - used - vw - 2, ' ') + verAnsi + kReset + (sel ? kSel : kPanel);
            } else {
                l1 += " " + verAnsi + kReset + (sel ? kSel : kPanel);
            }
            mouseRow(hits,0,static_cast<int>(lines.size()),width,2,MouseAction::Server,idx);
            lines.push_back(pad(l1));

            // 第二行：MOTD（多行压成一行，§ 码转颜色）+ 人数 + 延迟
            std::string l2 = "    ";
            l2 += sel ? kSel : kPanel;
            std::string motd;
            std::string tail;
            if (st && st->ok) {
                motd = st->motd.empty() ? std::string("(无 MOTD)") : st->motd;
                tail = std::to_string(st->online) + "/" + std::to_string(st->maxPlayers);
                if (st->latency >= 0) tail += "  " + std::to_string(st->latency) + "ms";
            } else if (st && st->pending) {
                motd = "查询中…";
            } else {
                motd = "R 查询状态";
            }
            const size_t tailW = display_width(tail);
            const size_t room = (w > display_width(l2) + tailW + 2)
                                    ? w - display_width(l2) - tailW - 2
                                    : 3;
            std::string motdAnsi = mcTextToAnsi(normalizeMcText(motd));
            if (display_width(motdAnsi) > room) {
                motdAnsi = truncate_to_width(motdAnsi, room, true);
            }
            l2 += motdAnsi + kReset + (sel ? kSel : kPanel);
            const size_t used2 = display_width(l2);
            if (used2 + tailW < w) l2 += std::string(w - used2 - tailW, ' ') + kOk + tail + kReset;
            lines.push_back(pad(l2));
        }
        while (static_cast<int>(lines.size()) < height - reservedBottom) {
            lines.push_back(pad(std::string(kPanel) + kReset));
        }
    }

    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));
    {
        std::string acct = std::string(kPanel) + " 当前账户 ";
        const Account* a = nullptr;
        for (const auto& acc : app.config().accounts) {
            if (acc.name == app.username() && acc.auth == app.authMode()) { a = &acc; break; }
        }
        const bool ms = (app.authMode() == "microsoft");
        acct += ms ? kGold : kGreen;
        acct += app.username();
        acct += kReset;
        acct += kPanel;
        acct += "（";
        acct += authLabel(app.authMode());
        acct += "）";
        if (a && ms && !a->loggedIn) acct += std::string(kWarn) + " 未登录" + kReset + kPanel;
        if (!app.loginState().empty()) {
            acct += std::string(kDim) + "   " + app.loginState() + kReset + kPanel;
        }
        lines.push_back(pad(acct + kReset));
    }

    while (static_cast<int>(lines.size()) > height) lines.pop_back();
    while (static_cast<int>(lines.size()) < height) {
        lines.push_back(pad(std::string(kPanel) + kReset));
    }
    return lines;
}

// ── 界面二：服务器编辑表单（左栏）────────────────────────────
inline std::vector<std::string> renderServerEdit(const App& app, int width, int height, std::vector<MouseHit>* hits = nullptr) {
    const size_t w = static_cast<size_t>(std::max(40, width));
    std::vector<std::string> lines;
    const ServerForm& f = app.form();

    auto pad = [&](const std::string& s) -> std::string {
        std::string t = s;
        const size_t cur = display_width(t);
        if (cur < w) t += std::string(w - cur, ' ');
        return t + kReset;
    };

    lines.push_back(buildStatusBar(app, width));

    const std::string title = (f.editIndex >= 0) ? "编辑服务器" : "添加服务器";
    lines.push_back(pad(std::string(kPanel) + kAccent + "  " + title + "  " + kReset));
    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));

    const int topPad = std::max(0, (height - 12) / 2);
    for (int i = 0; i < topPad; ++i) lines.push_back(pad(std::string(kPanel) + kReset));

    auto field = [&](int idx, const std::string& label, const std::string& value,
                     const std::string& hintText) {
        if (static_cast<int>(lines.size()) < height) mouseRow(hits,0,static_cast<int>(lines.size()),width,1,MouseAction::FormField,idx);
        const bool focused = (f.focus == idx);
        std::string line = std::string(focused ? kSel : kPanel);
        line += "    ";
        line += label;
        const size_t labelW = 8;
        if (display_width(line) < 4 + labelW)
            line += std::string(4 + labelW - display_width(line), ' ');
        line += "[ ";
        line += value;
        if (focused) line += "_";
        line += " ]";
        if (!hintText.empty()) {
            line += "   ";
            line += std::string(kDim);
            line += hintText;
        }
        lines.push_back(pad(line + kReset));
    };

    const std::string verText = "< " + (f.version.empty() ? std::string("auto") : f.version) + " >";
    field(0, "名称", f.name, "");
    field(1, "地址", f.host, "域名或 IP");
    field(2, "端口", f.port, "默认 25565");
    field(3, "版本", verText, "←→ 切换");

    if (!app.loginState().empty()) {
        lines.push_back(pad(std::string(kPanel) + std::string(kErr) + "   " + app.loginState() +
                            kReset));
    }

    while (static_cast<int>(lines.size()) < height - 1) {
        lines.push_back(pad(std::string(kPanel) + kReset));
    }
    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));
    {
        std::string state = std::string(kPanel) + kDim + " ";
        state += app.loginState().empty() ? "Enter 保存后回到服务器列表" : app.loginState();
        lines.push_back(pad(state + kReset));
    }
    while (static_cast<int>(lines.size()) > height) lines.pop_back();
    while (static_cast<int>(lines.size()) < height) {
        lines.push_back(pad(std::string(kPanel) + kReset));
    }
    return lines;
}

// ── 界面三：账户列表（左栏）──────────────────────────────────
inline std::vector<std::string> renderAccountList(const App& app, int width, int height, std::vector<MouseHit>* hits = nullptr) {
    const size_t w = static_cast<size_t>(std::max(40, width));
    std::vector<std::string> lines;

    auto pad = [&](const std::string& s) -> std::string {
        std::string t = s;
        const size_t cur = display_width(t);
        if (cur < w) t += std::string(w - cur, ' ');
        return t + kReset;
    };

    lines.push_back(buildStatusBar(app, width));
    {
        std::string t = std::string(kPanel) + kAccent + "  " +
                        nf::prefixed(app, nf::users, "账户");
        const std::string r = "共 " + std::to_string(app.config().accounts.size()) + " 个  ";
        const size_t lw = display_width(t);
        const size_t rw = display_width(r);
        if (lw + rw < w) t += std::string(w - lw - rw, ' ') + r;
        lines.push_back(pad(t + kReset));
    }
    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));

    const int reservedBottom = 2;   // 分隔线 + 输入/状态行
    const int rows = std::max(2, height - static_cast<int>(lines.size()) - reservedBottom);
    const int perItem = 2;
    const int canShow = std::max(1, rows / perItem);
    const auto& accounts = app.config().accounts;
    const int total = static_cast<int>(accounts.size());
    int start = 0;
    if (total > canShow && app.accountSel() >= canShow) start = app.accountSel() - canShow + 1;

    // 列表区先攒到独立容器，最后严格裁成 rows 行。
    // 之前直接把提示行也 push 进 lines，账户删光时会多出两行，
    // 把最底下的输入行挤掉（按 A 看不到输入框）——这里彻底避免。
    std::vector<std::string> list;
    if (total == 0) {
        list.push_back(pad(std::string(kPanel) + kDim + "   还没有账户" + kReset));
        list.push_back(pad(std::string(kPanel) + kDim + "   按 A 添加离线账户，按 M 添加正版账户" +
                            kReset));
    }
    for (int i = 0; i < canShow; ++i) {
        const int idx = start + i;
        if (idx >= total) {
            list.push_back(pad(std::string(kPanel) + kReset));
            list.push_back(pad(std::string(kPanel) + kReset));
            continue;
        }
        const Account& a = accounts[static_cast<size_t>(idx)];
        const bool sel = (idx == app.accountSel());
        const bool ms = (a.auth == "microsoft");
        const char* nameColor = ms ? kGold : kGreen;
        const char* bg = sel ? kSel : kPanel;
        const bool current = (a.name == app.username() && a.auth == app.authMode());

        // 第一行：玩家名（正版金色 / 离线绿色）
        std::string l1 = sel ? "  > " : "    ";
        l1 += bg;
        l1 += nameColor;
        l1 += a.name;
        l1 += kReset;
        l1 += bg;
        if (current) l1 += std::string(kAccent) + "  ● 当前" + kReset + bg;
        if (!app.accountAdding()) mouseRow(hits,0,3+static_cast<int>(list.size()),width,2,MouseAction::Account,idx);
        list.push_back(pad(l1));

        // 第二行：UUID + 离线/正版
        std::string l2 = "     ";
        l2 += bg;
        l2 += std::string(kDim);
        if (ms) {
            l2 += a.uuid.empty() ? std::string("UUID 未获取（尚未登录）") : a.uuid;
        } else {
            l2 += "—";
        }
        l2 += kReset;
        l2 += bg;
        l2 += "   ";
        l2 += nameColor;
        l2 += ms ? "正版" : "离线";
        l2 += kReset;
        l2 += bg;
        if (ms && !a.loggedIn) l2 += std::string(kWarn) + "（未登录）" + kReset + bg;
        list.push_back(pad(l2));
    }
    while (static_cast<int>(list.size()) < rows) list.push_back(pad(std::string(kPanel) + kReset));
    list.resize(static_cast<size_t>(rows));
    lines.insert(lines.end(), list.begin(), list.end());

    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));

    if (app.accountAdding()) {
        mouseRow(hits,0,static_cast<int>(lines.size()),width,1,MouseAction::EditInput);
        std::string line = std::string(kPanel) + " 添加 " + app.addTypeLabel() + ": " + kReset;
        line += app.addBuffer();
        line += "\x1b[7m \x1b[0m";
        lines.push_back(pad(line));
    } else if (app.loginPending()) {
        lines.push_back(pad(std::string(kPanel) + kWarn + " " + app.loginState() + kReset));
    } else {
        std::string state = std::string(kPanel) + kDim + " ";
        if (!app.loginState().empty()) state += app.loginState();
        else state += "正版账户显示金色名字，离线账户显示绿色名字";
        lines.push_back(pad(state + kReset));
    }

    while (static_cast<int>(lines.size()) > height) lines.pop_back();
    while (static_cast<int>(lines.size()) < height) {
        lines.push_back(pad(std::string(kPanel) + kReset));
    }
    return lines;
}

// ── 界面四：聊天（左栏）──────────────────────────────────────
inline std::vector<std::string> renderChat(const App& app, int width, int height,
                                           std::vector<int>* chatLineMap, std::vector<MouseHit>* hits = nullptr) {
    std::vector<std::string> lines;
    if (width < 20) width = 20;
    height = std::max(3, height);

    lines.push_back(buildStatusBar(app, width));

    const int statusH = 1;
    const int inputH = 1;
    const int actionH = app.actionBar().empty() ? 0 : 1;

    // BossBar 打开后固定在聊天页顶部，占用高度并压缩下面的聊天/面板区域。
    std::vector<std::string> bossLines;
    if (app.showBossbars()) bossLines = buildBossbarLines(app, width);
    const int bossMaxH = std::max(0, height - statusH - inputH - actionH - 1);
    const int bossH = std::min(static_cast<int>(bossLines.size()), bossMaxH);
    for (int i = 0; i < bossH; ++i)
        lines.push_back(fitTo(bossLines[static_cast<size_t>(i)], static_cast<size_t>(width)));

    int firstCompletion = 0;
    const int completionRoom = std::min(6, height - statusH - bossH - inputH - actionH - 1);
    auto complLines = app.panel() == Panel::None && app.inputFocused() && completionRoom>0
        ? buildCompletionPanel(app,width,completionRoom,&firstCompletion) : std::vector<std::string>{};
    const int complH=static_cast<int>(complLines.size());

    const int contentH = std::max(0, height - statusH - bossH - inputH - actionH - complH);
    const int contentTop = statusH + bossH;
    const int panelW = (app.showPlayers() && app.panel() == Panel::None)
                           ? std::min(24, width / 3)
                           : 0;
    const int chatW = width - panelW;

    // ── 聊天行（从底部往上取，支持滚动）──
    std::vector<std::string> chatLines;
    std::vector<int> chatLineIdx;
    {
        const auto& chat = app.chat();
        int collected = 0;
        const int need = contentH + app.scrollOffset();
        for (int ci = static_cast<int>(chat.size()) - 1; ci >= 0 && collected < need; --ci) {
            const ChatLine& msg = chat[static_cast<size_t>(ci)];
            const std::string prefix = std::string(kDim) + "[" + msg.time + "] " + kReset;
            auto wrapped =
                wrap_to_width(prefix + mcTextToAnsi(msg.ansi), static_cast<size_t>(std::max(1, chatW - 1)));
            for (auto wit = wrapped.rbegin(); wit != wrapped.rend(); ++wit) {
                chatLines.push_back(*wit);
                chatLineIdx.push_back(ci);
                ++collected;
                if (collected >= need) break;
            }
        }
        std::reverse(chatLines.begin(), chatLines.end());
        std::reverse(chatLineIdx.begin(), chatLineIdx.end());
        if (app.scrollOffset() > 0 &&
            static_cast<int>(chatLines.size()) > app.scrollOffset()) {
            const size_t cut = static_cast<size_t>(app.scrollOffset());
            chatLines.resize(chatLines.size() - cut);
            chatLineIdx.resize(chatLineIdx.size() - cut);
        } else if (app.scrollOffset() > 0) {
            chatLines.clear();
            chatLineIdx.clear();
        }
    }

    std::vector<std::string> playerLines;
    if (panelW > 0) playerLines = buildPlayerPanel(app, panelW, contentH,hits,chatW,bossH);

    std::vector<std::string> helpLines;
    if (app.showHelp()) helpLines = buildHelpPanel(app, chatW, contentH);

    std::vector<std::string> modalLines;
    if (app.panel() == Panel::PlayerList) {
        modalLines = buildModalPanel(app, chatW, contentH,hits,bossH);
    } else if (app.panel() == Panel::TabList) {
        modalLines = buildTabPanel(app, chatW, contentH);
    } else if (app.panel() == Panel::Scoreboard) {
        modalLines = buildScoreboardPanel(app, chatW, contentH);
    }
    std::vector<std::string> containerLines;
    if (app.panel() == Panel::Container && app.container().open) {
        containerLines = buildContainerPanel(app, chatW, contentH, hits, 0, bossH);
    }


    if (chatLineMap) {
        chatLineMap->assign(static_cast<size_t>(height), -1);
    }

    // 内容区
    for (int r = 0; r < contentH; ++r) {
        std::string left;
        if (!containerLines.empty()) {
            if (r < static_cast<int>(containerLines.size())) left = containerLines[static_cast<size_t>(r)];
        } else if (!modalLines.empty()) {
            if (r < static_cast<int>(modalLines.size())) left = modalLines[static_cast<size_t>(r)];
        } else if (!helpLines.empty()) {
            if (r < static_cast<int>(helpLines.size())) left = helpLines[static_cast<size_t>(r)];
        } else {
            const int offset = contentH - static_cast<int>(chatLines.size());
            if (r >= offset && r - offset < static_cast<int>(chatLines.size())) {
                const size_t li = static_cast<size_t>(r - offset);
                left = chatLines[li];
                mouseRow(hits,0,contentTop+r,chatW,1,MouseAction::ChatLine,chatLineIdx[li]);
                if (chatLineMap && contentTop + r < static_cast<int>(chatLineMap->size())) {
                    (*chatLineMap)[static_cast<size_t>(contentTop + r)] = chatLineIdx[li];
                }
            }
        }

        std::string row = fitTo(left, static_cast<size_t>(chatW));
        if (panelW > 0) {
            row += playerLines.empty() ? std::string(static_cast<size_t>(panelW), ' ')
                                       : playerLines[static_cast<size_t>(r)];
        }
        lines.push_back(row);
    }

    if (actionH > 0) {
        lines.push_back(fitTo(std::string(kDim) + " " + app.actionBar() + kReset,
                              static_cast<size_t>(width)));
    }
    for (size_t i=0; i<complLines.size(); ++i) {
        const int idx=firstCompletion+static_cast<int>(i);
        if (i<5 && idx<static_cast<int>(app.completion().matches.size()))
            mouseRow(hits,0,static_cast<int>(lines.size()),width,1,MouseAction::Completion,idx);
        lines.push_back(fitTo(complLines[i], static_cast<size_t>(width)));
    }
    size_t inputStart=0;
    auto inputLine=buildInputLine(app,width,&inputStart);
    mouseRow(hits,0,static_cast<int>(lines.size()),2,1,MouseAction::EditInput,static_cast<int>(inputStart));
    mouseRow(hits,2,static_cast<int>(lines.size()),width-2,1,MouseAction::EditInput,static_cast<int>(inputStart));
    lines.push_back(std::move(inputLine));

    while (static_cast<int>(lines.size()) > height) lines.pop_back();
    while (static_cast<int>(lines.size()) < height) {
        lines.push_back(fitTo(std::string(kPanel) + kReset, static_cast<size_t>(width)));
    }
    return lines;
}

// ── 右栏：日期 / 时间 / 系统 / 后台连接 ─────────────────────
inline std::vector<std::string> renderSidebar(const App& app, int width, int height, std::vector<MouseHit>* hits = nullptr, int x = 0) {
    std::vector<std::string> lines;
    const size_t w = static_cast<size_t>(std::max(8, width));

    auto row = [&](const std::string& content) -> std::string {
        std::string t = std::string(kRightBg) + " ";
        t += content;
        t += kReset;
        const size_t cur = display_width(t);
        if (cur < w) t += std::string(w - cur, ' ');
        return fitTo(t, w);
    };

    lines.push_back(row(std::string(kAccent) + App::nowDate() + kReset + kRightBg));
    lines.push_back(row(std::string(kAccent) + App::nowClock() + kReset + kRightBg));
    lines.push_back(row(std::string(kDim) + App::systemName() + kReset + kRightBg));
    lines.push_back(row(""));

    const auto bg = app.backgroundSessions();
    {
        mouseRow(hits,x,static_cast<int>(lines.size()),width,1,MouseAction::Background,-1);
        std::string title = std::string(kAccent) + "后台连接 (" + std::to_string(bg.size()) + ")";
        if (app.focus() == Focus::Right) title += std::string(kOk) + " *";
        lines.push_back(row(title + kReset + kRightBg));
    }

    const int reserved = 1;   // 底部留一行空白，避免和常驻提示栏贴在一起
    const int capacity = std::max(1, height - static_cast<int>(lines.size()) - reserved);

    const int slots=std::max(1,capacity/2);
    const size_t first=static_cast<size_t>(std::max(0,app.rightSel()-slots+1));
    int shown = 0;
    for (size_t i = first; i < bg.size(); ++i) {
        if (shown + 2 > capacity) break;
        const ServerSession& s = *app.sessions()[static_cast<size_t>(bg[i])];
        const bool sel = (app.focus() == Focus::Right) &&
                         (static_cast<int>(i) == app.rightSel());
        const char* selBg = sel ? kSel : kRightBg;

        // 第一行：服务器名
        std::string l1 = sel ? " > " : "   ";
        l1 += selBg;
        l1 += s.title;
        mouseRow(hits,x,static_cast<int>(lines.size()),width,2,MouseAction::Background,static_cast<int>(i));
        lines.push_back(fitTo(l1 + kReset, w));

        // 第二行：所属账户 + 连接状态 + 延迟
        std::string l2 = std::string(selBg) + "   ";
        const char* stateColor = kDim;
        switch (s.conn) {
            case ConnState::Playing: stateColor = kOk; break;
            case ConnState::Connecting:
            case ConnState::Login: stateColor = kWarn; break;
            case ConnState::Disconnected: stateColor = kErr; break;
            default: stateColor = kDim; break;
        }
        l2 += std::string(kDim) + s.account + kReset;
        l2 += selBg;
        l2 += " ";
        l2 += stateColor;
        l2 += connStateName(s.conn);
        l2 += kReset;
        l2 += selBg;
        if (s.auth == "microsoft") {
            l2 += std::string(kGold) + "*" + kReset + selBg;
        }
        if (s.conn == ConnState::Playing && s.latency >= 0) {
            l2 += std::string(kDim) + " " + std::to_string(s.latency) + "ms" + kReset + selBg;
        }
        lines.push_back(fitTo(l2 + kReset, w));
        shown += 2;
    }

    if (bg.empty()) {
        lines.push_back(row(std::string(kDim) + "（没有挂在后台的服务器）" + kReset + kRightBg));
        lines.push_back(row(std::string(kDim) + "聊天页按 P 可挂到后台" + kReset + kRightBg));
    }

    while (static_cast<int>(lines.size()) < height) {
        lines.push_back(row(""));
    }
    while (static_cast<int>(lines.size()) > height) lines.pop_back();
    return lines;
}

// ── 叠加层对话框 ─────────────────────────────────────────────
inline int drawDialog(std::vector<std::string>& screen, int W, int H, const std::string& text) {
    if (H < 6 || W < 20) return -1;
    const size_t boxW = static_cast<size_t>(std::min<int>(W - 4, 72));

    std::vector<std::string> body;
    body.push_back(std::string(kSel) + " 提示 " + kReset);
    // 文本按 boxW-4 折行
    for (const auto& l : wrap_to_width(text, boxW > 6 ? boxW - 4 : 10)) {
        body.push_back(std::string(kSel) + " " + l + kReset);
    }
    if (body.size() > static_cast<size_t>(H-3)) body.resize(static_cast<size_t>(H-3));
    body.push_back(std::string(kSel) + " " + kDim + "A / D 选择，Esc 取消" + kReset);

    const int start = std::max(1, (H - static_cast<int>(body.size())) / 2);
    const size_t padL = (static_cast<size_t>(W) - boxW) / 2;

    for (size_t i = 0; i < body.size(); ++i) {
        const int row = start + static_cast<int>(i);
        if (row < 0 || row >= H) continue;
        std::string line = std::string(padL, ' ');
        line += body[i];
        // 用背景色把框撑满
        const size_t cur = display_width(line);
        if (cur < static_cast<size_t>(W)) {
            line += std::string(kSel);
            line += std::string(static_cast<size_t>(W) - cur, ' ');
        }
        line += kReset;
        screen[static_cast<size_t>(row)] = line;
    }
    return start+static_cast<int>(body.size())-1;
}

inline std::string buttonText(const Control& c, bool showShortcut = true) {
    const auto shortcut = showShortcut && c.action == MouseAction::Key ? shortcutFor(c.key) : std::string{};
    return shortcut.empty() ? "[" + c.label + "]" : "[" + shortcut + "]" + c.label;
}
inline void addButton(std::string& out, std::vector<MouseHit>* hits, int x, int y,
                      const Control& c, bool showShortcut = true) {
    const auto text = buttonText(c, showShortcut);
    if (hits) hits->push_back({x, y, static_cast<int>(display_width(text)), 1, c.action, c.value, c.key});
    out += text;
}

inline void drawMouseMenu(std::vector<std::string>& screen,int w,int h,const App& app,
                          std::vector<MouseHit>* hits,std::vector<Control> options) {
    if(hits) hits->clear(); // overlays never click through
    const bool board=app.mouseKeyboard();
    if(board) {
        options.clear();
        for(wchar_t ch=32;ch<=126;++ch)
            options.push_back(button(ch==32 ? "空格" : std::string(1,static_cast<char>(ch)),Key::Char,ch));
        options.push_back(button("退格",Key::Backspace));
        options.push_back(button("粘贴",Key::CtrlV));
    }
    int widest = 0;
    for (const auto& option : options)
        widest = std::max(widest, static_cast<int>(display_width(buttonText(option, !board))));
    const int margin = widest <= w-2 ? 1 : 0;
    const int inner = w - 2*margin;
    const int columns = std::max(1, inner / std::max(1, widest + 1));
    const int cell = inner / columns;
    const int perPage=columns*std::max(1,std::min(h-3,board ? 6 : 8));
    const int pages=std::max(1,(static_cast<int>(options.size())+perPage-1)/perPage);
    const int page=std::clamp(app.mouseMenuPage(),0,pages-1);
    const int first=page*perPage;
    const int count=std::min(perPage,static_cast<int>(options.size())-first);
    const int rows=std::max(1,(count+columns-1)/columns);
    const int top=board ? 0 : std::max(0,(h-2-rows)/2);
    const auto title=board ? " 屏幕键盘 · 中文用粘贴 " : " 操作菜单 ";
    screen[static_cast<size_t>(top)]=fitTo(std::string(kBar)+title,static_cast<size_t>(w))+kReset;
    for(int r=0;r<rows;++r) {
        std::string line = std::string(kSel) + std::string(static_cast<size_t>(margin), ' ');
        for (int c = 0; c < columns; ++c) {
            const int idx = r*columns+c;
            if (idx >= count) break;
            std::string token;
            const int x = margin+c*cell, y = top+1+r;
            addButton(token, hits, x, y, options[static_cast<size_t>(first+idx)], !board);
            if (hits) hits->back().w = std::min(hits->back().w, cell);
            line += fitTo(token, static_cast<size_t>(cell));
        }
        screen[static_cast<size_t>(top+1+r)]=fitTo(line,static_cast<size_t>(w))+kReset;
    }
    const int y=h-1;
    std::string nav=std::string(kBar);
    int x=0;
    auto add=[&](Control c){
        const int n=static_cast<int>(display_width(buttonText(c)));
        if(x+n<=w){ addButton(nav,hits,x,y,c);nav+=' ';x+=n+1; }
    };
    add(action("关",MouseAction::Menu));
    if(board) add(action("操作",MouseAction::Keyboard));
    if(page>0) add(action("<",MouseAction::MenuPage,-1));
    if(page+1<pages) add(action(">",MouseAction::MenuPage,1));
    if(x+7<w) nav+=std::to_string(page+1)+"/"+std::to_string(pages);
    screen[static_cast<size_t>(y)]=fitTo(nav,static_cast<size_t>(w))+kReset;
}

inline std::vector<std::string> renderMcpSettings(const App& app, int width, int height) {
    std::vector<std::string> lines;
    auto add = [&](const std::string& line) {
        if (static_cast<int>(lines.size()) < height)
            lines.push_back(fitTo(line, static_cast<size_t>(width)) + kReset);
    };
    add(std::string(kBar) + " " + nf::prefixed(app, nf::plug, "MCP 设置"));
    add("");
    const char* state = app.mcpControlled() ? "AI 已接管" : app.mcpAttached() ? "Agent 已连接" :
                        app.mcpEnabled() ? "等待 Agent 连接" : "已关闭";
    add("  状态    " + std::string(state));
    add("  传输    stdio（本机）");
    add("");
    if (!app.mcpNotice().empty()) add("  " + app.mcpNotice());
    else add("  启用后，复制配置到受信任的 Agent 客户端。");
    if (app.mcpEnabled()) {
        add("  command  当前 mistcraft.exe 的完整路径");
        add("  args     --mcp-stdio --attach <本次接入值>");
    }
    add("");
    add("  只读查询不会锁定；接管时底栏显示橙色。");
    add("  接管期间按 F12 关闭 MCP，立即收回键鼠。");
    add("  旧配置会在关闭 MCP 或退出后失效。");
    return lines;
}

// ── 设置界面（主页按 I 进入）──────────────────────────────────
inline std::vector<std::string> renderSettings(const App& app, int width, int height) {
    const size_t w = static_cast<size_t>(std::max(40, width));
    std::vector<std::string> lines;
    auto pad = [&](const std::string& s) -> std::string {
        std::string t = s;
        const size_t cur = display_width(t);
        if (cur < w) t += std::string(w - cur, ' ');
        return t + kReset;
    };
    lines.push_back(buildStatusBar(app, width));
    lines.push_back(pad(std::string(kPanel) + kAccent + "  " +
                        nf::prefixed(app, nf::cog, "设置") + kReset));
    lines.push_back(pad(std::string(kDim) + std::string(w, '-') + kReset));
    lines.push_back(pad(std::string(kPanel) + kDim + "   ↑ / ↓ 选择   Enter / Space 进入或切换   Esc 返回" + kReset));
    lines.push_back(pad(std::string(kPanel) + kReset));

    const char* mcpState = app.mcpControlled() ? "AI 已接管" :
                           app.mcpAttached() ? "Agent 已连接" :
                           app.mcpEnabled() ? "等待 Agent 连接" : "已关闭";
    auto item = [&](int idx, const char* glyph, const std::string& label,
                    const std::string& value, const std::string& desc) {
        const bool sel = app.settingsSel() == idx;
        const std::string rowBg = sel ? std::string(kSel) : std::string(kPanel);
        std::string l1 = std::string(sel ? "  > " : "    ") + rowBg;
        if (app.nfFont()) l1 += std::string(glyph) + " ";
        l1 += label;
        const size_t used = display_width(l1);
        const size_t vw = display_width(value);
        if (used + vw + 2 < w) l1 += std::string(w - used - vw - 2, ' ') + value + " ";
        else l1 += "  " + value + " ";
        lines.push_back(pad(l1 + kReset));
        lines.push_back(pad("      " + rowBg + kDim + desc + kReset));
    };
    item(0, nf::plug, "MCP", mcpState, "Agent 接入设置：启用、复制配置（进入 MCP 设置页）");
    item(1, nf::font, "NF字体", app.nfFont() ? "开" : "关",
         "Nerd Font 图标与符号（打开后整体界面使用 NF 字符）");
    const std::string stepValue = app.settingsEditing()
                                      ? ("[ " + app.settingsEditBuffer() + "_ ]")
                                      : std::to_string(app.config().scrollStep);
    item(2, nf::chevron, "聊天页滚动行数", stepValue,
         app.settingsEditing() ? "输入 1-8，Enter 保存，Esc 取消（最高 8）"
                               : "鼠标滚轮每格滚动行数，默认 1，最高 8（Enter / Space 修改）");
    item(3, nf::info, "版本号", kClientVersion, "Mistcraft Client 版本号（只读）");

    while (static_cast<int>(lines.size()) < height)
        lines.push_back(pad(std::string(kPanel) + kReset));
    if (static_cast<int>(lines.size()) > height) lines.resize(static_cast<size_t>(height));
    return lines;
}

// ── 顶层 ─────────────────────────────────────────────────────
inline std::string render(const App& app, int width, int height,
                          std::vector<int>* chatLineMap = nullptr, std::vector<MouseHit>* hits = nullptr) {
    if (width < 20) width = 20;
    if (height < 8) height = 8;

    const int leftW = splitLeftWidth(width);
    const int rightW = width - leftW;

    // 底栏只放自定义快捷键，放不下时最多折成两行，再不够用省略号。
    const auto buttons = controlsFor(app);        // 鼠标菜单 / 弹窗用完整列表
    const auto bottomButtons = bottomControlsFor(app);
    struct FooterItem { Control c; std::string text; int x = 0; int w = 0; };
    std::vector<std::vector<FooterItem>> footerLines;
    bool footerOverflow = false;
    int footerEllipsisX = -1;
    if (!app.mcpControlled()) {
        std::vector<Control> toks;
        toks.push_back(action("菜单", MouseAction::Menu));
        for (const auto& c : bottomButtons) toks.push_back(c);
        footerLines.emplace_back();
        int x = 1;
        for (const auto& c : toks) {
            std::string txt = buttonText(c);
            int tw = static_cast<int>(display_width(txt));
            if (x > 1 && x + tw > width) {
                if (footerLines.size() >= 2) { footerOverflow = true; break; }
                footerLines.emplace_back();
                x = 1;
            }
            if (x + tw > width) {
                if (width - x < 2) { footerOverflow = true; break; }
                txt = truncate_to_width(txt, static_cast<size_t>(width - x), true);
                tw = static_cast<int>(display_width(txt));
            }
            footerLines.back().push_back({c, txt, x, tw});
            x += tw + 1;
        }
        if (footerOverflow) {
            auto& last = footerLines.back();
            while (!last.empty() && last.back().x + last.back().w > width - 1)
                last.pop_back();
            int endX = last.empty() ? 1 : last.back().x + last.back().w;
            if (endX < width - 1) ++endX;
            footerEllipsisX = std::min(width - 1, endX);
        }
    }
    const int footerH = app.mcpControlled() ? 1 : static_cast<int>(std::max<size_t>(1, footerLines.size()));
    const int bodyH = height - footerH;

    if (hits) hits->clear();
    mouseRow(hits,0,0,leftW,1,MouseAction::LeftFocus);
    std::vector<std::string> left;
    switch (app.screen()) {
        case Screen::ServerList: left = renderServerList(app, leftW, bodyH,hits); break;
        case Screen::ServerEdit: left = renderServerEdit(app, leftW, bodyH,hits); break;
        case Screen::AccountList: left = renderAccountList(app, leftW, bodyH,hits); break;
        case Screen::Settings: left = renderSettings(app, leftW, bodyH); break;
        case Screen::McpSettings: left = renderMcpSettings(app, leftW, bodyH); break;
        case Screen::Chat: left = renderChat(app, leftW, bodyH, chatLineMap,hits); break;
    }

    std::vector<std::string> screen;
    screen.reserve(static_cast<size_t>(height));

    if (rightW >= 12) {
        auto right = renderSidebar(app, rightW, bodyH,hits,leftW);
        for (int i = 0; i < bodyH; ++i) {
            std::string l = (i < static_cast<int>(left.size())) ? left[static_cast<size_t>(i)]
                                                                : std::string();
            std::string r = (i < static_cast<int>(right.size())) ? right[static_cast<size_t>(i)]
                                                                 : std::string();
            screen.push_back(fitTo(l, static_cast<size_t>(leftW)) + r);
        }
    } else {
        for (int i = 0; i < bodyH; ++i) {
            screen.push_back(fitTo(i < static_cast<int>(left.size()) ? left[static_cast<size_t>(i)] : std::string(), static_cast<size_t>(width)));
        }
    }

    if(app.dialog()!=Dialog::None) {
        if(hits) hits->clear();
        const int row=drawDialog(screen,width,bodyH,app.dialogText());
        int total=2;
        for(const auto& c:buttons) total+=static_cast<int>(display_width(buttonText(c)))+1;
        if(row>=0 && total<=width) {
            int at=(width-total)/2+1;
            std::string line=std::string(at,' ')+kSel;
            for(const auto& c:buttons){addButton(line,hits,at,row,c);line+=' ';at+=static_cast<int>(display_width(buttonText(c)))+1;}
            screen[static_cast<size_t>(row)]=fitTo(line,static_cast<size_t>(width))+kReset;
        }
    }
    if (app.mcpControlled()) {
        if (hits) hits->clear();
        const char* label = width < 22 ? "AI 接管 · F12 收回" : " AI 接管中 · F12 收回";
        screen.push_back(std::string(kAgentBar) + fitTo(label, static_cast<size_t>(width)) + kReset);
    } else {
        for (int li = 0; li < footerH; ++li) {
            const int y = bodyH + li;
            const auto& line = footerLines[static_cast<size_t>(li)];
            std::string bar = std::string(kBar) + " ";
            int cursor = 1;
            for (const auto& it : line) {
                if (it.x > cursor) bar += std::string(static_cast<size_t>(it.x - cursor), ' ');
                if (hits) hits->push_back({it.x, y, it.w, 1, it.c.action, it.c.value, it.c.key});
                bar += it.text;
                cursor = it.x + it.w;
            }
            const bool hasEllipsis = footerOverflow && li == footerH - 1 && footerEllipsisX >= 0;
            if (hasEllipsis) {
                if (footerEllipsisX > cursor) bar += std::string(static_cast<size_t>(footerEllipsisX - cursor), ' ');
                bar += "…";
                cursor = footerEllipsisX + 1;
            }
            (void)cursor;
            screen.push_back(fitTo(bar, static_cast<size_t>(width)) + kReset);
        }
        if(app.mouseMenuOpen()) drawMouseMenu(screen,width,height,app,hits,buttons);
    }

    std::string out;
    out.reserve(static_cast<size_t>(width * height * 4 + 4096));
    for (int r = 0; r < height; ++r) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "\x1b[%d;1H", r + 1);
        out += buf;
        out += "\x1b[0m";
        out += screen[static_cast<size_t>(r)];
        out += "\x1b[K";
    }
    out += kReset;
    return out;
}

}  // namespace tui
}  // namespace mist
