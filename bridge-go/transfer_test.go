package main

import (
	"fmt"
	"testing"
	"time"
)

func serveLoginAndConfig(srv *fakeSrv, def *ProtoDef, username string, wantPort int) error {
	if err := srv.accept(); err != nil {
		return err
	}
	name, p, err := srv.readPacket("handshaking")
	if err != nil || name != "set_protocol" {
		return fmt.Errorf("handshake: %s %v", name, err)
	}
	if wantPort > 0 && int(toInt64(p["serverPort"])) != wantPort {
		return fmt.Errorf("handshake serverPort=%v want %d", p["serverPort"], wantPort)
	}
	name, p, err = srv.readPacket("login")
	if err != nil || name != "login_start" || strOf(p["username"]) != username {
		return fmt.Errorf("login_start: %s %v %v", name, p, err)
	}
	if err := srv.send("login", "success", map[string]any{"uuid": offlineUUIDStr(username), "username": username}); err != nil {
		return err
	}
	if def.HasPacket("login", "toServer", "login_acknowledged") {
		name, _, err = srv.readPacket("login")
		if err != nil || name != "login_acknowledged" {
			return fmt.Errorf("login_acknowledged: %s %v", name, err)
		}
	}
	if def.HasPhase("configuration") {
		if def.HasPacket("configuration", "toServer", "settings") {
			name, _, err = srv.readPacket("configuration")
			if err != nil || name != "settings" {
				return fmt.Errorf("config settings: %s %v", name, err)
			}
		}
		if err := srv.send("configuration", "finish_configuration", map[string]any{}); err != nil {
			return err
		}
		name, _, err = srv.readPacket("configuration")
		if err != nil || name != "finish_configuration" {
			return fmt.Errorf("finish_configuration: %s %v", name, err)
		}
	}
	return nil
}

func TestConfigurationTransferReconnects(t *testing.T) {
	for _, version := range []string{"1.20.5", "26.3"} {
		t.Run(version, func(t *testing.T) {
			def, err := LoadProtoDefByVersion(version)
			if err != nil {
				t.Fatal(err)
			}
			first, _ := newFakeSrv(def)
			defer first.close()
			second, _ := newFakeSrv(def)
			defer second.close()
			col := &eventCollector{}
			g := &genClient{def: def, opt: genOptions{
				Session: "s1", Host: "127.0.0.1", Port: first.port(), Username: "ConfigTransfer",
				Emit: col.emit, State: col.state, Log: col.logf,
			}, stopCh: make(chan struct{}), players: make(map[string]*genPlayer), threshold: -1}
			done := make(chan error, 1)
			go func() { done <- g.run() }()
			serverErr := make(chan error, 1)
			go func() {
				if err := first.accept(); err != nil {
					serverErr <- err
					return
				}
				if name, _, err := first.readPacket("handshaking"); err != nil || name != "set_protocol" {
					serverErr <- fmt.Errorf("handshake: %s %v", name, err)
					return
				}
				if name, _, err := first.readPacket("login"); err != nil || name != "login_start" {
					serverErr <- fmt.Errorf("login_start: %s %v", name, err)
					return
				}
				if err := first.send("login", "success", map[string]any{"uuid": offlineUUIDStr("ConfigTransfer"), "username": "ConfigTransfer"}); err != nil {
					serverErr <- err
					return
				}
				if name, _, err := first.readPacket("login"); err != nil || name != "login_acknowledged" {
					serverErr <- fmt.Errorf("login acknowledged: %s %v", name, err)
					return
				}
				if name, _, err := first.readPacket("configuration"); err != nil || name != "settings" {
					serverErr <- fmt.Errorf("configuration settings: %s %v", name, err)
					return
				}
				if err := first.send("configuration", "transfer", map[string]any{
					"host": "127.0.0.1", "port": second.port(),
				}); err != nil {
					serverErr <- err
					return
				}
				if err := serveLoginAndConfig(second, def, "ConfigTransfer", second.port()); err != nil {
					serverErr <- err
					return
				}
				serverErr <- second.sendRaw("play", "login", nil)
			}()
			var scriptErr error
			select {
			case scriptErr = <-serverErr:
			case <-time.After(5 * time.Second):
				g.close()
				t.Fatal("server script timed out")
			}
			if scriptErr != nil {
				g.close()
				t.Fatal(scriptErr)
			}
			if !waitCond(time.Second, func() bool {
				for _, st := range col.states {
					if st == "playing" {
						return true
					}
				}
				return false
			}) {
				g.close()
				t.Fatal("did not enter playing after configuration transfer")
			}
			saw := false
			for _, ev := range col.snapshot() {
				if ev["ev"] == "transfer" && toInt64(ev["port"]) == int64(second.port()) {
					saw = true
				}
			}
			if !saw {
				t.Fatal("missing transfer event")
			}
			g.close()
			select {
			case <-done:
			case <-time.After(time.Second):
				t.Fatal("run did not finish")
			}
		})
	}
}

func TestServerTransferReconnects(t *testing.T) {
	for _, version := range []string{"1.20.5", "1.21.4", "1.21.8", "1.21.11", "26.1", "26.3"} {
		t.Run(version, func(t *testing.T) {
			def, err := LoadProtoDefByVersion(version)
			if err != nil {
				t.Fatal(err)
			}
			if !def.HasPacket("play", "toClient", "transfer") {
				t.Fatal("definition has no play transfer packet")
			}
			first, err := newFakeSrv(def)
			if err != nil {
				t.Fatal(err)
			}
			defer first.close()
			second, err := newFakeSrv(def)
			if err != nil {
				t.Fatal(err)
			}
			defer second.close()
			col := &eventCollector{}
			g := &genClient{def: def, opt: genOptions{
				Session: "s1", Host: "127.0.0.1", Port: first.port(), Username: "TransferBot",
				Emit: col.emit, State: col.state, Log: col.logf,
			}, stopCh: make(chan struct{}), players: make(map[string]*genPlayer), threshold: -1}
			done := make(chan error, 1)
			go func() { done <- g.run() }()
			serverErr := make(chan error, 1)
			go func() {
				if err := serveLoginAndConfig(first, def, "TransferBot", 0); err != nil {
					serverErr <- err
					return
				}
				// Include a malformed target first: it must not break the session.
				if err := first.send("play", "transfer", map[string]any{"host": "", "port": 0}); err != nil {
					serverErr <- err
					return
				}
				if err := first.send("play", "transfer", map[string]any{"host": "127.0.0.1", "port": second.port()}); err != nil {
					serverErr <- err
					return
				}
				if err := serveLoginAndConfig(second, def, "TransferBot", second.port()); err != nil {
					serverErr <- err
					return
				}
				if err := second.sendRaw("play", "login", nil); err != nil {
					serverErr <- err
					return
				}
				if !waitCond(2*time.Second, func() bool {
					for _, st := range col.states {
						if st == "playing" {
							return true
						}
					}
					return false
				}) {
					serverErr <- fmt.Errorf("did not enter playing after transfer")
					return
				}
				serverErr <- nil
			}()
			var scriptErr error
			select {
			case scriptErr = <-serverErr:
			case <-time.After(5 * time.Second):
				g.close()
				t.Fatal("server script timed out")
			}
			if scriptErr != nil {
				g.close()
				t.Fatal(scriptErr)
			}
			g.close()
			select {
			case <-done:
			case <-time.After(2 * time.Second):
				t.Fatal("run did not finish")
			}
			if g.opt.Host != "127.0.0.1" || g.opt.Port != second.port() {
				t.Fatalf("target not updated: %s:%d", g.opt.Host, g.opt.Port)
			}
			sawTransfer, sawPlaying := false, false
			for _, ev := range col.snapshot() {
				if ev["ev"] == "transfer" && toInt64(ev["port"]) == int64(second.port()) {
					sawTransfer = true
				}
			}
			for _, st := range col.states {
				if st == "playing" {
					sawPlaying = true
				}
			}
			if !sawTransfer || !sawPlaying {
				t.Fatalf("transfer=%v playing=%v states=%v events=%v", sawTransfer, sawPlaying, col.states, col.snapshot())
			}
		})
	}
}
