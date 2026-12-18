package main

import (
	"bufio"
	"encoding/hex"
	"io"
	"net"
	"testing"
	"time"
)

func TestReconfigureWire(t *testing.T) {
	def, err := LoadProtoDefByVersion("26.3")
	if err != nil {
		t.Fatal(err)
	}
	client, server := net.Pipe()
	defer client.Close()
	defer server.Close()
	_ = server.SetDeadline(time.Now().Add(3 * time.Second))
	g := &genClient{def: def, conn: client, br: bufio.NewReader(client), threshold: -1, stopCh: make(chan struct{})}
	g.inGameFlag.Store(true)
	done := make(chan error, 1)
	go func() { done <- g.play() }()
	peer := &fakeSrv{def: def, conn: server, br: bufio.NewReader(server), threshold: -1}
	expect := func(id int32) {
		t.Helper()
		got, _, e := peer.readFrame()
		if e != nil || got != id {
			t.Fatalf("got 0x%x (%v), want 0x%x", got, e, id)
		}
	}
	// Literal IDs from the 26.3 packet table, deliberately not obtained through ProtoDef.
	if err = peer.writePacket(120, nil); err != nil {
		t.Fatal(err)
	}
	expect(16) // configuration_acknowledged
	expect(0)  // client_information
	if err = peer.writePacket(5, []byte{0x12, 0x34, 0x56, 0x78}); err != nil {
		t.Fatal(err)
	}
	id, payload, err := peer.readFrame()
	if err != nil || id != 5 || string(payload) != "\x12\x34\x56\x78" {
		t.Fatalf("bad config pong: %d %x %v", id, payload, err)
	}
	if err = peer.writePacket(3, nil); err != nil {
		t.Fatal(err)
	}
	expect(3) // finish_configuration acknowledgement
	if err = peer.writePacket(45, []byte{0, 0, 0, 0, 0, 0, 0, 7}); err != nil {
		t.Fatal(err)
	}
	expect(28) // play keep_alive after reconfiguration
	_ = server.Close()
	if err = <-done; err == nil {
		t.Fatal("EOF did not terminate play loop")
	} else if err != io.EOF && !g.inGameFlag.Load() {
		t.Fatal("play state not restored")
	}
}

func TestTeleportConfirmWire(t *testing.T) {
	for _, tc := range []struct{ name, wire string }{{"26.2", "25"}, {"26.3", "2540280000000000004050000000000000c02200000000000042b40000c1a00000"}} {
		t.Run(tc.name, func(t *testing.T) {
			def, e := LoadProtoDefByVersion(tc.name)
			if e != nil {
				t.Fatal(e)
			}
			c, peer := net.Pipe()
			defer c.Close()
			defer peer.Close()
			_ = peer.SetDeadline(time.Now().Add(2 * time.Second))
			g := &genClient{def: def, conn: c, threshold: -1}
			done := make(chan error, 1)
			go func() {
				done <- g.acceptPosition(map[string]any{"teleportId": 37, "x": 12.0, "y": 64.0, "z": -9.0, "yaw": 90.0, "pitch": -20.0})
			}()
			remote := &fakeSrv{conn: peer, br: bufio.NewReader(peer), threshold: -1}
			id, packet, e := remote.readFrame()
			if e != nil || id != 0 || hex.EncodeToString(packet) != tc.wire {
				t.Fatalf("received %d %x %v want %s", id, packet, e, tc.wire)
			}
			id, _, e = remote.readFrame()
			if e != nil {
				t.Fatal(e)
			}
			if tc.name == "26.2" {
				if id == 44 {
					t.Fatal("position acknowledgement missing")
				}
				id, _, e = remote.readFrame()
			}
			if e != nil || id != 44 {
				t.Fatalf("expected player_loaded, got %d %v", id, e)
			}
			if e = <-done; e != nil {
				t.Fatal(e)
			}
		})
	}
}
