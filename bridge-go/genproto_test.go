package main

import (
	"bufio"
	"bytes"
	"compress/zlib"
	"crypto"
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/x509"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"net"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

// ─────────────────────────── 假服务器（用同一份 protocol.json） ───────────────────────────

type fakeSrv struct {
	def       *ProtoDef
	ln        net.Listener
	conn      net.Conn
	br        *bufio.Reader
	wmu       sync.Mutex
	threshold int32
	enc       cipher.Stream
	dec       cipher.Stream
}

func newFakeSrv(def *ProtoDef) (*fakeSrv, error) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return nil, err
	}
	return &fakeSrv{def: def, ln: ln, threshold: -1}, nil
}

func (fs *fakeSrv) port() int { return fs.ln.Addr().(*net.TCPAddr).Port }

func (fs *fakeSrv) accept() error {
	conn, err := fs.ln.Accept()
	if err != nil {
		return err
	}
	fs.conn = conn
	fs.br = bufio.NewReaderSize(conn, 64*1024)
	return nil
}

func (fs *fakeSrv) close() {
	if fs.conn != nil {
		_ = fs.conn.Close()
	}
	_ = fs.ln.Close()
}

func (fs *fakeSrv) readN(n int) ([]byte, error) {
	buf := make([]byte, n)
	if _, err := io.ReadFull(fs.br, buf); err != nil {
		return nil, err
	}
	if fs.dec != nil {
		fs.dec.XORKeyStream(buf, buf)
	}
	return buf, nil
}

func (fs *fakeSrv) readVarInt() (int32, error) {
	var v uint32
	for i := 0; i < 5; i++ {
		bs, err := fs.readN(1)
		if err != nil {
			return 0, err
		}
		b := bs[0]
		v |= uint32(b&0x7F) << (7 * uint(i))
		if b&0x80 == 0 {
			return int32(v), nil
		}
	}
	return 0, errors.New("varint too long")
}

func (fs *fakeSrv) readFrame() (int32, []byte, error) {
	n, err := fs.readVarInt()
	if err != nil {
		return 0, nil, err
	}
	if n <= 0 || n > 8<<20 {
		return 0, nil, fmt.Errorf("bad length %d", n)
	}
	body, err := fs.readN(int(n))
	if err != nil {
		return 0, nil, err
	}
	if fs.threshold >= 0 {
		r := newPDReader(body)
		dataLen, err := r.varint32()
		if err != nil {
			return 0, nil, err
		}
		rest := body[r.off:]
		if dataLen > 0 {
			zr, err := zlib.NewReader(bytes.NewReader(rest))
			if err != nil {
				return 0, nil, err
			}
			out, err := io.ReadAll(zr)
			_ = zr.Close()
			if err != nil {
				return 0, nil, err
			}
			body = out
		} else {
			body = rest
		}
	}
	r := newPDReader(body)
	id, err := r.varint32()
	if err != nil {
		return 0, nil, err
	}
	payload := body[r.off:]
	out := make([]byte, len(payload))
	copy(out, payload)
	return id, out, nil
}

func (fs *fakeSrv) writeFrame(body []byte) error {
	var hw pdWriter
	hw.varint32(int32(len(body)))
	full := make([]byte, 0, hw.buf.Len()+len(body))
	full = append(full, hw.buf.Bytes()...)
	full = append(full, body...)
	if fs.enc != nil {
		fs.enc.XORKeyStream(full, full)
	}
	fs.wmu.Lock()
	defer fs.wmu.Unlock()
	_, err := fs.conn.Write(full)
	return err
}

func (fs *fakeSrv) writePacket(id int32, payload []byte) error {
	var pw pdWriter
	pw.varint32(id)
	pw.buf.Write(payload)
	data := pw.buf.Bytes()
	if fs.threshold >= 0 {
		if len(data) >= int(fs.threshold) {
			var zb bytes.Buffer
			zw := zlib.NewWriter(&zb)
			_, _ = zw.Write(data)
			_ = zw.Close()
			var fw pdWriter
			fw.varint32(int32(len(data)))
			fw.buf.Write(zb.Bytes())
			return fs.writeFrame(fw.buf.Bytes())
		}
		var fw pdWriter
		fw.varint32(0)
		fw.buf.Write(data)
		return fs.writeFrame(fw.buf.Bytes())
	}
	return fs.writeFrame(data)
}

// send 按包名向客户端发（toClient）。
func (fs *fakeSrv) send(phase, name string, params map[string]any) error {
	id, ok := fs.def.PacketID(phase, "toClient", name)
	if !ok {
		return fmt.Errorf("no toClient packet %s.%s", phase, name)
	}
	payload, err := fs.def.EncodeParams(phase, "toClient", name, params)
	if err != nil {
		return err
	}
	return fs.writePacket(id, payload)
}

// sendRaw 按包名发空 payload（测试客户端不解析的包时用）。
func (fs *fakeSrv) sendRaw(phase, name string, payload []byte) error {
	id, ok := fs.def.PacketID(phase, "toClient", name)
	if !ok {
		return fmt.Errorf("no toClient packet %s.%s", phase, name)
	}
	return fs.writePacket(id, payload)
}

func (fs *fakeSrv) readPacket(phase string) (string, map[string]any, error) {
	id, payload, err := fs.readFrame()
	if err != nil {
		return "", nil, err
	}
	name, ok := fs.def.PacketName(phase, "toServer", id)
	if !ok {
		return "", nil, fmt.Errorf("unknown toServer packet id=0x%X in %s", id, phase)
	}
	p, err := fs.def.DecodeParams(phase, "toServer", name, payload)
	if err != nil {
		return name, nil, err
	}
	return name, p, nil
}

// ─────────────────────────── 测试驱动 ───────────────────────────

type eventCollector struct {
	mu     sync.Mutex
	events []map[string]any
	states []string
	logs   []string
}

func (c *eventCollector) emit(ev map[string]any) {
	c.mu.Lock()
	defer c.mu.Unlock()
	cp := map[string]any{}
	for k, v := range ev {
		cp[k] = v
	}
	c.events = append(c.events, cp)
}

func (c *eventCollector) state(s string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.states = append(c.states, s)
}

func (c *eventCollector) logf(f string, a ...any) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.logs = append(c.logs, fmt.Sprintf(f, a...))
}

func (c *eventCollector) snapshot() []map[string]any {
	c.mu.Lock()
	defer c.mu.Unlock()
	out := make([]map[string]any, len(c.events))
	copy(out, c.events)
	return out
}

func waitCond(timeout time.Duration, cond func() bool) bool {
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cond() {
			return true
		}
		time.Sleep(5 * time.Millisecond)
	}
	return cond()
}

// runGenScenario 起一个假服务器 + 通用客户端，把某个 MC 版本从头跑到尾。
// 返回客户端收到的事件（用于断言）。
func runGenScenario(t *testing.T, ver string, useEnc, useComp bool, signed ...bool) *eventCollector {
	t.Helper()
	def, err := LoadProtoDefByVersion(ver)
	if err != nil {
		t.Fatalf("load %s: %v", ver, err)
	}
	srv, err := newFakeSrv(def)
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer srv.close()

	col := &eventCollector{}
	var srvErr error
	var srvMu sync.Mutex
	setErr := func(e error) {
		srvMu.Lock()
		if srvErr == nil && e != nil {
			srvErr = e
		}
		srvMu.Unlock()
	}
	// 服务端收到的客户端包（按名字记录，用来断言）
	var rxMu sync.Mutex
	rx := map[string][]map[string]any{}
	recordRx := func(name string, p map[string]any) {
		rxMu.Lock()
		rx[name] = append(rx[name], p)
		rxMu.Unlock()
	}
	hasRx := func(name string) bool {
		rxMu.Lock()
		defer rxMu.Unlock()
		return len(rx[name]) > 0
	}
	rxFind := func(name string, pred func(map[string]any) bool) (map[string]any, bool) {
		rxMu.Lock()
		defer rxMu.Unlock()
		for _, p := range rx[name] {
			if pred(p) {
				return p, true
			}
		}
		return nil, false
	}

	// 结果通道
	type result struct {
		serverErr error
		clientErr error
	}
	resCh := make(chan result, 1)
	username := "TestBot"
	offlineUUID := offlineUUIDStr(username)
	secure := len(signed) > 0 && signed[0]
	var cert *chatCertificate
	var joins atomic.Int32
	if secure {
		key, err := rsa.GenerateKey(rand.Reader, 2048)
		if err != nil {
			t.Fatal(err)
		}
		pub, err := x509.MarshalPKIXPublicKey(&key.PublicKey)
		if err != nil {
			t.Fatal(err)
		}
		cert = &chatCertificate{key: key, public: pub, signature: []byte{1, 2, 3}, expires: time.Now().Add(time.Hour)}
	}

	// 服务端脚本
	go func() {
		var cErr error
		defer func() {
			resCh <- result{serverErr: srvErr, clientErr: cErr}
		}()
		if err := srv.accept(); err != nil {
			setErr(fmt.Errorf("accept: %w", err))
			return
		}
		// 握手
		name, p, err := srv.readPacket("handshaking")
		if err != nil {
			setErr(fmt.Errorf("handshake read: %w", err))
			return
		}
		if name != "set_protocol" {
			setErr(fmt.Errorf("expected set_protocol got %s", name))
			return
		}
		if int32(toInt64(p["protocolVersion"])) != def.Protocol {
			setErr(fmt.Errorf("protocol mismatch: got %v want %d", p["protocolVersion"], def.Protocol))
			return
		}
		if toInt64(p["nextState"]) != 2 {
			setErr(fmt.Errorf("nextState=%v want 2", p["nextState"]))
			return
		}
		// Login Start
		name, p, err = srv.readPacket("login")
		if err != nil || name != "login_start" {
			setErr(fmt.Errorf("login_start: name=%s err=%v", name, err))
			return
		}
		recordRx("login_start", p)
		if u, _ := p["username"].(string); u != username {
			setErr(fmt.Errorf("login_start username=%q", u))
			return
		}
		// 可选的加密
		if useEnc {
			priv, err := rsa.GenerateKey(rand.Reader, 1024)
			if err != nil {
				setErr(err)
				return
			}
			pubDER, err := x509.MarshalPKIXPublicKey(&priv.PublicKey)
			if err != nil {
				setErr(err)
				return
			}
			vt := []byte{1, 2, 3, 4}
			eb := map[string]any{"serverId": "", "publicKey": pubDER, "verifyToken": vt, "shouldAuthenticate": secure}
			if err := srv.send("login", "encryption_begin", eb); err != nil {
				setErr(fmt.Errorf("send encryption_begin: %w", err))
				return
			}
			name, p, err = srv.readPacket("login")
			if err != nil || name != "encryption_begin" {
				setErr(fmt.Errorf("encryption_response: name=%s err=%v", name, err))
				return
			}
			if secure && joins.Load() != 1 {
				setErr(errors.New("missing session join before encryption response"))
				return
			}
			encSecret, _ := p["sharedSecret"].([]byte)
			secret, err := rsa.DecryptPKCS1v15(rand.Reader, priv, encSecret)
			if err != nil {
				setErr(fmt.Errorf("decrypt sharedSecret: %w", err))
				return
			}
			var encVT []byte
			if v, ok := p["verifyToken"]; ok {
				encVT, _ = v.([]byte)
			} else if cm, ok := p["crypto"].(map[string]any); ok { // 1.19 / 1.19.2 包在 crypto 里
				encVT, _ = cm["verifyToken"].([]byte)
			}
			gotVT, err := rsa.DecryptPKCS1v15(rand.Reader, priv, encVT)
			if err != nil || !bytes.Equal(gotVT, vt) {
				setErr(fmt.Errorf("verifyToken mismatch err=%v", err))
				return
			}
			block, _ := aes.NewCipher(secret)
			srv.enc = newCFB8(block, secret, false)
			srv.dec = newCFB8(block, secret, true)
		}
		// 可选压缩
		if useComp {
			if err := srv.send("login", "compress", map[string]any{"threshold": 64}); err != nil {
				setErr(fmt.Errorf("send compress: %w", err))
				return
			}
			srv.threshold = 64
		}
		// Login Success
		if err := srv.send("login", "success", map[string]any{"uuid": offlineUUID, "username": username}); err != nil {
			setErr(fmt.Errorf("send success: %w", err))
			return
		}
		// 1.20.2+ 客户端应回 login_acknowledged
		if def.HasPacket("login", "toServer", "login_acknowledged") {
			name, p, err = srv.readPacket("login")
			if err != nil || name != "login_acknowledged" {
				setErr(fmt.Errorf("login_acknowledged: name=%s err=%v", name, err))
				return
			}
		}
		// 配置阶段
		if def.HasPhase("configuration") {
			// settings
			if def.HasPacket("configuration", "toServer", "settings") {
				name, p, err = srv.readPacket("configuration")
				if err != nil || name != "settings" {
					setErr(fmt.Errorf("config settings: name=%s err=%v", name, err))
					return
				}
			}
			if def.HasPacket("configuration", "toClient", "select_known_packs") {
				if err := srv.send("configuration", "select_known_packs", map[string]any{
					"packs": []any{map[string]any{"namespace": "minecraft", "id": "core", "version": "1"}},
				}); err != nil {
					setErr(fmt.Errorf("send select_known_packs: %w", err))
					return
				}
				for i := 0; i < 50; i++ {
					name, p, err = srv.readPacket("configuration")
					if err != nil {
						setErr(fmt.Errorf("config known_packs resp: %w", err))
						return
					}
					if name == "select_known_packs" {
						recordRx("select_known_packs", p)
						break
					}
				}
			}
			if def.HasPacket("configuration", "toClient", "code_of_conduct") {
				if err := srv.send("configuration", "code_of_conduct", map[string]any{"contents": "be nice"}); err != nil {
					setErr(fmt.Errorf("send code_of_conduct: %w", err))
					return
				}
				name, p, err = srv.readPacket("configuration")
				if err != nil || name != "accept_code_of_conduct" {
					setErr(fmt.Errorf("accept_code_of_conduct: name=%s err=%v", name, err))
					return
				}
			}
			// keep_alive 往返
			if def.HasPacket("configuration", "toClient", "keep_alive") {
				if err := srv.send("configuration", "keep_alive", map[string]any{"keepAliveId": 4242}); err != nil {
					setErr(fmt.Errorf("send cfg keep_alive: %w", err))
					return
				}
				name, p, err = srv.readPacket("configuration")
				if err != nil || name != "keep_alive" || toInt64(p["keepAliveId"]) != 4242 {
					setErr(fmt.Errorf("cfg keep_alive reply: name=%s p=%v err=%v", name, p, err))
					return
				}
			}
			// registry_data（客户端会跳过，但我们用真实编码发一遍，顺便测编码器）
			if def.HasPacket("configuration", "toClient", "registry_data") {
				var err error
				if def.Protocol >= 766 { // 1.20.5+：id + entries
					err = srv.send("configuration", "registry_data", map[string]any{
						"id": "minecraft:test", "entries": []any{},
					})
				} else {
					err = srv.send("configuration", "registry_data", map[string]any{
						"codec": map[string]any{"a": "b"},
					})
				}
				if err != nil {
					setErr(fmt.Errorf("send registry_data: %w", err))
					return
				}
			}
			// finish_configuration
			if err := srv.send("configuration", "finish_configuration", map[string]any{}); err != nil {
				setErr(fmt.Errorf("send finish_configuration: %w", err))
				return
			}
			name, p, err = srv.readPacket("configuration")
			if err != nil || name != "finish_configuration" {
				setErr(fmt.Errorf("client finish_configuration: name=%s err=%v", name, err))
				return
			}
		}

		// ── Play ──
		// 读客户端包的 goroutine：一直读到连接断开
		stopPlay := make(chan struct{})
		defer close(stopPlay)
		go func() {
			for {
				name, p, err := srv.readPacket("play")
				if err != nil {
					return
				}
				recordRx(name, p)
			}
		}()

		// login 包（客户端不解 payload，发空 payload 也行；能编码就用编码的）
		if _, err := def.EncodeParams("play", "toClient", "login", map[string]any{}); err == nil {
			_ = srv.send("play", "login", map[string]any{})
		} else {
			_ = srv.sendRaw("play", "login", nil)
		}
		// 等客户端进游戏
		if err := srv.send("play", "position", map[string]any{"teleportId": 37, "x": 12.0, "y": 64.0, "z": -9.0}); err != nil {
			setErr(err)
			return
		}
		if !waitCond(time.Second, func() bool {
			_, ok := rxFind("teleport_confirm", func(p map[string]any) bool { return toInt64(p["teleportId"]) == 37 })
			return ok
		}) {
			setErr(errors.New("missing teleport acknowledgement"))
			return
		}
		if def.HasPacket("play", "toServer", "player_loaded") && !waitCond(time.Second, func() bool { return hasRx("player_loaded") }) {
			setErr(errors.New("missing player_loaded"))
			return
		}

		if secure {
			flags := func(kind int) map[string]any { return map[string]any{"command_node_type": kind} }
			tree := map[string]any{"rootIndex": 0, "nodes": []any{
				map[string]any{"flags": flags(0), "children": []any{1}},
				map[string]any{"flags": flags(1), "children": []any{2}, "extraNodeData": map[string]any{"name": "say"}},
				map[string]any{"flags": flags(2), "extraNodeData": map[string]any{"name": "message", "parser": "minecraft:message"}},
			}}
			if err := srv.send("play", "declare_commands", tree); err != nil {
				setErr(err)
				return
			}
		}
		// player_info：加一个玩家 Steve
		steveUUID := "12345678-1234-5678-1234-567812345678"
		var piErr error
		if def.Protocol <= 760 { // 1.17 ~ 1.19.2
			piErr = srv.send("play", "player_info", map[string]any{
				"action": "add_player",
				"data": []any{map[string]any{
					"uuid": steveUUID, "name": "Steve", "properties": []any{},
					"gamemode": 0, "ping": 42, "displayName": nil,
				}},
			})
		} else {
			piErr = srv.send("play", "player_info", map[string]any{
				"action": map[string]any{"add_player": true, "update_game_mode": true, "update_latency": true},
				"data": []any{map[string]any{
					"uuid": steveUUID, "player": map[string]any{"name": "Steve", "properties": []any{}},
					"gamemode": 1, "latency": 42,
				}},
			})
		}
		if piErr != nil {
			setErr(fmt.Errorf("send player_info: %w", piErr))
			return
		}
		// system_chat
		comp := any(`{"text":"你好 世界","color":"gold"}`)
		if def.Protocol >= 765 { // 1.20.3+ 组件是 NBT
			comp = map[string]any{"text": "你好 世界", "color": "gold"}
		}
		if def.HasPacket("play", "toClient", "system_chat") {
			if err := srv.send("play", "system_chat", map[string]any{"content": comp, "isActionBar": false}); err != nil {
				setErr(fmt.Errorf("send system_chat: %w", err))
				return
			}
		} else if def.HasPacket("play", "toClient", "chat") { // 1.17 / 1.18
			if err := srv.send("play", "chat", map[string]any{
				"message": `{"text":"<Steve> hello legacy"}`, "position": 0, "sender": steveUUID,
			}); err != nil {
				setErr(fmt.Errorf("send chat: %w", err))
				return
			}
		}
		// player_chat
		if def.HasPacket("play", "toClient", "player_chat") {
			var err error
			if def.Protocol == 759 || def.Protocol == 760 { // 1.19 / 1.19.2
				err = srv.send("play", "player_chat", map[string]any{
					"signedChatContent": `{"text":"hello everyone"}`, "senderUuid": steveUUID,
					"senderName": `{"text":"Steve"}`,
				})
			} else {
				err = srv.send("play", "player_chat", map[string]any{
					"plainMessage": "hello everyone", "senderUuid": steveUUID,
					"signature": func() any {
						if secure {
							return bytes.Repeat([]byte{7}, 256)
						}
						return nil
					}(),
				})
			}
			if err != nil {
				setErr(fmt.Errorf("send player_chat: %w", err))
				return
			}
		}
		// tab_complete 响应
		if def.HasPacket("play", "toClient", "tab_complete") {
			if err := srv.send("play", "tab_complete", map[string]any{
				"transactionId": 9, "start": 0, "length": 4,
				"matches": []any{
					map[string]any{"match": "gamemode", "tooltip": nil},
					map[string]any{"match": "give", "tooltip": nil},
				},
			}); err != nil {
				setErr(fmt.Errorf("send tab_complete: %w", err))
				return
			}
		}
		// keep_alive（play）
		if err := srv.send("play", "keep_alive", map[string]any{"keepAliveId": 777}); err != nil {
			setErr(fmt.Errorf("send play keep_alive: %w", err))
			return
		}

		// 等主 goroutine 驱动客户端发消息/命令/补全
		waitCond(3*time.Second, func() bool {
			return hasRx("chat_message") || hasRx("chat")
		})
		waitCond(3*time.Second, func() bool { return hasRx("chat") || hasRx("chat_command") })
		waitCond(3*time.Second, func() bool { return hasRx("tab_complete") })
		// 给客户端一点时间消化服务端发来的消息
		time.Sleep(150 * time.Millisecond)

		if def.HasPacket("play", "toClient", "chunk_batch_finished") {
			if err := srv.send("play", "chunk_batch_finished", map[string]any{"batchSize": 3}); err != nil {
				setErr(err)
				return
			}
			if !waitCond(time.Second, func() bool { return hasRx("chunk_batch_received") }) {
				setErr(errors.New("missing chunk batch acknowledgement"))
				return
			}
		}
		// 踢出（结束客户端 play 循环）
		kick := any(`{"text":"bye"}`)
		if def.Protocol >= 765 {
			kick = map[string]any{"text": "bye"}
		}
		_ = srv.send("play", "kick_disconnect", map[string]any{"reason": kick})
		cErr = nil
	}()

	// 客户端
	host := "127.0.0.1"
	port := srv.port()
	var g *genClient
	ready := make(chan struct{})
	done := make(chan error, 1)
	go func() {
		vdef, _ := FindVersion(ver)
		def2, _ := LoadProtoDef(vdef)
		g = &genClient{
			opt: genOptions{
				Session: ver, Host: host, Port: port, Username: username, Version: ver,
				Emit: col.emit, State: col.state, Log: col.logf,
			},
			def: def2, stopCh: make(chan struct{}), players: map[string]*genPlayer{},
			threshold: -1, uuid: offlineUUID, username: username,
		}
		if secure {
			g.opt.Microsoft = true
			g.opt.Username = "test@example.invalid"
			g.opt.authenticate = func(_ string, hint string) (string, string, string, error) {
				if hint != "test@example.invalid" {
					return "", "", "", errors.New("bad account hint")
				}
				return "test-token", username, offlineUUID, nil
			}
			g.opt.certificate = func(_ string) (*chatCertificate, error) { return cert, nil }
			g.opt.join = func(token string, id [16]byte, hash string) error {
				if token != "test-token" || formatUUID(id[:]) != offlineUUID || hash == "" {
					return errors.New("bad join request")
				}
				joins.Add(1)
				return nil
			}
		}
		close(ready)
		err := g.run()
		g.close()
		done <- err
	}()
	<-ready

	// 等客户端进入 playing，然后驱动它发消息 / 命令 / 补全
	playing := waitCond(4*time.Second, func() bool {
		col.mu.Lock()
		defer col.mu.Unlock()
		for _, s := range col.states {
			if s == "playing" {
				return true
			}
		}
		return false
	})
	if !playing {
		t.Logf("[%s] 客户端没进入 playing，日志:\n%v", ver, col.logs)
	}
	time.Sleep(100 * time.Millisecond)
	if g != nil {
		if err := g.sendChat("hello world"); err != nil {
			t.Logf("[%s] sendChat err: %v", ver, err)
		}
		if err := g.sendCommand("/list"); err != nil {
			t.Logf("[%s] sendCommand err: %v", ver, err)
		}
		if secure {
			if err := g.sendCommand("/say signed command"); err != nil {
				t.Errorf("signed command: %v", err)
			}
		}
		if err := g.requestTabComplete(9, "/gam"); err != nil {
			t.Logf("[%s] tab err: %v", ver, err)
		}
	}

	select {
	case r := <-resCh:
		if r.serverErr != nil {
			t.Fatalf("[%s] server: %v\nclient logs:\n%v", ver, r.serverErr, col.logs)
		}
	case <-time.After(8 * time.Second):
		t.Fatalf("[%s] timeout; client logs:\n%v", ver, col.logs)
	}
	// 等客户端退出
	select {
	case err := <-done:
		if err != nil {
			t.Errorf("client: %v", err)
		}
	case <-time.After(3 * time.Second):
		if g != nil {
			g.close()
		}
		<-done
	}

	// 断言收到的事件

	evs := col.snapshot()
	findEv := func(ev string) (map[string]any, bool) {
		for _, e := range evs {
			if s, _ := e["ev"].(string); s == ev {
				return e, true
			}
		}
		return nil, false
	}
	// 1) 系统消息 / 旧版聊天
	if _, ok := findEv("message"); !ok {
		t.Errorf("[%s] 没收到任何 message 事件; logs=%v", ver, col.logs)
	}
	// 2) 玩家列表里有 Steve
	if pe, ok := findEv("players"); !ok {
		t.Errorf("[%s] 没收到 players 事件", ver)
	} else if list, _ := pe["list"].([]map[string]any); len(list) != 1 || list[0]["name"] != "Steve" || toInt64(list[0]["ping"]) != 42 {
		t.Errorf("unexpected players: %#v", pe)
	}
	// 3) tabcomplete
	if te, ok := findEv("tabcomplete"); !ok {
		t.Errorf("[%s] 没收到 tabcomplete 事件", ver)
	} else if id, _ := te["id"].(int); id != 9 {
		t.Errorf("[%s] tabcomplete id=%v", ver, te["id"])
	}

	// 4) 服务端收到的客户端包（rxFind/hasRx 自己加锁）
	chatPkt := "chat_message"
	if def.HasPacket("play", "toServer", "chat") {
		chatPkt = "chat"
	}
	if _, ok := rxFind(chatPkt, func(p map[string]any) bool {
		s, _ := p["message"].(string)
		return s == "hello world"
	}); !ok {
		t.Errorf("[%s] 服务端没收到 hello world（%s 包）", ver, chatPkt)
	}
	if def.HasPacket("play", "toServer", "chat_command") {
		if _, ok := rxFind("chat_command", func(p map[string]any) bool {
			s, _ := p["command"].(string)
			return s == "list" && (def.HasPacket("play", "toServer", "chat_command_signed") || toInt64(p["timestamp"]) > 0)
		}); !ok {
			t.Errorf("[%s] 服务端没收到命令 list", ver)
		}
	} else if def.HasPacket("play", "toServer", "chat") {
		if _, ok := rxFind("chat", func(p map[string]any) bool {
			s, _ := p["message"].(string)
			return s == "/list"
		}); !ok {
			t.Errorf("[%s] 服务端没收到 /list", ver)
		}
	}
	if _, ok := rxFind("tab_complete", func(p map[string]any) bool {
		s, _ := p["text"].(string)
		return s == "/gam"
	}); !ok {
		t.Errorf("[%s] 服务端没收到补全请求 /gam", ver)
	}
	if _, ok := rxFind("keep_alive", func(p map[string]any) bool {
		return toInt64(p["keepAliveId"]) == 777
	}); !ok {
		t.Errorf("[%s] 服务端没收到 keep_alive 回包", ver)
	}
	if secure {
		session, ok := rxFind("chat_session_update", func(p map[string]any) bool {
			return len(uuidBytesOf(strOf(p["sessionUUID"]))) == 16 && bytes.Equal(toBytes(p["publicKey"]), cert.public)
		})
		chat, ok2 := rxFind("chat_message", func(p map[string]any) bool { return strOf(p["message"]) == "hello world" })
		if !ok || !ok2 {
			t.Fatal("missing chat session or chat packet")
		}
		if toInt64(chat["offset"]) != 1 || !bytes.Equal(toBytes(chat["acknowledged"]), []byte{0, 0, 8}) {
			t.Fatalf("wrong acknowledgement: %#v", chat)
		}
		// Build the expected bytes independently of the client's signer.
		var expected bytes.Buffer
		expected.Write([]byte{0, 0, 0, 1})
		expected.Write(uuidBytesOf(offlineUUID))
		expected.Write(uuidBytesOf(strOf(session["sessionUUID"])))
		expected.Write([]byte{0, 0, 0, 0})
		for _, v := range []int64{toInt64(chat["salt"]), toInt64(chat["timestamp"]) / 1000} {
			_ = binary.Write(&expected, binary.BigEndian, v)
		}
		expected.Write([]byte{0, 0, 0, 11})
		expected.WriteString("hello world")
		expected.Write([]byte{0, 0, 0, 1})
		expected.Write(bytes.Repeat([]byte{7}, 256))
		digest := sha256.Sum256(expected.Bytes())
		if err := rsa.VerifyPKCS1v15(&cert.key.PublicKey, crypto.SHA256, digest[:], toBytes(chat["signature"])); err != nil {
			t.Fatal(err)
		}
		commandPacket := "chat_command"
		if def.HasPacket("play", "toServer", "chat_command_signed") {
			commandPacket = "chat_command_signed"
		}
		cmd, ok := rxFind(commandPacket, func(p map[string]any) bool { return strOf(p["command"]) == "say signed command" })
		if !ok {
			t.Fatalf("missing signed command in %s", commandPacket)
		}
		args, _ := cmd["argumentSignatures"].([]any)
		if len(args) != 1 || asMap(args[0])["argumentName"] != "message" {
			t.Fatalf("incorrect command signature arguments: %v", args)
		}
		// The command continues the same signature chain at index 1.
		payload := chatSessionPayload(uuidBytesOf(offlineUUID), uuidBytesOf(strOf(session["sessionUUID"])), 1, toInt64(cmd["salt"]), toInt64(cmd["timestamp"]), "signed command", [][]byte{bytes.Repeat([]byte{7}, 256)})
		sum := sha256.Sum256(payload)
		if err := rsa.VerifyPKCS1v15(&cert.key.PublicKey, crypto.SHA256, sum[:], toBytes(asMap(args[0])["signature"])); err != nil {
			t.Fatal(err)
		}

	}
	return col
}

func TestSignedChat(t *testing.T) {
	for _, v := range []string{"1.20.1", "1.21.8", "26.3"} {
		t.Run(v, func(t *testing.T) { runGenScenario(t, v, true, true, true) })
	}
}

func TestRecentOverlay(t *testing.T) {
	for _, v := range []string{"26.2", "26.3"} {
		t.Run(v, func(t *testing.T) { runGenScenario(t, v, true, true) })
	}
}

func TestGenAllVersions(t *testing.T) {
	seen := map[string]bool{}
	for _, v := range mcGenVersions {
		ver := v.Version
		if seen[ver] {
			continue
		}
		seen[ver] = true
		t.Run(ver, func(t *testing.T) {
			runGenScenario(t, ver, false, false)
		})
	}
}

func TestGenEncryptedCompressed(t *testing.T) {
	seen := map[string]bool{}
	for _, v := range mcGenVersions {
		if seen[v.Data] {
			continue
		}
		seen[v.Data] = true
		ver := v.Version
		t.Run(ver, func(t *testing.T) {
			runGenScenario(t, ver, true, true)
		})
	}
}
