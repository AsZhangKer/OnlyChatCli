package main

import (
	"errors"
	"fmt"
	"strings"
)

// containerState mirrors the open server-side screen. It is guarded by
// genClient.cMu because the play loop updates it while commands read it.
type containerState struct {
	id      int
	typ     int
	title   string
	stateID int32
	items   []any
	carried any
}

const (
	maxContainerItems = 512
	maxItemTextLines  = 32
	maxItemTextRunes  = 512
)

// sanitizeGameText removes terminal escapes and control characters received
// from a server. Container titles, item names and lore are untrusted input.
func sanitizeGameText(s string) string {
	var b strings.Builder
	for _, r := range s {
		if r == '\n' || r == '\r' || r == '\t' {
			b.WriteByte(' ')
			continue
		}
		if r < 0x20 || r == 0x7f || (r >= 0x80 && r <= 0x9f) {
			continue
		}
		b.WriteRune(r)
	}
	return strings.TrimSpace(b.String())
}

func cleanComponentText(v any) string {
	if v == nil {
		return ""
	}
	plain, _ := compText(v, nil)
	return sanitizeGameText(plain)
}

func cleanComponentLines(v any) []string {
	if v == nil {
		return nil
	}
	plain, _ := compText(v, nil)
	raw := strings.ReplaceAll(plain, "\r\n", "\n")
	raw = strings.ReplaceAll(raw, "\r", "\n")
	var out []string
	for _, line := range strings.Split(raw, "\n") {
		line = sanitizeGameText(line)
		if line == "" {
			continue
		}
		if len([]rune(line)) > maxItemTextRunes {
			line = string([]rune(line)[:maxItemTextRunes]) + "..."
		}
		out = append(out, line)
		if len(out) >= maxItemTextLines {
			break
		}
	}
	return out
}

func limitItemText(s string) string {
	r := []rune(s)
	if len(r) > maxItemTextRunes {
		return string(r[:maxItemTextRunes]) + "..."
	}
	return s
}

func listOf(v any) []any {
	if arr, ok := v.([]any); ok {
		return arr
	}
	return nil
}

func appendEnchantmentDetails(dst []string, data any, label string) []string {
	m := asMap(data)
	if m == nil {
		// 1.17 的 NBT Enchantments 直接是列表；1.20.5+ 包在
		// {enchantments:[...], showTooltip:...} 里。
		m = map[string]any{"enchantments": data}
	}
	for _, it := range listOf(m["enchantments"]) {
		e := asMap(it)
		if e == nil {
			continue
		}
		id := toInt64(e["id"])
		level := toInt64(e["lvl"])
		if _, ok := e["level"]; ok {
			level = toInt64(e["level"])
		}
		if len(dst) >= maxItemTextLines {
			break
		}
		dst = append(dst, fmt.Sprintf("%s #%d Lv%d", label, id, level))
	}
	return dst
}

// normalizeContainerSlot accepts either the pre-1.20.5 {present,itemId,...}
// slot or the component-based Slot used by 1.20.5+. It returns nil for air.
func normalizeContainerSlot(v any, def *ProtoDef) any {
	m := asMap(v)
	if m == nil {
		return nil
	}
	var id, count int
	var legacyNBT any
	components := []any(nil)
	if present, legacy := m["present"]; legacy {
		if b, ok := present.(bool); !ok || !b {
			return nil
		}
		id = int(toInt64(m["itemId"]))
		count = int(toInt64(m["itemCount"]))
		legacyNBT = m["nbtData"]
	} else {
		count = int(toInt64(m["itemCount"]))
		if count <= 0 || m["itemId"] == nil {
			return nil
		}
		id = int(toInt64(m["itemId"]))
		components = listOf(m["components"])
	}
	if count <= 0 {
		return nil
	}

	name := ""
	implicitName := ""
	lore := []string{}
	details := []string{}

	// Legacy item NBT: display.Name / display.Lore are JSON text components.
	if nbt := asMap(legacyNBT); nbt != nil {
		if display := asMap(nbt["display"]); display != nil {
			if n, ok := display["Name"]; ok {
				name = cleanComponentText(n)
			}
			for _, line := range listOf(display["Lore"]) {
				lore = append(lore, cleanComponentLines(line)...)
			}
		}
		if ench, ok := nbt["Enchantments"]; ok {
			details = appendEnchantmentDetails(details, ench, "附魔")
		}
		if ub, ok := nbt["Unbreakable"]; ok && nbtBool(ub) {
			details = append(details, "无法破坏")
		}
	}

	// 1.20.5+ data components. custom_name overrides item_name; item_name is
	// the item's default display name when the server sends one.
	var damage, maxDamage int64
	hasDamage, hasMaxDamage := false, false
	for _, c := range components {
		cm := asMap(c)
		if cm == nil {
			continue
		}
		typ, _ := cm["type"].(string)
		data := cm["data"]
		switch typ {
		case "custom_name":
			name = cleanComponentText(data)
		case "item_name":
			implicitName = cleanComponentText(data)
		case "lore":
			for _, line := range listOf(data) {
				lore = append(lore, cleanComponentLines(line)...)
			}
		case "enchantments":
			details = appendEnchantmentDetails(details, data, "附魔")
		case "stored_enchantments":
			details = appendEnchantmentDetails(details, data, "存储附魔")
		case "unbreakable":
			if data == nil {
				details = append(details, "无法破坏") // 1.21.11+ 该组件没有载荷
			} else if b, ok := data.(bool); ok && b {
				details = append(details, "无法破坏")
			}
		case "damage":
			damage, hasDamage = toInt64(data), true
		case "max_damage":
			maxDamage, hasMaxDamage = toInt64(data), true
		}
	}
	if name == "" {
		name = implicitName
	}
	if hasDamage {
		if hasMaxDamage && maxDamage > 0 {
			details = append(details, fmt.Sprintf("耐久 %d/%d", damage, maxDamage))
		} else {
			details = append(details, fmt.Sprintf("损伤 %d", damage))
		}
	}
	if len(lore) > maxItemTextLines {
		lore = lore[:maxItemTextLines]
	}
	if len(details) > maxItemTextLines {
		details = details[:maxItemTextLines]
	}

	out := map[string]any{
		"id":    id,
		"count": count,
	}
	if name := def.itemName(id); name != "" {
		out["item"] = name
	}
	if name != "" {
		out["name"] = limitItemText(name)
	}
	if len(lore) > 0 {
		out["lore"] = lore
	}
	if len(details) > 0 {
		out["details"] = details
	}
	return out
}

func (g *genClient) handleContainerOpen(p map[string]any) {
	id := int(toInt64(p["windowId"]))
	typ := int(toInt64(p["inventoryType"]))
	titleValue := p["windowTitle"]
	if titleValue == nil {
		titleValue = p["title"]
	}
	title := cleanComponentText(titleValue)
	g.cMu.Lock()
	g.container = &containerState{id: id, typ: typ, title: title}
	g.cMu.Unlock()
	g.emit(map[string]any{
		"ev": "container_open", "windowId": id, "inventoryType": typ, "title": title,
	})
}

func (g *genClient) handleWindowItems(p map[string]any) {
	id := int(toInt64(p["windowId"]))
	raw := listOf(p["items"])
	if len(raw) > maxContainerItems {
		raw = raw[:maxContainerItems]
	}
	items := make([]any, len(raw))
	for i, it := range raw {
		items[i] = normalizeContainerSlot(it, g.def)
	}
	carried := normalizeContainerSlot(p["carriedItem"], g.def)
	stateID := int32(toInt64(p["stateId"]))
	g.cMu.Lock()
	c := g.container
	if c == nil || c.id != id {
		g.cMu.Unlock()
		return
	}
	c.items = items
	c.carried = carried
	c.stateID = stateID
	g.cMu.Unlock()
	g.emit(map[string]any{
		"ev": "container_items", "windowId": id, "stateId": int(stateID),
		"items": items, "carried": carried,
	})
}

func (g *genClient) handleSetSlot(p map[string]any) {
	id := int(toInt64(p["windowId"]))
	slot := int(toInt64(p["slot"]))
	item := normalizeContainerSlot(p["item"], g.def)
	stateID := int32(toInt64(p["stateId"]))
	g.cMu.Lock()
	c := g.container
	if c == nil || c.id != id {
		g.cMu.Unlock()
		return
	}
	c.stateID = stateID
	switch {
	case slot >= 0 && slot < len(c.items):
		c.items[slot] = item
	case slot == -1:
		c.carried = item
	}
	g.cMu.Unlock()
	g.emit(map[string]any{
		"ev": "container_slot", "windowId": id, "stateId": int(stateID),
		"slot": slot, "item": item,
	})
}

func (g *genClient) handleContainerClose(p map[string]any) {
	id := int(toInt64(p["windowId"]))
	g.cMu.Lock()
	c := g.container
	closed := c != nil && c.id == id
	if closed {
		g.container = nil
	}
	g.cMu.Unlock()
	if closed {
		g.emit(map[string]any{"ev": "container_close", "windowId": id})
	}
}

func (g *genClient) handleContainerProperty(p map[string]any) {
	id := int(toInt64(p["windowId"]))
	g.cMu.Lock()
	c := g.container
	open := c != nil && c.id == id
	g.cMu.Unlock()
	if !open {
		return
	}
	g.emit(map[string]any{
		"ev": "container_property", "windowId": id,
		"property": int(toInt64(p["property"])),
		"value":    int(toInt64(p["value"])),
	})
}

func (g *genClient) clearContainer(emitClose bool) {
	g.cMu.Lock()
	c := g.container
	g.container = nil
	g.cMu.Unlock()
	if emitClose && c != nil {
		g.emit(map[string]any{"ev": "container_close", "windowId": c.id})
	}
}

func (g *genClient) clickContainer(windowID, slot, button int) error {
	if button != 0 && button != 1 {
		return errors.New("只支持左键(0)和右键(1)")
	}
	if !g.hasSend("play", "window_click") {
		return fmt.Errorf("版本 %s 不支持容器点击", g.def.Version)
	}
	g.cMu.Lock()
	c := g.container
	if c == nil {
		g.cMu.Unlock()
		return errors.New("当前没有打开的容器")
	}
	if windowID < 0 {
		windowID = c.id
	}
	if windowID != c.id {
		g.cMu.Unlock()
		return errors.New("容器已关闭或已切换")
	}
	if slot < 0 || slot >= len(c.items) {
		g.cMu.Unlock()
		return fmt.Errorf("槽位 %d 超出范围（0~%d）", slot, len(c.items)-1)
	}
	stateID := c.stateID
	g.cMu.Unlock()

	params := map[string]any{
		"windowId":    windowID,
		"stateId":     stateID,
		"slot":        int16(slot),
		"mouseButton": int8(button),
		"mode":        0, // 普通点击；仅支持左键/右键
		// 不预测客户端槽位变化（1.21.5+ 这里是 HashedSlot 列表）；由服务器
		// 在处理后下发 window_items / set_slot 校正。空列表和空光标都合法。
		"changedSlots": []any{},
		"cursorItem":   nil,
	}
	return g.send("play", "window_click", params)
}

func (g *genClient) closeContainer(windowID int) error {
	if !g.hasSend("play", "close_window") {
		g.clearContainer(true)
		return nil
	}
	g.cMu.Lock()
	c := g.container
	if c == nil {
		g.cMu.Unlock()
		return errors.New("当前没有打开的容器")
	}
	if windowID < 0 || windowID == c.id {
		windowID = c.id
	} else {
		g.cMu.Unlock()
		return errors.New("容器已切换")
	}
	g.cMu.Unlock()
	if err := g.send("play", "close_window", map[string]any{"windowId": windowID}); err != nil {
		return err
	}
	g.cMu.Lock()
	if g.container != nil && g.container.id == windowID {
		g.container = nil
	}
	g.cMu.Unlock()
	g.emit(map[string]any{"ev": "container_close", "windowId": windowID})
	return nil
}

func (m *Manager) ContainerClick(id string, cmd map[string]any) {
	s := m.get(id)
	if s == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "未连接"})
		return
	}
	g := s.genClient()
	if g == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "当前连接不支持容器操作"})
		return
	}
	windowID := -1
	if _, ok := cmd["windowId"]; ok {
		windowID = int(numOf(cmd["windowId"], -1))
	}
	slot := int(numOf(cmd["slot"], -1))
	button := int(numOf(cmd["button"], 0))
	if err := g.clickContainer(windowID, slot, button); err != nil {
		emitSession(id, map[string]any{"ev": "error", "message": "容器操作失败: " + err.Error()})
	}
}

func (m *Manager) ContainerClose(id string, cmd map[string]any) {
	s := m.get(id)
	if s == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "未连接"})
		return
	}
	g := s.genClient()
	if g == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "当前连接不支持容器操作"})
		return
	}
	windowID := -1
	if _, ok := cmd["windowId"]; ok {
		windowID = int(numOf(cmd["windowId"], -1))
	}
	if err := g.closeContainer(windowID); err != nil {
		emitSession(id, map[string]any{"ev": "error", "message": "关闭容器失败: " + err.Error()})
	}
}
