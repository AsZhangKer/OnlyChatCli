// Mistcraft Client —— UTF-8 与终端显示宽度
//
// 终端里「一个字符」不等于「一个字节」，也不等于「一列」：
//   - UTF-8 中文是 3 字节
//   - 中文/emoji 占 2 列
//   - ANSI 颜色序列是多个字节但占 0 列
// 排版对齐全靠这个文件，算错就会出现「文字错位/右边界溢出」。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace mist {

// ── UTF-8 解码 ────────────────────────────────────────────────
// 返回码点，consumed 写入消耗的字节数（1~4）。非法字节返回 0xFFFD 并消耗 1 字节。
inline uint32_t utf8_decode(const char* s, size_t len, size_t& consumed) {
    if (len == 0) {
        consumed = 0;
        return 0;
    }
    const unsigned char c = static_cast<unsigned char>(s[0]);
    if (c < 0x80) {
        consumed = 1;
        return c;
    }
    int extra = 0;
    uint32_t cp = 0;
    if ((c & 0xE0) == 0xC0) {
        extra = 1;
        cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        extra = 2;
        cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        extra = 3;
        cp = c & 0x07;
    } else {
        consumed = 1;
        return 0xFFFD;
    }
    if (len < static_cast<size_t>(extra) + 1) {
        consumed = 1;
        return 0xFFFD;
    }
    for (int i = 1; i <= extra; ++i) {
        const unsigned char cc = static_cast<unsigned char>(s[i]);
        if ((cc & 0xC0) != 0x80) {
            consumed = 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    consumed = static_cast<size_t>(extra) + 1;
    return cp;
}

// ── 码点 → 显示宽度 ───────────────────────────────────────────
// 简化版 wcwidth：覆盖控制字符、组合符号、CJK、全角、emoji。
// 不需要 100% 精确，但主流场景（中文/英文/常见符号）必须对。
inline int cp_width(uint32_t cp) {
    if (cp == 0) return 0;
    if (cp < 0x20) return 0;                 // 控制字符
    if (cp < 0x7F) return 1;                 // ASCII
    if (cp >= 0x7F && cp < 0xA0) return 0;   // DEL / C1
    // 组合附加符号：占 0 列
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
        (cp >= 0xFE20 && cp <= 0xFE2F)) {
        return 0;
    }
    // 零宽字符
    if (cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF) return 0;
    // 宽字符（东亚宽度 Wide / Fullwidth）
    if ((cp >= 0x1100 && cp <= 0x115F) ||   // 韩文字母
        (cp >= 0x2E80 && cp <= 0x303E) ||   // CJK 部首、标点
        (cp >= 0x3041 && cp <= 0x33FF) ||   // 日文假名、CJK 兼容
        (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK 扩展 A
        (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK 基本区（汉字）
        (cp >= 0xA000 && cp <= 0xA4CF) ||   // 彝文
        (cp >= 0xAC00 && cp <= 0xD7A3) ||   // 韩文音节
        (cp >= 0xF900 && cp <= 0xFAFF) ||   // CJK 兼容汉字
        (cp >= 0xFE30 && cp <= 0xFE6F) ||   // CJK 兼容形式
        (cp >= 0xFF00 && cp <= 0xFF60) ||   // 全角 ASCII
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||   // 全角符号
        (cp >= 0x1F300 && cp <= 0x1F64F) || // emoji
        (cp >= 0x1F900 && cp <= 0x1F9FF) || // emoji 补充
        (cp >= 0x1F680 && cp <= 0x1F6FF) || // 交通 emoji
        (cp >= 0x20000 && cp <= 0x3FFFD)) { // CJK 扩展 B+
        return 2;
    }
    return 1;
}

// ── ANSI 序列识别 ─────────────────────────────────────────────
// 只处理 CSI（ESC [ ... 终止字节），这正是颜色/样式用的那种。
// 返回该序列的长度；不是 ANSI 序列则返回 0。
inline size_t ansi_seq_len(const char* s, size_t len) {
    if (len < 2) return 0;
    if (static_cast<unsigned char>(s[0]) != 0x1B) return 0;
    if (s[1] != '[') return 0;
    size_t i = 2;
    while (i < len) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        // 参数字节 0x30~0x3F，中间字节 0x20~0x2F，终止字节 0x40~0x7E
        if (c >= 0x40 && c <= 0x7E) return i + 1;
        if (c < 0x20 || c > 0x3F) return i;  // 异常，按已读长度算
        ++i;
    }
    return len;
}

// ── 显示宽度（忽略 ANSI）──────────────────────────────────────
inline size_t display_width(const std::string& s) {
    size_t w = 0;
    size_t i = 0;
    const size_t n = s.size();
    while (i < n) {
        const size_t al = ansi_seq_len(s.data() + i, n - i);
        if (al > 0) {
            i += al;
            continue;
        }
        size_t consumed = 0;
        const uint32_t cp = utf8_decode(s.data() + i, n - i, consumed);
        if (consumed == 0) break;
        w += static_cast<size_t>(cp_width(cp));
        i += consumed;
    }
    return w;
}

// ── 按显示宽度截断（保留 ANSI，末尾补 reset）──────────────────
inline std::string truncate_to_width(const std::string& s, size_t maxw, bool ellipsis = false) {
    std::string out;
    out.reserve(s.size());
    size_t w = 0;
    size_t i = 0;
    const size_t n = s.size();
    bool saw_ansi = false;
    size_t target = maxw;
    if (ellipsis && maxw > 1) target = maxw - 1;  // 留一格给省略号

    while (i < n) {
        const size_t al = ansi_seq_len(s.data() + i, n - i);
        if (al > 0) {
            out.append(s, i, al);
            saw_ansi = true;
            i += al;
            continue;
        }
        size_t consumed = 0;
        const uint32_t cp = utf8_decode(s.data() + i, n - i, consumed);
        if (consumed == 0) break;
        const int cw = cp_width(cp);
        if (w + static_cast<size_t>(cw) > target) {
            if (ellipsis && maxw > 1) {
                out += "…";
                w += 1;
            }
            break;
        }
        out.append(s, i, consumed);
        w += static_cast<size_t>(cw);
        i += consumed;
    }
    if (saw_ansi) out += "\x1b[0m";
    return out;
}

// ── 按显示宽度从右侧截断（保留尾部，用于输入行横向滚动）──────
inline std::string truncate_from_left(const std::string& s, size_t maxw) {
    // 先算出总宽，找到需要丢弃的宽度
    const size_t total = display_width(s);
    if (total <= maxw) return s;
    size_t skip = total - maxw;
    size_t i = 0;
    const size_t n = s.size();
    // 跳过前 skip 列
    size_t w = 0;
    while (i < n && w < skip) {
        const size_t al = ansi_seq_len(s.data() + i, n - i);
        if (al > 0) { i += al; continue; }
        size_t consumed = 0;
        const uint32_t cp = utf8_decode(s.data() + i, n - i, consumed);
        if (consumed == 0) break;
        w += static_cast<size_t>(cp_width(cp));
        i += consumed;
    }
    // 去掉开头残留的 ANSI（避免样式泄漏），重新加一个 reset
    std::string out = "\x1b[0m";
    out.append(s, i, n - i);
    return out;
}

// ── 按字节安全切成行（用于多行文本）──────────────────────────
inline std::vector<std::string> split_lines(const std::string& s) {
    std::vector<std::string> lines{std::string()};
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\n') {
            lines.emplace_back();
        } else if (s[i] != '\r') {
            lines.back().push_back(s[i]);
        }
    }
    return lines;
}

// ── 把一段可能很长的文本按宽度折行 ───────────────────────────
inline std::vector<std::string> wrap_to_width(const std::string& s, size_t maxw) {
    std::vector<std::string> out;
    if (maxw == 0) return out;
    auto lines = split_lines(s);
    std::string sgr;
    for (const auto& line : lines) {
        std::string cur = sgr;
        size_t w = 0;
        size_t i = 0;
        const size_t n = line.size();
        while (i < n) {
            const size_t al = ansi_seq_len(line.data() + i, n - i);
            if (al > 0) {
                cur.append(line, i, al);
                if (line[i + al - 1] == 'm' && line[i+1] == '[') {
                    const auto seq = line.substr(i, al);
                    if (seq == "\x1b[0m" || seq == "\x1b[m") sgr.clear();
                    if (sgr.size() + al <= 8192) sgr += seq;
                }
                i += al;
                continue;
            }
            size_t consumed = 0;
            const uint32_t cp = utf8_decode(line.data() + i, n - i, consumed);
            if (consumed == 0) break;
            const int cw = cp_width(cp);
            if (w + static_cast<size_t>(cw) > maxw && w > 0) {
                out.push_back(cur);
                cur = sgr;
                w = 0;
            }
            cur.append(line, i, consumed);
            w += static_cast<size_t>(cw);
            i += consumed;
        }
        out.push_back(cur);
    }
    return out;
}

}  // namespace mist
