package main

import (
	"bufio"
	"net"
	"reflect"
	"testing"
	"time"
)

func waitEvent(t *testing.T, ch <-chan map[string]any, kind string) map[string]any {
	t.Helper()
	select {
	case ev := <-ch:
		if ev["ev"] != kind {
			t.Fatalf("got event %v, want %s", ev, kind)
		}
		return ev
	case <-time.After(2 * time.Second):
		t.Fatalf("timed out waiting for %s", kind)
	}
	return nil
}

func testContainerSlot(def *ProtoDef, modern bool, id int, name, lore string) map[string]any {
	if !modern {
		nbt := nbtCompound{}
		if name != "" || lore != "" {
			display := nbtCompound{}
			if name != "" {
				display["Name"] = `{"text":"` + name + `","color":"gold"}`
			}
			if lore != "" {
				display["Lore"] = []any{`{"text":"` + lore + `"}`}
			}
			nbt["display"] = display
		}
		return map[string]any{"present": true, "itemId": id, "itemCount": 1, "nbtData": nbt}
	}
	comps := []any{}
	if name != "" {
		comps = append(comps, map[string]any{"type": "custom_name", "data": nbtCompound{"text": name}})
	}
	if lore != "" {
		comps = append(comps, map[string]any{"type": "lore", "data": []any{nbtCompound{"text": lore}}})
	}
	return map[string]any{
		"itemCount": 1, "itemId": id,
		"addedComponentCount": len(comps), "removedComponentCount": 0,
		"components": comps, "removeComponents": []any{},
	}
}

func emptyContainerSlot(modern bool) map[string]any {
	if modern {
		return map[string]any{"itemCount": 0}
	}
	return map[string]any{"present": false}
}

func TestItemNameTables(t *testing.T) {
	for _, version := range supportedVersions() {
		def, err := LoadProtoDefByVersion(version)
		if err != nil {
			t.Fatal(err)
		}
		if def.itemName(0) != "air" {
			t.Fatalf("%s: id 0 = %q", version, def.itemName(0))
		}
		found := map[string]bool{}
		for id := 0; id < 4000; id++ {
			switch def.itemName(id) {
			case "dirt", "diamond":
				found[def.itemName(id)] = true
			}
		}
		if !found["dirt"] || !found["diamond"] {
			t.Fatalf("%s: missing dirt/diamond names: %v", version, found)
		}
		if def.itemName(-1) != "" || def.itemName(99999) != "" {
			t.Fatalf("%s: invalid id resolved", version)
		}
	}
}

func TestContainerWireAcrossVersions(t *testing.T) {
	for _, version := range supportedVersions() {
		t.Run(version, func(t *testing.T) {
			def, err := LoadProtoDefByVersion(version)
			if err != nil {
				t.Fatal(err)
			}
			client, server := net.Pipe()
			defer client.Close()
			defer server.Close()
			if err := server.SetDeadline(time.Now().Add(5 * time.Second)); err != nil {
				t.Fatal(err)
			}
			events := make(chan map[string]any, 64)
			g := &genClient{def: def, conn: client, br: bufio.NewReader(client), threshold: -1,
				players: map[string]*genPlayer{}, opt: genOptions{Emit: func(ev map[string]any) {
					events <- ev
				}, Log: func(f string, a ...any) { t.Logf(f, a...) }}}
			done := make(chan error, 1)
			go func() { done <- g.play() }()
			peer := &fakeSrv{def: def, conn: server, br: bufio.NewReader(server), threshold: -1}
			modernSlot := def.Protocol >= 766
			modernTitle := def.Protocol >= 765

			title := any(`{"text":"区服选择"}`)
			if modernTitle {
				title = nbtCompound{"text": "区服选择"}
			}
			if err := peer.send("play", "open_window", map[string]any{
				"windowId": 7, "inventoryType": 0, "windowTitle": title,
			}); err != nil {
				t.Fatal(err)
			}
			open := waitEvent(t, events, "container_open")
			if toInt64(open["windowId"]) != 7 || open["title"] != "区服选择" {
				t.Fatalf("bad open event: %v", open)
			}

			first := testContainerSlot(def, modernSlot, 340, "一区-小游戏", "左键进入")
			items := []any{first, emptyContainerSlot(modernSlot), testContainerSlot(def, modernSlot, 1, "", "")}
			params := map[string]any{"windowId": 7, "stateId": 41,
				"carriedItem": emptyContainerSlot(modernSlot), "items": items}
			if !def.HasPacket("play", "toClient", "window_items") {
				t.Fatal("missing window_items")
			}
			if err := peer.send("play", "window_items", params); err != nil {
				t.Fatal(err)
			}
			ev := waitEvent(t, events, "container_items")
			list := ev["items"].([]any)
			if len(list) != 3 {
				t.Fatalf("items = %v", list)
			}
			item := list[0].(map[string]any)
			if toInt64(item["id"]) != 340 || item["name"] != "一区-小游戏" {
				t.Fatalf("item = %v", item)
			}
			if want := def.itemName(340); want == "" || item["item"] != want {
				t.Fatalf("item key = %v, want %q", item["item"], want)
			}
			if !reflect.DeepEqual(item["lore"], []string{"左键进入"}) {
				t.Fatalf("lore = %#v", item["lore"])
			}
			if list[1] != nil {
				t.Fatalf("empty slot decoded as %v", list[1])
			}
			if v, ok := list[2].(map[string]any); !ok || v["name"] != nil || v["item"] != def.itemName(1) {
				t.Fatalf("unnamed slot = %v", list[2])
			}

			// set_slot replaces one slot, including a rename and extra lore.
			slotParams := map[string]any{"windowId": 7, "slot": 1, "stateId": 42,
				"item": testContainerSlot(def, modernSlot, 54, "新标题", "第二行")}
			if err := peer.send("play", "set_slot", slotParams); err != nil {
				t.Fatal(err)
			}
			ev = waitEvent(t, events, "container_slot")
			changed := ev["item"].(map[string]any)
			if toInt64(ev["slot"]) != 1 || changed["name"] != "新标题" {
				t.Fatalf("set_slot event = %v", ev)
			}

			// Both mouse buttons go through the real packet encoder.
			for _, button := range []int{0, 1} {
				result := make(chan error, 1)
				go func(b int) { result <- g.clickContainer(7, 1, b) }(button)
				name, p, err := peer.readPacket("play")
				if err != nil || name != "window_click" {
					t.Fatalf("window_click: name=%s err=%v", name, err)
				}
				if toInt64(p["windowId"]) != 7 || toInt64(p["slot"]) != 1 || toInt64(p["mouseButton"]) != int64(button) || toInt64(p["mode"]) != 0 {
					t.Fatalf("click payload = %v", p)
				}
				cursor := asMap(p["cursorItem"])
				cursorEmpty := p["cursorItem"] == nil || (cursor != nil && cursor["present"] == false) ||
					(cursor != nil && toInt64(cursor["itemCount"]) == 0)
				if !cursorEmpty || len(toAnySlice(p["changedSlots"])) != 0 {
					t.Fatalf("unexpected predicted slots: %v", p)
				}
				if err := <-result; err != nil {
					t.Fatal(err)
				}
			}
			if err := g.clickContainer(7, 99, 0); err == nil {
				t.Fatal("out of range slot accepted")
			}
			if err := g.clickContainer(7, 1, 2); err == nil {
				t.Fatal("invalid button accepted")
			}

			// Server-side property update and close are accepted.
			if err := peer.send("play", "craft_progress_bar", map[string]any{
				"windowId": 7, "property": 1, "value": 2,
			}); err != nil {
				t.Fatal(err)
			}
			waitEvent(t, events, "container_property")
			result := make(chan error, 1)
			go func() { result <- g.closeContainer(7) }()
			name, p, err := peer.readPacket("play")
			if err != nil || name != "close_window" || toInt64(p["windowId"]) != 7 {
				t.Fatalf("close_window: name=%s p=%v err=%v", name, p, err)
			}
			if err := <-result; err != nil {
				t.Fatal(err)
			}
			waitEvent(t, events, "container_close")
			if err := g.clickContainer(7, 0, 0); err == nil {
				t.Fatal("click after close accepted")
			}
			_ = server.Close()
			select {
			case <-done:
			case <-time.After(time.Second):
				t.Fatal("play loop did not exit")
			}
		})
	}
}
