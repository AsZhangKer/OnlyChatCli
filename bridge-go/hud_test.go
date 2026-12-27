package main

import (
	"bufio"
	"encoding/json"
	"net"
	"strings"
	"testing"
	"time"
)

func componentWire(def *ProtoDef, v any) any {
	if def.Protocol >= 765 {
		return toNBTValue(v)
	}
	b, _ := json.Marshal(v)
	return string(b)
}

func waitEventMatching(t *testing.T, ch <-chan map[string]any, kind string, pred func(map[string]any) bool) map[string]any {
	t.Helper()
	deadline := time.After(3 * time.Second)
	for {
		select {
		case ev := <-ch:
			if ev["ev"] == kind && (pred == nil || pred(ev)) {
				return ev
			}
		case <-deadline:
			t.Fatalf("timed out waiting for %s", kind)
		}
	}
}

func TestTabScoreboardBossbarAcrossVersions(t *testing.T) {
	for _, version := range supportedVersions() {
		t.Run(version, func(t *testing.T) {
			def, err := LoadProtoDefByVersion(version)
			if err != nil {
				t.Fatal(err)
			}
			client, server := net.Pipe()
			defer client.Close()
			defer server.Close()
			if err := server.SetDeadline(time.Now().Add(8 * time.Second)); err != nil {
				t.Fatal(err)
			}
			events := make(chan map[string]any, 512)
			g := &genClient{def: def, conn: client, br: bufio.NewReader(client), threshold: -1,
				players: make(map[string]*genPlayer), opt: genOptions{Emit: func(ev map[string]any) {
					events <- ev
				}}}
			done := make(chan error, 1)
			go func() { done <- g.play() }()
			peer := &fakeSrv{def: def, conn: server, br: bufio.NewReader(server), threshold: -1}

			// TAB header/footer with a translatable component and emoji/punctuation.
			header := componentWire(def, map[string]any{
				"translate": "multiplayer.player.joined",
				"with":      []any{map[string]any{"text": "STAR", "color": "gold"}},
			})
			footer := componentWire(def, map[string]any{"text": "欢迎来到测试服", "color": "aqua"})
			if err := peer.send("play", "playerlist_header", map[string]any{
				"header": header, "footer": footer,
			}); err != nil {
				t.Fatal(err)
			}
			th := waitEventMatching(t, events, "tab_header", nil)
			if th["header"] != "STAR加入了游戏" || th["footer"] != "欢迎来到测试服" {
				t.Fatalf("tab header/footer = %#v", th)
			}
			if !strings.Contains(th["headerAnsi"].(string), "255;170;0") {
				t.Fatalf("header style lost: %q", th["headerAnsi"])
			}

			// TAB member with custom display name, ping and listed flag.
			steveUUID := "12345678-1234-5678-1234-567812345678"
			alexUUID := "22345678-1234-5678-1234-567812345678"
			display := map[string]any{
				"text": "[VIP] ", "color": "gold",
				"extra": []any{map[string]any{"text": "Steve", "color": "green"}},
			}
			if def.Protocol <= 760 {
				err = peer.send("play", "player_info", map[string]any{
					"action": "add_player",
					"data": []any{
						map[string]any{
							"uuid": steveUUID, "name": "Steve", "properties": []any{},
							"gamemode": 0, "ping": 42,
							"displayName": componentWire(def, display),
						},
						map[string]any{
							"uuid": alexUUID, "name": "Alex", "properties": []any{},
							"gamemode": 0, "ping": 15, "displayName": nil,
						},
					},
				})
			} else {
				err = peer.send("play", "player_info", map[string]any{
					"action": map[string]any{"add_player": true, "update_game_mode": true,
						"update_listed": true, "update_latency": true, "update_display_name": true},
					"data": []any{
						map[string]any{
							"uuid":     steveUUID,
							"player":   map[string]any{"name": "Steve", "properties": []any{}},
							"gamemode": 0, "listed": 1, "latency": 42,
							"displayName": componentWire(def, display),
						},
						map[string]any{
							"uuid":     alexUUID,
							"player":   map[string]any{"name": "Alex", "properties": []any{}},
							"gamemode": 0, "listed": 1, "latency": 15,
							"displayName": nil,
						},
					},
				})
			}
			if err != nil {
				t.Fatal(err)
			}
			pev := waitEventMatching(t, events, "players", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				return len(list) == 2
			})
			plist := pev["list"].([]map[string]any)
			p := plist[0]
			if p["display"] != "[VIP] Steve" || p["listed"] != true || toInt64(p["ping"]) != 42 {
				t.Fatalf("player entry = %#v", p)
			}
			if !strings.Contains(p["displayAnsi"].(string), "255;170;0") {
				t.Fatalf("display style lost: %q", p["displayAnsi"])
			}

			// Team prefix/suffix/color applies when no custom display name is sent.
			teamParams := map[string]any{
				"team": "red", "name": componentWire(def, map[string]any{"text": "Red"}),
				"friendlyFire": 0, "flags": map[string]any{},
				"nameTagVisibility": "always", "collisionRule": "always", "formatting": 12,
				"prefix":  componentWire(def, map[string]any{"text": "[RED] ", "color": "red"}),
				"suffix":  componentWire(def, map[string]any{"text": "!", "color": "gray"}),
				"players": []any{"Alex"},
			}
			if def.Protocol >= 771 {
				teamParams["mode"] = "add"
			} else {
				teamParams["mode"] = 0
			}
			if err := peer.send("play", "teams", teamParams); err != nil {
				t.Fatal(err)
			}
			pev = waitEventMatching(t, events, "players", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				if len(list) != 2 {
					return false
				}
				d, _ := list[1]["display"].(string)
				return d != ""
			})
			plist = pev["list"].([]map[string]any)
			if plist[1]["display"] != "[RED] Alex!" {
				t.Fatalf("team display = %#v", plist[1])
			}
			teamAnsi, _ := plist[1]["displayAnsi"].(string)
			if !strings.Contains(teamAnsi, "255;85;85m") ||
				!strings.Contains(teamAnsi, "170;170;170m") {
				t.Fatalf("team display style lost: %q", teamAnsi)
			}

			// Scoreboard: create sidebar objective, add scores, update title.
			titleComp := componentWire(def, map[string]any{
				"translate": "chat.type.text",
				"with":      []any{map[string]any{"text": "BOSS", "color": "red"}, map[string]any{"text": "排行榜"}},
			})
			if err := peer.send("play", "scoreboard_display_objective", map[string]any{
				"position": 1, "name": "side",
			}); err != nil {
				t.Fatal(err)
			}
			if err := peer.send("play", "scoreboard_objective", map[string]any{
				"name": "side", "action": 0, "displayText": titleComp, "type": 0,
				"number_format": nil, "styling": nil,
			}); err != nil {
				t.Fatal(err)
			}
			for _, sc := range []struct {
				name  string
				value int
			}{{"Gold", 10}, {"Iron", 25}} {
				if err := peer.send("play", "scoreboard_score", map[string]any{
					"itemName": sc.name, "action": 0, "scoreName": "side", "value": sc.value,
					"display_name": nil, "number_format": nil, "styling": nil,
				}); err != nil {
					t.Fatal(err)
				}
			}
			sb := waitEventMatching(t, events, "scoreboard", func(ev map[string]any) bool {
				rows, _ := ev["entries"].([]map[string]any)
				return ev["present"] == true && len(rows) == 2
			})
			if sb["title"] != "<BOSS> 排行榜" {
				t.Fatalf("scoreboard title = %q", sb["title"])
			}
			rows := sb["entries"].([]map[string]any)
			if rows[0]["text"] != "Iron" || toInt64(rows[0]["value"]) != 25 ||
				rows[1]["text"] != "Gold" || toInt64(rows[1]["value"]) != 10 {
				t.Fatalf("scoreboard rows = %#v", rows)
			}
			if err := peer.send("play", "scoreboard_objective", map[string]any{
				"name": "side", "action": 2,
				"displayText": componentWire(def, map[string]any{"text": "新标题", "color": "yellow"}),
				"type":        0, "number_format": nil, "styling": nil,
			}); err != nil {
				t.Fatal(err)
			}
			sb = waitEventMatching(t, events, "scoreboard", func(ev map[string]any) bool {
				return ev["title"] == "新标题"
			})
			if sb["present"] != true {
				t.Fatalf("updated scoreboard = %#v", sb)
			}
			// Scoreboard line text supplied via team prefix/suffix (common plugin pattern).
			joinMode := any(3)
			if def.Protocol >= 771 {
				joinMode = "join"
			}
			if err := peer.send("play", "teams", map[string]any{
				"team": "red", "mode": joinMode, "players": []any{"Gold"},
			}); err != nil {
				t.Fatal(err)
			}
			sb = waitEventMatching(t, events, "scoreboard", func(ev map[string]any) bool {
				rows, _ := ev["entries"].([]map[string]any)
				if len(rows) != 2 {
					return false
				}
				s, _ := rows[1]["textAnsi"].(string)
				return strings.Contains(s, "255;85;85m")
			})
			rows = sb["entries"].([]map[string]any)
			goldAnsi, _ := rows[1]["textAnsi"].(string)
			if rows[1]["text"] != "[RED] Gold!" ||
				!strings.Contains(goldAnsi, "255;85;85m") ||
				!strings.Contains(goldAnsi, "170;170;170m") {
				t.Fatalf("team scoreboard row = %#v (ansi=%q)", rows[1], goldAnsi)
			}
			if def.HasPacket("play", "toClient", "reset_score") {
				if err := peer.send("play", "reset_score", map[string]any{
					"entity_name": "Gold", "objective_name": "side",
				}); err != nil {
					t.Fatal(err)
				}
				waitEventMatching(t, events, "scoreboard", func(ev map[string]any) bool {
					rows, _ := ev["entries"].([]map[string]any)
					return len(rows) == 1
				})
			}
			if err := peer.send("play", "scoreboard_objective", map[string]any{
				"name": "side", "action": 1,
			}); err != nil {
				t.Fatal(err)
			}
			waitEventMatching(t, events, "scoreboard", func(ev map[string]any) bool {
				return ev["present"] == false
			})

			// BossBar: add two, update health/title/style, remove second.
			bar1 := "11111111-1111-1111-1111-111111111111"
			bar2 := "22222222-2222-2222-2222-222222222222"
			if err := peer.send("play", "boss_bar", map[string]any{
				"entityUUID": bar1, "action": 0,
				"title":  componentWire(def, map[string]any{"text": "末影龙", "color": "red"}),
				"health": float32(0.75), "color": 2, "dividers": 1, "flags": 1,
			}); err != nil {
				t.Fatal(err)
			}
			if err := peer.send("play", "boss_bar", map[string]any{
				"entityUUID": bar2, "action": 0,
				"title":  componentWire(def, map[string]any{"text": "第二条", "color": "blue"}),
				"health": float32(0.5), "color": 1, "dividers": 0, "flags": 0,
			}); err != nil {
				t.Fatal(err)
			}
			bb := waitEventMatching(t, events, "bossbars", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				return len(list) == 2
			})
			blist := bb["list"].([]map[string]any)
			if blist[0]["title"] != "末影龙" || blist[1]["title"] != "第二条" ||
				toInt64(blist[0]["color"]) != 2 || toInt64(blist[0]["overlay"]) != 1 {
				t.Fatalf("bossbars = %#v", blist)
			}
			if err := peer.send("play", "boss_bar", map[string]any{
				"entityUUID": bar1, "action": 2, "health": float32(0.25),
			}); err != nil {
				t.Fatal(err)
			}
			bb = waitEventMatching(t, events, "bossbars", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				return len(list) == 2 && toF64(list[0]["health"]) < 0.3
			})
			if err := peer.send("play", "boss_bar", map[string]any{
				"entityUUID": bar1, "action": 3,
				"title": componentWire(def, map[string]any{"text": "新Boss", "color": "green"}),
			}); err != nil {
				t.Fatal(err)
			}
			waitEventMatching(t, events, "bossbars", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				return list[0]["title"] == "新Boss"
			})
			if err := peer.send("play", "boss_bar", map[string]any{
				"entityUUID": bar1, "action": 4, "color": 1, "dividers": 2,
			}); err != nil {
				t.Fatal(err)
			}
			waitEventMatching(t, events, "bossbars", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				return toInt64(list[0]["color"]) == 1 && toInt64(list[0]["overlay"]) == 2
			})
			if err := peer.send("play", "boss_bar", map[string]any{
				"entityUUID": bar2, "action": 1,
			}); err != nil {
				t.Fatal(err)
			}
			waitEventMatching(t, events, "bossbars", func(ev map[string]any) bool {
				list, _ := ev["list"].([]map[string]any)
				return len(list) == 1
			})

			_ = server.Close()
			select {
			case <-done:
			case <-time.After(2 * time.Second):
				t.Fatal("play loop did not exit")
			}
		})
	}
}
