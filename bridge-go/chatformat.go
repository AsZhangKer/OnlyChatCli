// 聊天组件（NBT）→ 纯文本 + ANSI 彩色文本。
//
// 1.20.3 之后服务端下发的组件是 NBT，不再是 JSON；组件树形如
//
//	{ text: "...", color: "gold", bold: 1, extra: [ {text:"..."}, ... ] }
//
// 前面的层级的样式会被子组件继承，所以遍历时要带着「当前样式」往下走。
package main

import (
	"encoding/json"
	"fmt"
	"strconv"
	"strings"

	zh_cn "github.com/Tnze/go-mc/data/lang/zh-cn"
)

// chatStyle 记录当前生效的样式（ANSI 前缀 + 是否已开启某个格式位）。
type chatStyle struct {
	color     string // 16 色名或 #RRGGBB，空表示默认
	bold      bool
	italic    bool
	underline bool
	strike    bool
}

const ansiReset = "\x1b[0m"

// mcColorToANSI 把 Minecraft 颜色名/十六进制转换成 ANSI 颜色序列。
func mcColorToANSI(c string) string {
	if i := strings.Index("|black|dark_blue|dark_green|dark_aqua|dark_red|dark_purple|gold|gray|dark_gray|blue|green|aqua|red|light_purple|yellow|white|", "|"+c+"|"); i >= 0 && c != "" && !strings.Contains(c, "|") {
		idx := strings.Count("|black|dark_blue|dark_green|dark_aqua|dark_red|dark_purple|gold|gray|dark_gray|blue|green|aqua|red|light_purple|yellow|white|"[:i], "|")
		palette := [...]uint32{0x000000, 0x0000aa, 0x00aa00, 0x00aaaa, 0xaa0000, 0xaa00aa, 0xffaa00, 0xaaaaaa, 0x555555, 0x5555ff, 0x55ff55, 0x55ffff, 0xff5555, 0xff55ff, 0xffff55, 0xffffff}
		c = fmt.Sprintf("#%06x", palette[idx])
	}
	if len(c) == 7 && c[0] == '#' {
		if rgb, err := strconv.ParseUint(c[1:], 16, 24); err == nil {
			return fmt.Sprintf("[38;2;%d;%d;%dm", rgb>>16, (rgb>>8)&255, rgb&255)
		}
	}
	return ""
}

// styleToANSI 把当前样式拼成 ANSI 序列（重置 + 颜色 + 格式位）。
func styleToANSI(st chatStyle) string {
	var b strings.Builder
	b.WriteString(ansiReset)
	if c := mcColorToANSI(st.color); c != "" {
		b.WriteString(c)
	}
	if st.bold {
		b.WriteString("\x1b[1m")
	}
	if st.italic {
		b.WriteString("\x1b[3m")
	}
	if st.underline {
		b.WriteString("\x1b[4m")
	}
	if st.strike {
		b.WriteString("\x1b[9m")
	}
	return b.String()
}

// formatChatComponent 把任意组件值转成纯文本和 ANSI 文本。
func formatChatComponent(v any) (plain, ansi string) {
	var p, a strings.Builder
	walkComponent(v, chatStyle{}, &p, &a, 0)
	return p.String(), a.String() + ansiReset
}

func walkComponent(v any, st chatStyle, p, a *strings.Builder, depth int) {
	if depth > 32 || v == nil {
		return
	}
	switch t := v.(type) {
	case string:
		p.WriteString(t)
		a.WriteString(styleToANSI(st))
		a.WriteString(t)
	case map[string]any:
		walkComponent(nbtCompound(t), st, p, a, depth+1)
	case int8, int16, int32, int64, uint8, uint16, uint32, uint64:
		s := fmt.Sprintf("%v", t)
		p.WriteString(s)
		a.WriteString(s)
	case float32, float64:
		s := fmt.Sprintf("%v", t)
		p.WriteString(s)
		a.WriteString(s)
	case bool:
		s := strconv.FormatBool(t)
		p.WriteString(s)
		a.WriteString(s)
	case []any:
		for _, item := range t {
			walkComponent(item, st, p, a, depth+1)
		}
	case nbtCompound:
		// 先应用本层的样式
		cur := st
		if c, ok := t["color"].(string); ok {
			cur.color = c
		}
		if b, ok := t["bold"]; ok {
			cur.bold = nbtBool(b)
		}
		if b, ok := t["italic"]; ok {
			cur.italic = nbtBool(b)
		}
		if b, ok := t["underlined"]; ok {
			cur.underline = nbtBool(b)
		}
		if b, ok := t["strikethrough"]; ok {
			cur.strike = nbtBool(b)
		}
		// 正文
		body := ""
		if s, ok := t["text"].(string); ok && s != "" {
			body = s
		} else if tr, ok := t["translate"].(string); ok {
			walkTranslation(tr, t, cur, p, a, depth+1)
		} else if kb, ok := t["keybind"].(string); ok {
			if tr, ok := translationPattern(kb); ok {
				body = tr
			} else {
				body = kb
			}
		} else if n, ok := t["score"].(nbtCompound); ok {
			if name, ok := n["name"].(string); ok {
				body = name
			}
		} else if s, ok := t["selector"].(string); ok {
			body = s
		}
		if body != "" {
			p.WriteString(body)
			a.WriteString(styleToANSI(cur))
			a.WriteString(body)
		}
		// 子组件
		if extra, ok := t["extra"]; ok {
			walkComponent(extra, cur, p, a, depth+1)
		}
	}
}

func nbtBool(v any) bool {
	switch x := v.(type) {
	case int8:
		return x != 0
	case bool:
		return x
	}
	return false
}

// translationPattern resolves a vanilla localization key using the bundled
// Minecraft zh_cn language map, with overrides for newer keys. The returned
// pattern still contains %s / %[1]s placeholders.
func translationPattern(key string) (string, bool) {
	if s, ok := zh_cn.Map[key]; ok && s != "" {
		return s, true
	}
	switch key {
	case "chat.type.text":
		return "<%s> %s", true
	case "chat.type.announcement":
		return "[%s] %s", true
	case "chat.type.emote":
		return "* %s %s", true
	case "commands.message.display.incoming":
		return "%s 悄悄对你说：%s", true
	case "commands.message.display.outgoing":
		return "你悄悄对 %s 说：%s", true
	case "multiplayer.player.joined":
		return "%s 加入了游戏", true
	case "multiplayer.player.joined.renamed":
		return "%s（之前被称为 %s）加入了游戏", true
	case "multiplayer.player.left":
		return "%s 离开了游戏", true
	}
	return "", false
}

// Keep component arguments (including styles) rather than flattening them to strings.
func walkTranslation(key string, comp nbtCompound, st chatStyle, p, a *strings.Builder, depth int) {
	if depth > 32 {
		return
	}
	args, _ := comp["with"].([]any)
	pattern, known := translationPattern(key)
	if !known {
		if fb, ok := comp["fallback"].(string); ok && fb != "" {
			pattern, known = fb, true
		}
	}
	if !known {
		if len(args) > 0 {
			// Plugin-only key we have no translation for: prefer the visible
			// arguments over showing the raw localization key.
			for i, arg := range args {
				if i > 0 {
					walkComponent(" ", st, p, a, depth)
				}
				walkComponent(arg, st, p, a, depth)
			}
			return
		}
		walkComponent(key, st, p, a, depth)
		return
	}
	next := 0
	for len(pattern) > 0 {
		i := strings.IndexByte(pattern, '%')
		if i < 0 {
			walkComponent(pattern, st, p, a, depth)
			return
		}
		if i > 0 {
			walkComponent(pattern[:i], st, p, a, depth)
		}
		pattern = pattern[i:]
		if strings.HasPrefix(pattern, "%%") {
			walkComponent("%", st, p, a, depth)
			pattern = pattern[2:]
			continue
		}
		if strings.HasPrefix(pattern, "%s") || strings.HasPrefix(pattern, "%d") || strings.HasPrefix(pattern, "%f") {
			if next < len(args) {
				walkComponent(args[next], st, p, a, depth)
			} else {
				walkComponent(pattern[:2], st, p, a, depth)
			}
			next++
			pattern = pattern[2:]
			continue
		}
		// Java String.format style: %1$s / %[1]s (also d/f).
		if strings.HasPrefix(pattern, "%[") {
			if end := strings.IndexByte(pattern, ']'); end > 2 && end+1 < len(pattern) {
				n, err := strconv.Atoi(pattern[2:end])
				verb := pattern[end+1]
				if err == nil && (verb == 's' || verb == 'd' || verb == 'f') {
					if n > 0 && n <= len(args) {
						walkComponent(args[n-1], st, p, a, depth)
					} else {
						walkComponent(pattern[:end+2], st, p, a, depth)
					}
					pattern = pattern[end+2:]
					continue
				}
			}
		}
		j := 1
		for j < len(pattern) && pattern[j] >= '0' && pattern[j] <= '9' {
			j++
		}
		if j > 1 && j+1 < len(pattern) && pattern[j] == '$' &&
			(pattern[j+1] == 's' || pattern[j+1] == 'd' || pattern[j+1] == 'f') {
			n, _ := strconv.Atoi(pattern[1:j])
			if n > 0 && n <= len(args) {
				walkComponent(args[n-1], st, p, a, depth)
			} else {
				walkComponent(pattern[:j+2], st, p, a, depth)
			}
			pattern = pattern[j+2:]
			continue
		}
		walkComponent("%", st, p, a, depth)
		pattern = pattern[1:]
	}
}

func formatJSONComponent(text string) (string, string) {
	var v any
	if json.Unmarshal([]byte(text), &v) != nil {
		return formatChatComponent(text)
	}
	return formatChatComponent(toNBTValue(v))
}
