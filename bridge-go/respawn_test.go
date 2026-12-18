package main

import (
	"bufio"
	"encoding/binary"
	"fmt"
	"math"
	"net"
	"testing"
	"time"
)

func TestRespawnPacketAcrossVersions(t *testing.T) {
	versions := append(supportedVersions(), "26.x")
	for _, version := range versions {
		t.Run(version, func(t *testing.T) {
			def, err := LoadProtoDefByVersion(version)
			if err != nil {
				t.Fatal(err)
			}
			id, ok := def.PacketID("play", "toServer", "client_command")
			if !ok {
				t.Fatal("missing client command")
			}
			if def.Protocol == 777 && id != 12 {
				t.Fatalf("26.3 client command ID = %d, want 12", id)
			}
			payload, err := def.EncodeParams("play", "toServer", "client_command", map[string]any{"actionId": "perform_respawn"})
			if err != nil || string(payload) != "\x00" {
				t.Fatalf("respawn payload = %x, err = %v; want 00", payload, err)
			}
		})
	}
}

func TestAutomaticRespawnOncePerDeath(t *testing.T) {
	for _, version := range []string{"1.17", "1.20.1", "1.21.8", "26.2", "26.3"} {
		t.Run(version, func(t *testing.T) {
			def, err := LoadProtoDefByVersion(version)
			if err != nil {
				t.Fatal(err)
			}
			client, server := net.Pipe()
			defer client.Close()
			defer server.Close()
			_ = server.SetDeadline(time.Now().Add(3 * time.Second))
			g := &genClient{def: def, conn: client, br: bufio.NewReader(client), threshold: -1}
			g.inGameFlag.Store(true)
			done := make(chan error, 1)
			go func() { done <- g.play() }()
			peer := &fakeSrv{def: def, conn: server, br: bufio.NewReader(server), threshold: -1}
			health := func(h float32) {
				t.Helper()
				wire := binary.BigEndian.AppendUint32(nil, math.Float32bits(h))
				wire = append(wire, 20, 0, 0, 0, 0) // food VarInt, saturation Float
				if e := peer.sendRaw("play", "update_health", wire); e != nil {
					t.Fatal(e)
				}
			}
			expect := func(packet string, wire []byte) {
				t.Helper()
				id, data, e := peer.readFrame()
				want, ok := def.PacketID("play", "toServer", packet)
				if !ok || e != nil || id != want || string(data) != string(wire) {
					t.Fatalf("%s: got ID %d payload %x err %v; want ID %d payload %x", packet, id, data, e, want, wire)
				}
			}
			pingNumber := int64(7)
			barrier := func() {
				t.Helper()
				wire := binary.BigEndian.AppendUint64(nil, uint64(pingNumber))
				pingNumber++
				if e := peer.sendRaw("play", "keep_alive", wire); e != nil {
					t.Fatal(e)
				}
				expect("keep_alive", wire) // any unexpected respawn appears before the pong
			}

			health(0.5)
			barrier() // positive fractional health is not death
			health(0)
			expect("client_command", []byte{0})
			health(0)
			barrier() // no duplicate while dead
			health(20)
			health(-1)
			expect("client_command", []byte{0})
			barrier()
			_ = server.Close()
			select {
			case <-done:
			case <-time.After(time.Second):
				t.Fatal(fmt.Errorf("play loop for %s failed to exit", version))
			}
		})
	}
}
