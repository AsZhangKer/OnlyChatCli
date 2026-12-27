package main

import (
	"sort"
	"strconv"
)

// ─────────────────────────── TAB 顶栏 / 底栏 ───────────────────────────

func (g *genClient) handleTabHeader(p map[string]any) {
	hp, ha := compText(p["header"], g.def)
	fp, fa := compText(p["footer"], g.def)
	g.tabHeaderPlain, g.tabHeaderAnsi = hp, ha
	g.tabFooterPlain, g.tabFooterAnsi = fp, fa
	g.emit(map[string]any{
		"ev":     "tab_header",
		"header": hp, "headerAnsi": ha,
		"footer": fp, "footerAnsi": fa,
	})
}

// ─────────────────────────── 队伍（TAB 前缀/后缀） ───────────────────────────

type teamState struct {
	name        string
	prefixPlain string
	prefixAnsi  string
	suffixPlain string
	suffixAnsi  string
	color       int // -1 = 未指定
	members     map[string]bool
}

func teamModeName(v any) string {
	if s, ok := v.(string); ok {
		return s
	}
	switch int(toInt64(v)) {
	case 0:
		return "add"
	case 1:
		return "remove"
	case 2:
		return "change"
	case 3:
		return "join"
	case 4:
		return "leave"
	}
	return ""
}

func mcLegacyColorANSI(idx int) string {
	palette := [][3]int{
		{0, 0, 0}, {0, 0, 170}, {0, 170, 0}, {0, 170, 170},
		{170, 0, 0}, {170, 0, 170}, {255, 170, 0}, {170, 170, 170},
		{85, 85, 85}, {85, 85, 255}, {85, 255, 85}, {85, 255, 255},
		{255, 85, 85}, {255, 85, 255}, {255, 255, 85}, {255, 255, 255},
	}
	if idx < 0 || idx >= len(palette) {
		return ""
	}
	c := palette[idx]
	return "\x1b[38;2;" + strconv.Itoa(c[0]) + ";" + strconv.Itoa(c[1]) + ";" + strconv.Itoa(c[2]) + "m"
}

func (g *genClient) handleTeams(p map[string]any) {
	if g.teams == nil {
		g.teams = map[string]*teamState{}
	}
	if g.teamByPlayer == nil {
		g.teamByPlayer = map[string]string{}
	}
	teamName := strOf(p["team"])
	if teamName == "" {
		return
	}
	players := []string{}
	for _, raw := range listOf(p["players"]) {
		if s, ok := raw.(string); ok && s != "" {
			players = append(players, s)
		}
	}
	switch teamModeName(p["mode"]) {
	case "add":
		t := &teamState{name: teamName, color: -1, members: map[string]bool{}}
		t.prefixPlain, t.prefixAnsi = compText(p["prefix"], g.def)
		t.suffixPlain, t.suffixAnsi = compText(p["suffix"], g.def)
		if _, ok := p["formatting"]; ok {
			t.color = int(toInt64(p["formatting"]))
		}
		for _, pl := range players {
			if old := g.teams[g.teamByPlayer[pl]]; old != nil {
				delete(old.members, pl)
			}
			t.members[pl] = true
			g.teamByPlayer[pl] = teamName
		}
		g.teams[teamName] = t
	case "remove":
		if old := g.teams[teamName]; old != nil {
			for pl := range old.members {
				if g.teamByPlayer[pl] == teamName {
					delete(g.teamByPlayer, pl)
				}
			}
			delete(g.teams, teamName)
		}
	case "change":
		t := g.teams[teamName]
		if t == nil {
			t = &teamState{name: teamName, color: -1, members: map[string]bool{}}
			g.teams[teamName] = t
		}
		if raw, ok := p["prefix"]; ok {
			t.prefixPlain, t.prefixAnsi = compText(raw, g.def)
		}
		if raw, ok := p["suffix"]; ok {
			t.suffixPlain, t.suffixAnsi = compText(raw, g.def)
		}
		if _, ok := p["formatting"]; ok {
			t.color = int(toInt64(p["formatting"]))
		}
	case "join":
		t := g.teams[teamName]
		if t == nil {
			return
		}
		for _, pl := range players {
			if old := g.teams[g.teamByPlayer[pl]]; old != nil {
				delete(old.members, pl)
			}
			t.members[pl] = true
			g.teamByPlayer[pl] = teamName
		}
	case "leave":
		t := g.teams[teamName]
		if t == nil {
			return
		}
		for _, pl := range players {
			delete(t.members, pl)
			if g.teamByPlayer[pl] == teamName {
				delete(g.teamByPlayer, pl)
			}
		}
	default:
		return
	}
	g.pMu.Lock()
	g.emitPlayersLocked()
	g.pMu.Unlock()
	// Scoreboard plugins commonly put the visible line text in team prefix/suffix
	// and use an invisible score holder (e.g. §1). Refresh rows after team updates.
	g.emitScoreboard()
}

// scoreEntryDisplay resolves a scoreboard line's visible text, applying team
// prefix/suffix/color just like vanilla does for score holders.
func (g *genClient) scoreEntryDisplay(entry string, hasDisplay bool, dispPlain, dispAnsi string) (string, string) {
	plain, ansi := entry, entry
	if hasDisplay {
		plain, ansi = dispPlain, dispAnsi
	}
	if g.teams != nil && g.teamByPlayer != nil {
		if t := g.teams[g.teamByPlayer[entry]]; t != nil {
			plain = t.prefixPlain + plain + t.suffixPlain
			ansi = t.prefixAnsi + mcLegacyColorANSI(t.color) + ansi + "\x1b[0m" + t.suffixAnsi
		}
	}
	return plain, ansi
}

func (g *genClient) displayForPlayer(pl *genPlayer) (string, string) {
	if pl.DisplayPlain != "" || pl.DisplayAnsi != "" {
		return pl.DisplayPlain, pl.DisplayAnsi
	}
	if g.teams == nil || g.teamByPlayer == nil {
		return "", ""
	}
	t := g.teams[g.teamByPlayer[pl.Name]]
	if t == nil {
		return "", ""
	}
	plain := t.prefixPlain + pl.Name + t.suffixPlain
	ansi := t.prefixAnsi + mcLegacyColorANSI(t.color) + pl.Name + "\x1b[0m" + t.suffixAnsi
	return plain, ansi
}

// ─────────────────────────── 计分板（侧边栏） ───────────────────────────

type scoreFormatState struct {
	override bool // false = 跟随 objective 的默认格式
	blank    bool
	fixed    bool
	plain    string
	ansi     string
}

type scoreEntryState struct {
	value      int
	hasDisplay bool
	dispPlain  string
	dispAnsi   string
	format     scoreFormatState
}

type scoreObjectiveState struct {
	name       string
	titlePlain string
	titleAnsi  string
	format     scoreFormatState
	scores     map[string]*scoreEntryState
}

func parseScoreFormat(format, styling any, def *ProtoDef) scoreFormatState {
	if format == nil {
		return scoreFormatState{}
	}
	f := scoreFormatState{override: true}
	switch int(toInt64(format)) {
	case 0: // blank
		f.blank = true
	case 2: // fixed component
		f.fixed = true
		f.plain, f.ansi = compText(styling, def)
	case 1: // styled number: keep the number visible
	default:
	}
	return f
}

func (g *genClient) ensureObjective(name string) *scoreObjectiveState {
	if g.scoreObjectives == nil {
		g.scoreObjectives = map[string]*scoreObjectiveState{}
	}
	obj := g.scoreObjectives[name]
	if obj == nil {
		obj = &scoreObjectiveState{name: name, scores: map[string]*scoreEntryState{}}
		g.scoreObjectives[name] = obj
	}
	return obj
}

func (g *genClient) handleScoreboardDisplay(p map[string]any) {
	pos := int(toInt64(p["position"]))
	if pos != 1 { // 1 = sidebar
		return
	}
	g.sidebarObjective = strOf(p["name"])
	g.emitScoreboard()
}

func (g *genClient) handleScoreboardObjective(p map[string]any) {
	name := strOf(p["name"])
	action := int(toInt64(p["action"]))
	switch action {
	case 0: // create
		obj := g.ensureObjective(name)
		obj.titlePlain, obj.titleAnsi = compText(p["displayText"], g.def)
		obj.format = parseScoreFormat(p["number_format"], p["styling"], g.def)
	case 1: // remove
		delete(g.scoreObjectives, name)
		if g.sidebarObjective == name {
			g.sidebarObjective = ""
		}
	case 2: // update title
		obj := g.scoreObjectives[name]
		if obj == nil {
			obj = g.ensureObjective(name)
		}
		obj.titlePlain, obj.titleAnsi = compText(p["displayText"], g.def)
		obj.format = parseScoreFormat(p["number_format"], p["styling"], g.def)
	}
	g.emitScoreboard()
}

func (g *genClient) handleScoreboardScore(p map[string]any) {
	objName := strOf(p["scoreName"])
	entryName := strOf(p["itemName"])
	if objName == "" {
		return
	}
	obj := g.ensureObjective(objName)
	if actionRaw, legacy := p["action"]; legacy {
		if int(toInt64(actionRaw)) == 1 { // legacy remove score
			delete(obj.scores, entryName)
			g.emitScoreboard()
			return
		}
	}
	ent := obj.scores[entryName]
	if ent == nil {
		ent = &scoreEntryState{}
		obj.scores[entryName] = ent
	}
	ent.value = int(toInt64(p["value"]))
	if raw, ok := p["display_name"]; ok {
		if raw == nil {
			ent.hasDisplay = false
			ent.dispPlain, ent.dispAnsi = "", ""
		} else {
			ent.hasDisplay = true
			ent.dispPlain, ent.dispAnsi = compText(raw, g.def)
		}
	}
	if raw, ok := p["number_format"]; ok {
		ent.format = parseScoreFormat(raw, p["styling"], g.def)
	}
	g.emitScoreboard()
}

func (g *genClient) handleResetScore(p map[string]any) {
	entryName := strOf(p["entity_name"])
	if entryName == "" {
		return
	}
	if raw, ok := p["objective_name"]; ok && raw != nil {
		if obj := g.scoreObjectives[strOf(raw)]; obj != nil {
			delete(obj.scores, entryName)
		}
	} else {
		for _, obj := range g.scoreObjectives {
			delete(obj.scores, entryName)
		}
	}
	g.emitScoreboard()
}

func (g *genClient) emitScoreboard() {
	ev := map[string]any{"ev": "scoreboard", "present": false}
	obj := g.scoreObjectives[g.sidebarObjective]
	if g.sidebarObjective != "" && obj != nil {
		ev["present"] = true
		ev["objective"] = obj.name
		ev["title"] = obj.titlePlain
		ev["titleAnsi"] = obj.titleAnsi
		type row struct {
			entry *scoreEntryState
			name  string
		}
		rows := make([]row, 0, len(obj.scores))
		for name, ent := range obj.scores {
			rows = append(rows, row{entry: ent, name: name})
		}
		sort.SliceStable(rows, func(i, j int) bool {
			if rows[i].entry.value != rows[j].entry.value {
				return rows[i].entry.value > rows[j].entry.value
			}
			return rows[i].name < rows[j].name
		})
		if len(rows) > 128 {
			rows = rows[:128]
		}
		out := make([]map[string]any, 0, len(rows))
		for _, r := range rows {
			textPlain, textAnsi := g.scoreEntryDisplay(r.name, r.entry.hasDisplay,
				r.entry.dispPlain, r.entry.dispAnsi)
			item := map[string]any{
				"text": textPlain, "textAnsi": textAnsi,
				"value": r.entry.value,
			}
			f := obj.format
			if r.entry.format.override {
				f = r.entry.format
			}
			if f.fixed {
				item["valueText"] = f.plain
				item["valueAnsi"] = f.ansi
			} else if f.blank {
				item["hideNumber"] = true
			} else {
				item["valueText"] = strconv.Itoa(r.entry.value)
				item["valueAnsi"] = strconv.Itoa(r.entry.value)
			}
			out = append(out, item)
		}
		ev["entries"] = out
	} else {
		ev["entries"] = []any{}
	}
	g.emit(ev)
}

// ─────────────────────────── BossBar ───────────────────────────

type bossBarState struct {
	id         string
	titlePlain string
	titleAnsi  string
	health     float64
	color      int
	overlay    int
	flags      int
}

func (g *genClient) handleBossBar(p map[string]any) {
	id := strOf(p["entityUUID"])
	action := int(toInt64(p["action"]))
	idx := -1
	for i, b := range g.bossbars {
		if b.id == id {
			idx = i
			break
		}
	}
	switch action {
	case 0: // add
		plain, ansi := compText(p["title"], g.def)
		b := &bossBarState{
			id: id, titlePlain: plain, titleAnsi: ansi,
			health:  toF64(p["health"]),
			color:   int(toInt64(p["color"])),
			overlay: int(toInt64(p["dividers"])),
			flags:   int(toInt64(p["flags"])),
		}
		if idx >= 0 {
			g.bossbars[idx] = b
		} else {
			g.bossbars = append(g.bossbars, b)
		}
	case 1: // remove
		if idx >= 0 {
			g.bossbars = append(g.bossbars[:idx], g.bossbars[idx+1:]...)
		}
	case 2: // update health
		if idx >= 0 {
			g.bossbars[idx].health = toF64(p["health"])
		}
	case 3: // update title
		if idx >= 0 {
			g.bossbars[idx].titlePlain, g.bossbars[idx].titleAnsi = compText(p["title"], g.def)
		}
	case 4: // update style (color + overlay)
		if idx >= 0 {
			g.bossbars[idx].color = int(toInt64(p["color"]))
			g.bossbars[idx].overlay = int(toInt64(p["dividers"]))
		}
	case 5: // update flags
		if idx >= 0 {
			g.bossbars[idx].flags = int(toInt64(p["flags"]))
		}
	default:
		return
	}
	g.emitBossbars()
}

func (g *genClient) emitBossbars() {
	list := make([]map[string]any, 0, len(g.bossbars))
	for _, b := range g.bossbars {
		list = append(list, map[string]any{
			"id":        b.id,
			"title":     b.titlePlain,
			"titleAnsi": b.titleAnsi,
			"health":    b.health,
			"color":     b.color,
			"overlay":   b.overlay,
			"flags":     b.flags,
		})
	}
	g.emit(map[string]any{"ev": "bossbars", "list": list})
}

// resetHud clears per-server overlay data when a session reconnects/transfers.
func (g *genClient) resetHud() {
	g.tabHeaderPlain, g.tabHeaderAnsi = "", ""
	g.tabFooterPlain, g.tabFooterAnsi = "", ""
	g.scoreObjectives = nil
	g.sidebarObjective = ""
	g.bossbars = nil
	g.teams = nil
	g.teamByPlayer = nil
}
