package main

import (
	"bufio"
	"encoding/hex"
	"net"
	"testing"
	"time"
)

// Exercise both removal packet formats through the play loop, not just the
// handlers: a stale order slot used to reappear whenever its UUID rejoined.
func TestPlayerListLeaveAndRejoin(t *testing.T) {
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
			snapshots := make(chan []map[string]any, 1)
			g := &genClient{def: def, conn: client, br: bufio.NewReader(client), threshold: -1,
				players: make(map[string]*genPlayer), opt: genOptions{Emit: func(ev map[string]any) {
					if ev["ev"] == "players" {
						snapshots <- ev["list"].([]map[string]any)
					}
				}}}
			done := make(chan error, 1)
			go func() { done <- g.play() }()
			peer := &fakeSrv{def: def, conn: server, br: bufio.NewReader(server), threshold: -1}
			_, modern := def.PacketID("play", "toClient", "player_remove")
			wireUUID := func(id byte) []byte {
				return append(make([]byte, 15), id)
			}
			add := func(id byte, name string, ping byte) {
				t.Helper()
				flags := byte(0) // legacy add_player
				if modern {
					flags = 0x19 // add_player + update_listed + update_latency
				}
				body := append([]byte{flags, 1}, wireUUID(id)...)
				body = append(body, byte(len(name)))
				body = append(body, name...)
				if modern {
					body = append(body, 0, 1, ping) // properties, listed, latency
				} else {
					body = append(body, 0, 0, ping, 0) // properties, gamemode, latency, display name
					if def.Protocol >= 759 {
						body = append(body, 0) // optional profile key absent
					}
				}
				if err := peer.sendRaw("play", "player_info", body); err != nil {
					t.Fatal(err)
				}
			}
			remove := func(ids ...byte) {
				t.Helper()
				packet, body := "player_remove", []byte{byte(len(ids))}
				if !modern {
					packet, body = "player_info", append([]byte{4}, body...) // legacy remove_player
				}
				for _, id := range ids {
					body = append(body, wireUUID(id)...)
				}
				if err := peer.sendRaw("play", packet, body); err != nil {
					t.Fatal(err)
				}
			}
			type entry struct {
				id   byte
				name string
				ping int32
			}
			expect := func(want ...entry) {
				t.Helper()
				select {
				case list := <-snapshots:
					if len(list) != len(want) {
						t.Fatalf("got %d players %v, want %d: %v", len(list), list, len(want), want)
					}
					for i, e := range want {
						wantUUID := "00000000-0000-0000-0000-0000000000" + hex.EncodeToString([]byte{e.id})
						if list[i]["uuid"] != wantUUID || list[i]["name"] != e.name || list[i]["ping"] != e.ping {
							t.Fatalf("player %d: got %v, want %v (%s)", i, list[i], e, wantUUID)
						}
					}
				case <-time.After(time.Second):
					t.Fatal("no players event after packet")
				}
			}
			alice, bob := entry{1, "Alice", 20}, entry{2, "Bob", 30}
			add(alice.id, alice.name, byte(alice.ping))
			expect(alice)
			add(bob.id, bob.name, byte(bob.ping))
			expect(alice, bob)
			for range 6 {
				remove(alice.id)
				expect(bob)
				remove(alice.id, 99) // repeated and unknown removals are harmless
				expect(bob)
				alice.ping++
				add(alice.id, alice.name, byte(alice.ping))
				expect(bob, alice)
			}
			// Updating an existing UUID is not a second join.
			alice.ping++
			add(alice.id, alice.name, byte(alice.ping))
			expect(bob, alice)
			remove(bob.id, alice.id)
			expect()
			_ = server.Close()
			select {
			case <-done:
			case <-time.After(time.Second):
				t.Fatal("play loop did not exit")
			}
			if len(g.players) != 0 || len(g.playerSeq) != 0 {
				t.Fatalf("stale players/order after removal: %v / %v", g.players, g.playerSeq)
			}
			if g.playerName("00000000-0000-0000-0000-000000000001") != "" {
				t.Fatal("removed player still resolves by UUID")
			}
		})
	}
}
