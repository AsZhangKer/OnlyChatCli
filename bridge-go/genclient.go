// 通用版本协议客户端：按协议数据处理 Minecraft Java 登录、配置及游戏阶段。
// 26.2/26.3 使用仓库内包号表与 26.1 的兼容载荷定义。
package main

import (
	"bufio"
	"bytes"
	"compress/zlib"
	"crypto/aes"
	"crypto/cipher"
	"crypto/md5"
	"crypto/rand"
	"crypto/rsa"
	"crypto/x509"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"slices"
	"strings"
	"sync"
	"sync/atomic"
	"time"
	"unicode/utf8"

	"github.com/Tnze/go-mc/bot"
)

type genPlayer struct {
	Name         string
	Latency      int32
	GameMode     int32
	DisplayPlain string
	DisplayAnsi  string
	Listed       bool
	ListOrder    int32
}

type genOptions struct {
	Session   string
	Host      string
	Port      int
	Username  string
	Version   string // 版本名（如 "1.20.4"）；空则按 Protocol 查
	Protocol  int32  // ping 拿到的协议号（可选）
	Emit      func(ev map[string]any)
	State     func(st string)
	Log       func(format string, args ...any)
	Microsoft bool
	CacheKey  string
	// injectable for local tests; production uses the existing Minecraft services.
	authenticate func(string, string) (string, string, string, error)
	join         func(string, [16]byte, string) error
	certificate  func(string) (*chatCertificate, error)
}

type genClient struct {
	opt genOptions
	def *ProtoDef

	conn      net.Conn
	br        *bufio.Reader
	wmu       sync.Mutex
	threshold int32 // <0 表示未启用压缩
	enc       cipher.Stream
	dec       cipher.Stream

	closed              int32
	stopCh              chan struct{}
	stopOnce            sync.Once
	connMu              sync.Mutex
	chatMu              sync.Mutex
	chat                chatSigning
	stats               statsState
	commands            map[string]any
	token               string
	position            [3]float64
	hasPosition, loaded bool
	respawnRequested    bool // reset only once the server reports positive health again
	secureChatRequired  atomic.Bool
	angles              [2]float64

	uuid             string
	username         string
	pMu              sync.Mutex
	players          map[string]*genPlayer
	playerSeq        []string
	tabHeaderPlain   string
	tabHeaderAnsi    string
	tabFooterPlain   string
	tabFooterAnsi    string
	scoreObjectives  map[string]*scoreObjectiveState
	sidebarObjective string
	bossbars         []*bossBarState
	teams            map[string]*teamState
	teamByPlayer     map[string]string
	tabCount         int32
	nextTabID        atomic.Int32
	inGameFlag       atomic.Bool

	cMu       sync.Mutex
	container *containerState

	transferHost string
	transferPort int
}

var errServerTransfer = errors.New("server transfer requested")

func (g *genClient) emit(ev map[string]any) {
	if g.opt.Emit != nil {
		g.opt.Emit(ev)
	}
}

func (g *genClient) logf(level, format string, args ...any) {
	if g.opt.Log != nil {
		g.opt.Log("[%s] %s", level, fmt.Sprintf(format, args...))
	}
}

func (g *genClient) setState(st string) {
	if g.opt.State != nil {
		g.opt.State(st)
	}
}

func offlineUUIDStr(name string) string {
	h := md5.Sum([]byte("OfflinePlayer:" + name))
	h[6] = (h[6] & 0x0f) | 0x30 // version 3
	h[8] = (h[8] & 0x3f) | 0x80 // variant
	return formatUUID(h[:])
}

// startGenClient 异步启动一个会话，和 start263 的用法一致。
func startGenClient(s *Session, cmd map[string]any) {
	version := strOf(cmd["version"])
	var vdef mcVersionDef
	var ok bool
	if version != "" && version != "auto" {
		vdef, ok = FindVersion(version)
	}
	if !ok {
		if p, hasP := cmd["protocol"].(float64); hasP && p > 0 {
			vdef, ok = FindProtocol(int32(p))
		}
	}
	if !ok && (version == "auto" || version == "") {
		raw, _, err := bot.PingAndListTimeout(srvAddr(s.host, s.port), 5*time.Second)
		var info struct{ Version struct{ Protocol int } }
		if err == nil && json.Unmarshal(raw, &info) == nil && info.Version.Protocol > 0 {
			vdef, ok = FindProtocol(int32(info.Version.Protocol))
			if !ok {
				version = fmt.Sprintf("协议号 %d", info.Version.Protocol)
			}
		} else {
			vdef, ok = FindVersion("26.3")
		}
	}
	if !ok {
		emitSession(s.id, map[string]any{"ev": "error", "message": "该版本没有可用的协议定义: " + version, "retryVersion": false})
		s.setState("disconnected")
		return
	}
	// 先同步加载协议定义，保证 s.gen 一挂上去就能发消息（g.def 不为 nil）
	def, err := LoadProtoDef(vdef)
	if err != nil {
		emitSession(s.id, map[string]any{"ev": "error", "message": "加载 " + vdef.Version + " 协议定义失败: " + err.Error()})
		s.setState("disconnected")
		return
	}
	opt := genOptions{
		Session:   s.id,
		Host:      s.host,
		Port:      s.port,
		Username:  s.username,
		Version:   vdef.Version,
		Microsoft: s.authMode == "microsoft", CacheKey: strOf(cmd["cacheKey"]),
		Emit:  func(ev map[string]any) { emitSession(s.id, ev) },
		State: s.setState,
		Log:   func(f string, a ...any) { logf("info", "gen", f, a...) },
	}
	g := &genClient{opt: opt, def: def, stopCh: make(chan struct{}), players: map[string]*genPlayer{}, threshold: -1}
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return
	}
	s.gen = g
	s.mu.Unlock()
	go func() {
		defer g.close()
		defer func() {
			s.mu.Lock()
			if s.gen == g {
				s.gen = nil
			}
			s.mu.Unlock()
		}()
		if err := g.run(); err != nil && atomic.LoadInt32(&g.closed) == 0 {
			g.logf("error", "session=%s %v", s.id, err)
			emitSession(s.id, map[string]any{"ev": "error", "message": err.Error(), "retryVersion": !g.opt.Microsoft})
			s.setState("disconnected")
		}
	}()
}

func (g *genClient) close() {
	g.stopOnce.Do(func() {
		atomic.StoreInt32(&g.closed, 1)
		close(g.stopCh)
		g.connMu.Lock()
		defer g.connMu.Unlock()
		if g.conn != nil {
			_ = g.conn.Close()
		}
	})
}

func (g *genClient) run() error {
	if g.def == nil {
		vdef, ok := FindVersion(g.opt.Version)
		if !ok {
			return fmt.Errorf("未知版本 %s", g.opt.Version)
		}
		def, err := LoadProtoDef(vdef)
		if err != nil {
			return err
		}
		g.def = def
	}
	def := g.def
	g.username = g.opt.Username
	if g.username == "" {
		g.username = "mccli"
	}
	g.uuid = offlineUUIDStr(g.username)
	g.stats.tps, g.stats.mspt = -1, -1
	g.setState("connecting")
	if g.opt.Microsoft {
		auth := g.opt.authenticate
		if auth == nil {
			auth = func(key, hint string) (string, string, string, error) {
				return microsoftAuthForSession(g.opt.Session, key, hint)
			}
		}
		token, name, uuid, err := auth(g.opt.CacheKey, g.username)
		if err != nil {
			return fmt.Errorf("正版登录失败: %w", err)
		}
		if token == "" || name == "" || len(uuidBytesOf(uuid)) != 16 {
			return errors.New("正版账户资料不完整")
		}
		g.token, g.username, g.uuid = token, name, formatUUID(uuidBytesOf(uuid))
		if def.Protocol >= 759 {
			fetch := g.opt.certificate
			if fetch == nil {
				fetch = fetchChatCertificate
			}
			g.chat.cert, err = fetch(token)
			if err != nil {
				g.emit(map[string]any{"ev": "message", "type": "system", "plain": "未取得正版聊天证书；要求签名的服务器可能不允许发言。"})
				g.logf("warn", "%v", err)
			}
		}
	}
	for {
		if atomic.LoadInt32(&g.closed) != 0 {
			return nil
		}
		err := g.connectAndPlay()
		if errors.Is(err, errServerTransfer) && g.transferHost != "" {
			target := transferTarget{host: g.transferHost, port: g.transferPort}
			g.transferHost, g.transferPort = "", 0
			g.detachConn()
			g.beginTransfer(target)
			continue
		}
		if err == nil {
			g.setState("disconnected")
		}
		return err
	}
}

type transferTarget struct {
	host string
	port int
}

func validTransferTarget(host string, port int) bool {
	if host == "" || len(host) > 255 || port < 1 || port > 65535 {
		return false
	}
	for _, r := range host {
		if r <= 0x20 || r == 0x7f {
			return false
		}
	}
	return true
}

// handleTransferPacket implements the vanilla Transfer (1.20.5+): leave the
// current downstream server and reconnect the same client session to the
// requested host/port, keeping the account token and logical session ID.
func (g *genClient) handleTransferPacket(p map[string]any) error {
	host := strOf(p["host"])
	port := int(toInt64(p["port"]))
	if !validTransferTarget(host, port) {
		g.logf("warn", "ignored invalid transfer target host=%q port=%d", host, port)
		return nil
	}
	g.transferHost, g.transferPort = host, port
	return errServerTransfer
}

func (g *genClient) detachConn() {
	g.connMu.Lock()
	if g.conn != nil {
		_ = g.conn.Close()
		g.conn = nil
	}
	g.connMu.Unlock()
}

func (g *genClient) beginTransfer(t transferTarget) {
	g.opt.Host, g.opt.Port = t.host, t.port
	g.enc, g.dec = nil, nil
	g.threshold = -1
	g.inGameFlag.Store(false)
	g.loaded, g.hasPosition, g.respawnRequested = false, false, false
	g.position = [3]float64{}
	g.angles = [2]float64{}

	g.chatMu.Lock()
	g.chat.ring = [20][]byte{}
	g.chat.pending, g.chat.next, g.chat.index = 0, 0, 0
	g.chat.previous, g.chat.older = nil, nil
	g.chat.active = false
	g.chatMu.Unlock()

	g.pMu.Lock()
	g.players = map[string]*genPlayer{}
	g.playerSeq = nil
	g.pMu.Unlock()
	g.emit(map[string]any{"ev": "players", "list": []any{}})
	g.resetHud()
	g.clearContainer(true)
	g.logf("info", "server transfer -> %s:%d", t.host, t.port)
	g.emit(map[string]any{"ev": "transfer", "host": t.host, "port": t.port})
}

func (g *genClient) connectAndPlay() error {
	def := g.def
	if atomic.LoadInt32(&g.closed) != 0 {
		return nil
	}
	addr := dialAddr263(g.opt.Host, g.opt.Port)
	g.logf("info", "dial %s version=%s protocol=%d", addr, def.Version, def.Protocol)
	conn, err := net.DialTimeout("tcp", addr, 10*time.Second)
	if err != nil {
		return fmt.Errorf("连接失败: %w", err)
	}
	g.connMu.Lock()
	if atomic.LoadInt32(&g.closed) != 0 {
		g.connMu.Unlock()
		_ = conn.Close()
		return nil
	}
	g.conn = conn
	g.connMu.Unlock()
	_ = conn.SetReadDeadline(time.Now().Add(30 * time.Second))
	g.br = bufio.NewReaderSize(conn, 64*1024)
	g.threshold = -1
	g.enc, g.dec = nil, nil

	if err := g.handshake(); err != nil {
		return err
	}
	if err := g.login(); err != nil {
		return err
	}
	if def.HasPhase("configuration") {
		g.setState("login")
		if err := g.config(); err != nil {
			return err
		}
	}
	g.setState("login")
	_ = conn.SetReadDeadline(time.Time{})
	if err := g.play(); err != nil {
		return err
	}
	return nil
}

// ─────────────────────────── 帧读写 ───────────────────────────

func (g *genClient) readN(n int) ([]byte, error) {
	buf := make([]byte, n)
	if _, err := io.ReadFull(g.br, buf); err != nil {
		return nil, err
	}
	if g.dec != nil {
		g.dec.XORKeyStream(buf, buf)
	}
	return buf, nil
}

func (g *genClient) readVarInt() (int32, error) {
	var v uint32
	for i := 0; i < 5; i++ {
		bs, err := g.readN(1)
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

// readFrame 读一个完整包，返回包号和 payload（已解压）。
func (g *genClient) readFrame() (int32, []byte, error) {
	n, err := g.readVarInt()
	if err != nil {
		return 0, nil, err
	}
	if n <= 0 || n > 8<<20 {
		return 0, nil, fmt.Errorf("bad packet length %d", n)
	}
	body, err := g.readN(int(n))
	if err != nil {
		return 0, nil, err
	}
	if g.threshold >= 0 {
		r := newPDReader(body)
		dataLen, err := r.varint32()
		if err != nil {
			return 0, nil, err
		}
		rest := body[r.off:]
		if dataLen < 0 || dataLen > 8<<20 {
			return 0, nil, fmt.Errorf("invalid decompressed length %d", dataLen)
		}
		if dataLen > 0 {
			zr, err := zlib.NewReader(bytes.NewReader(rest))
			if err != nil {
				return 0, nil, err
			}
			out, err := io.ReadAll(io.LimitReader(zr, int64(dataLen)+1))
			_ = zr.Close()
			if err != nil {
				return 0, nil, err
			}
			if len(out) != int(dataLen) {
				return 0, nil, errors.New("compressed packet length mismatch")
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

func (g *genClient) writeFrame(body []byte) error {
	var hw pdWriter
	hw.varint32(int32(len(body)))
	full := make([]byte, 0, hw.buf.Len()+len(body))
	full = append(full, hw.buf.Bytes()...)
	full = append(full, body...)
	g.wmu.Lock()
	defer g.wmu.Unlock()
	if g.enc != nil {
		g.enc.XORKeyStream(full, full)
	}
	_ = g.conn.SetWriteDeadline(time.Now().Add(10 * time.Second))
	_, err := g.conn.Write(full)
	return err
}

func (g *genClient) writePacket(id int32, payload []byte) error {
	var pw pdWriter
	pw.varint32(id)
	pw.buf.Write(payload)
	data := pw.buf.Bytes()
	if g.threshold >= 0 {
		if len(data) >= int(g.threshold) {
			var zb bytes.Buffer
			zw := zlib.NewWriter(&zb)
			_, _ = zw.Write(data)
			_ = zw.Close()
			var fw pdWriter
			fw.varint32(int32(len(data)))
			fw.buf.Write(zb.Bytes())
			return g.writeFrame(fw.buf.Bytes())
		}
		var fw pdWriter
		fw.varint32(0)
		fw.buf.Write(data)
		return g.writeFrame(fw.buf.Bytes())
	}
	return g.writeFrame(data)
}

// send 按包名编码并发送（toServer 方向）。
func (g *genClient) send(phase, name string, params map[string]any) error {
	id, ok := g.def.PacketID(phase, "toServer", name)
	if !ok {
		return fmt.Errorf("版本 %s 没有 %s.toServer.%s 包", g.def.Version, phase, name)
	}
	payload, err := g.def.EncodeParams(phase, "toServer", name, params)
	if err != nil {
		return err
	}
	return g.writePacket(id, payload)
}

func (g *genClient) hasSend(phase, name string) bool {
	return g.def.HasPacket(phase, "toServer", name)
}

func (g *genClient) decode(phase, dir, name string, payload []byte) (map[string]any, error) {
	return g.def.DecodeParams(phase, dir, name, payload)
}

// ─────────────────────────── 登录 ───────────────────────────

func (g *genClient) handshake() error {
	err := g.send("handshaking", "set_protocol", map[string]any{
		"protocolVersion": g.def.Protocol,
		"serverHost":      g.opt.Host,
		"serverPort":      g.opt.Port,
		"nextState":       2,
	})
	if err != nil {
		return fmt.Errorf("发送握手失败: %w", err)
	}
	return nil
}

func (g *genClient) login() error {
	params := map[string]any{
		"username":   g.username,
		"playerUUID": g.uuid,
	}
	if cert := g.chat.cert; cert != nil && g.def.Protocol <= 760 {
		sig := cert.signature
		if g.def.Protocol == 759 {
			sig = cert.legacySignature
		}
		if len(sig) > 0 {
			params["signature"] = map[string]any{"timestamp": cert.expires.UnixMilli(), "publicKey": cert.public, "signature": sig}
			g.chat.active = true
		}
	}
	if err := g.send("login", "login_start", params); err != nil {
		return fmt.Errorf("发送登录包失败: %w", err)
	}
	for {
		id, payload, err := g.readFrame()
		if err != nil {
			return fmt.Errorf("登录阶段读包失败: %w", err)
		}
		name, ok := g.def.PacketName("login", "toClient", id)
		if !ok {
			g.logf("debug", "login: skip unknown id=0x%02X len=%d", id, len(payload))
			continue
		}
		switch name {
		case "compress":
			p, err := g.decode("login", "toClient", name, payload)
			if err != nil {
				return fmt.Errorf("解析 compress 失败: %w", err)
			}
			g.threshold = int32(toInt64(p["threshold"]))
			g.logf("info", "compression threshold=%d", g.threshold)
		case "encryption_begin":
			p, err := g.decode("login", "toClient", name, payload)
			if err != nil {
				return fmt.Errorf("解析 encryption_begin 失败: %w", err)
			}
			if err := g.handleEncryption(p); err != nil {
				return err
			}
		case "login_plugin_request":
			p, err := g.decode("login", "toClient", name, payload)
			if err == nil && g.hasSend("login", "login_plugin_response") {
				mid := p["messageId"]
				_ = g.send("login", "login_plugin_response", map[string]any{"messageId": mid, "data": nil})
			}
		case "cookie_request":
			p, err := g.decode("login", "toClient", name, payload)
			if err == nil && g.hasSend("login", "cookie_response") {
				_ = g.send("login", "cookie_response", map[string]any{"key": p["key"], "value": nil})
			}
		case "success":
			p, err := g.decode("login", "toClient", name, payload)
			if err != nil {
				return fmt.Errorf("解析登录结果: %w", err)
			}
			if u, ok := p["uuid"].(string); g.opt.Microsoft && ok && g.uuid != u {
				g.chat.active = false
				g.chat.cert = nil
			}
			if u := strOf(p["uuid"]); u != "" {
				g.uuid = u
			}
			if n := strOf(p["username"]); n != "" {
				g.username = n
			}
			g.logf("info", "login success user=%s uuid=%s", g.username, g.uuid)
			if g.hasSend("login", "login_acknowledged") {
				if err := g.send("login", "login_acknowledged", map[string]any{}); err != nil {
					return err
				}
			}
			return nil
		case "disconnect":
			p, _ := g.decode("login", "toClient", name, payload)
			return fmt.Errorf("服务器拒绝: %s", compString(p["reason"]))
		default:
		}
	}
}

func (g *genClient) handleEncryption(p map[string]any) error {
	pubDER, _ := p["publicKey"].([]byte)
	verifyToken, _ := p["verifyToken"].([]byte)
	if len(pubDER) == 0 {
		return errors.New("encryption_begin 缺少公钥")
	}
	keyAny, err := x509.ParsePKIXPublicKey(pubDER)
	if err != nil {
		return fmt.Errorf("解析服务器公钥失败: %w", err)
	}
	rsaPub, ok := keyAny.(*rsa.PublicKey)
	if !ok {
		return errors.New("服务器公钥不是 RSA")
	}
	secret := make([]byte, 16)
	if _, err := rand.Read(secret); err != nil {
		return err
	}
	encSecret, err := rsa.EncryptPKCS1v15(rand.Reader, rsaPub, secret)
	if err != nil {
		return fmt.Errorf("加密 shared secret 失败: %w", err)
	}
	requiresAuth, explicit := p["shouldAuthenticate"].(bool)
	if requiresAuth || (!explicit && g.token != "") {
		uuid, ok := uuidFromString(g.uuid)
		if !ok || g.token == "" {
			return errors.New("服务器要求正版会话验证，请使用微软账户登录")
		}
		join := g.opt.join
		if join == nil {
			join = sessionJoin
		}
		if err := join(g.token, uuid, mcServerHash(strOf(p["serverId"]), secret, pubDER)); err != nil {
			return fmt.Errorf("正版会话验证失败: %w", err)
		}
	}
	params := map[string]any{
		"sharedSecret":   encSecret,
		"hasVerifyToken": true,
	}
	if len(verifyToken) > 0 {
		encVT, err := rsa.EncryptPKCS1v15(rand.Reader, rsaPub, verifyToken)
		if err != nil {
			return fmt.Errorf("加密 verify token 失败: %w", err)
		}
		params["verifyToken"] = encVT
		// 1.19 / 1.19.2 的包结构是 hasVerifyToken + switch → crypto 容器里放 verifyToken
		params["crypto"] = map[string]any{"verifyToken": encVT}
	}
	if g.chat.active && g.def.Protocol <= 760 {
		salt := chatSalt()
		b := binary.BigEndian.AppendUint64(append([]byte(nil), verifyToken...), uint64(salt))
		signed, err := signChatBytes(g.chat.cert.key, b)
		if err != nil {
			return err
		}
		params["hasVerifyToken"] = false
		params["crypto"] = map[string]any{"salt": salt, "messageSignature": signed}
	}
	if err := g.send("login", "encryption_begin", params); err != nil {
		return fmt.Errorf("发送 encryption_begin 失败: %w", err)
	}
	block, err := aes.NewCipher(secret)
	if err != nil {
		return err
	}
	g.enc = newCFB8(block, secret, false)
	g.dec = newCFB8(block, secret, true)
	g.logf("info", "encryption enabled")
	return nil
}

// settingsParams 构造 Client Information 的参数；字段名各版本有出入，多填几个别名。
func settingsParams() map[string]any {
	return map[string]any{
		"locale":               "zh_cn",
		"viewDistance":         8,
		"chatFlags":            0,
		"chatMode":             0,
		"chatColors":           true,
		"skinParts":            0x7F,
		"mainHand":             1,
		"textFiltering":        false,
		"enableTextFiltering":  false,
		"disableTextFiltering": false,
		"enableServerListing":  true,
		"allowServerListings":  true,
		"particleStatus":       0,
	}
}

// ─────────────────────────── 配置阶段 ───────────────────────────

func (g *genClient) config() error {
	if g.hasSend("configuration", "settings") {
		if err := g.send("configuration", "settings", settingsParams()); err != nil {
			return err
		}
	}
	for {
		id, payload, err := g.readFrame()
		if err != nil {
			return fmt.Errorf("配置阶段读包失败: %w", err)
		}
		name, ok := g.def.PacketName("configuration", "toClient", id)
		if !ok {
			continue
		}
		switch name {
		case "disconnect":
			p, _ := g.decode("configuration", "toClient", name, payload)
			return fmt.Errorf("服务器拒绝: %s", compString(p["reason"]))
		case "finish_configuration":
			if err := g.send("configuration", "finish_configuration", map[string]any{}); err != nil {
				return err
			}
			g.logf("info", "config finished")
			return nil
		case "keep_alive":
			p, err := g.decode("configuration", "toClient", name, payload)
			if err == nil {
				_ = g.send("configuration", "keep_alive", map[string]any{"keepAliveId": p["keepAliveId"]})
			}
		case "ping":
			p, err := g.decode("configuration", "toClient", name, payload)
			if err == nil {
				_ = g.send("configuration", "pong", map[string]any{"id": p["id"]})
			}
		case "select_known_packs":
			if g.hasSend("configuration", "select_known_packs") {
				_ = g.send("configuration", "select_known_packs", map[string]any{"packs": []any{}})
			}
		case "code_of_conduct":
			if g.hasSend("configuration", "accept_code_of_conduct") {
				_ = g.send("configuration", "accept_code_of_conduct", map[string]any{})
			}
		case "cookie_request":
			p, err := g.decode("configuration", "toClient", name, payload)
			if err == nil && g.hasSend("configuration", "cookie_response") {
				_ = g.send("configuration", "cookie_response", map[string]any{"key": p["key"], "value": nil})
			}
		case "reset_chat":
			g.chatMu.Lock()
			g.chat.ring = [20][]byte{}
			g.chat.pending = 0
			g.chat.next = 0
			g.chatMu.Unlock()
		case "add_resource_pack", "resource_pack_send":
			if err := g.declinePack("configuration", name, payload); err != nil {
				return err
			}
		case "transfer":
			p, err := g.decode("configuration", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "configuration transfer decode: %v", err)
				break
			}
			if err := g.handleTransferPacket(p); err != nil {
				return err
			}
		case "registry_data", "custom_report_details", "server_links", "custom_payload",
			"feature_flags", "tags", "remove_resource_pack", "store_cookie",
			"clear_dialog", "show_dialog":
			// 跳过
		default:
			g.logf("debug", "config: skip %s len=%d", name, len(payload))
		}
	}
}

// ─────────────────────────── 游戏阶段 ───────────────────────────

func (g *genClient) play() error {
	for {
		id, payload, err := g.readFrame()
		if err != nil {
			if atomic.LoadInt32(&g.closed) == 0 {
				return fmt.Errorf("游戏阶段读包失败: %w", err)
			}
			return nil
		}
		name, ok := g.def.PacketName("play", "toClient", id)
		if !ok {
			continue
		}
		switch name {
		case "keep_alive":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				_ = g.send("play", "keep_alive", map[string]any{"keepAliveId": p["keepAliveId"]})
			}
		case "ping":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				_ = g.send("play", "pong", map[string]any{"id": p["id"]})
			}
		case "login":
			if p, e := g.decode("play", "toClient", name, payload); e == nil {
				g.applyWorldStats(p)
			}
			// 群组服切换子服时会在同一连接上重新下发 Join Game；旧菜单不能留着。
			g.clearContainer(true)
			if err := g.onPlayLogin(); err != nil {
				return err
			}
		case "start_configuration":
			g.chatMu.Lock()
			g.inGameFlag.Store(false)
			err := g.send("play", "configuration_acknowledged", nil)
			g.chatMu.Unlock()
			if err != nil {
				return err
			}
			g.setState("login")
			_ = g.conn.SetReadDeadline(time.Now().Add(30 * time.Second))
			err = g.config()
			_ = g.conn.SetReadDeadline(time.Time{})
			if err != nil {
				return err
			}
			g.inGameFlag.Store(true)
			g.setState("playing")
		case "chunk_batch_finished":
			if g.hasSend("play", "chunk_batch_received") {
				if err := g.send("play", "chunk_batch_received", map[string]any{"chunksPerTick": float32(7)}); err != nil {
					return err
				}
			}
		case "server_data":
			if p, e := g.decode("play", "toClient", name, payload); e == nil {
				if b, ok := p["enforcesSecureChat"].(bool); ok {
					g.secureChatRequired.Store(b)
				}
			}
		case "declare_commands":
			p, err := g.decode("play", "toClient", name, payload)
			g.chatMu.Lock()
			g.commands = p
			g.chatMu.Unlock()
			if err != nil {
				g.logf("warn", "command tree: %v", err)
			}
		case "add_resource_pack", "resource_pack_send":
			if err := g.declinePack("play", name, payload); err != nil {
				return err
			}
		case "respawn":
			if p, e := g.decode("play", "toClient", name, payload); e == nil {
				g.applyWorldStats(p)
			}
			// 有些群组服用 Respawn/切维度完成子服切换，旧容器必须关闭。
			g.clearContainer(true)
			g.loaded = false
			g.hasPosition = false
		case "experience":
			if p, e := g.decode("play", "toClient", name, payload); e == nil {
				g.stats.level = int(toInt64(p["level"]))
				g.stats.points = int(toInt64(p["totalExperience"]))
				g.stats.progress = toF64(p["experienceBar"])
				g.emitStats()
			}
		case "playerlist_header":
			if p, e := g.decode("play", "toClient", name, payload); e == nil {
				g.handleTabHeader(p)
				if t, ok := parseTps(g.tabHeaderPlain + " " + g.tabFooterPlain); ok {
					g.stats.tps = t
					g.emitStats()
				}
			}
		case "boss_bar":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.handleBossBar(p)
			}
		case "scoreboard_display_objective":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.handleScoreboardDisplay(p)
			}
		case "scoreboard_objective":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.handleScoreboardObjective(p)
			}
		case "scoreboard_score":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.handleScoreboardScore(p)
			}
		case "reset_score":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.handleResetScore(p)
			}
		case "teams":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.handleTeams(p)
			}
		case "custom_payload":
			if p, e := g.decode("play", "toClient", name, payload); e == nil && strOf(p["channel"]) == "minecraft:brand" {
				r := newUnpacker(toBytes(p["data"]))
				if brand, e := r.str(); e == nil {
					g.stats.brand = brand
					g.emitStats()
				}
			}
		case "update_health":
			p, err := g.decode("play", "toClient", name, payload)
			if err == nil {
				g.emit(map[string]any{"ev": "health", "health": p["health"], "food": p["food"]})
				health, ok := toFloat64(p["health"])
				switch {
				case ok && health > 0:
					g.respawnRequested = false
				case ok && health <= 0 && g.inGameFlag.Load() && !g.respawnRequested:
					if err := g.send("play", "client_command", map[string]any{"actionId": "perform_respawn"}); err != nil {
						return fmt.Errorf("发送自动重生请求失败: %w", err)
					}
					g.respawnRequested = true
					g.emit(map[string]any{"ev": "message", "type": "system", "plain": "已向服务器请求重生。"})
				}
			}

		case "kick_disconnect":
			p, _ := g.decode("play", "toClient", name, payload)
			reason := compString(p["reason"])
			g.emit(map[string]any{"ev": "kicked", "reason": reason})
			return nil
		case "system_chat":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "system_chat decode: %v", err)
				break
			}
			if isActionBar(p) {
				break
			}
			plain, ansi := compText(p["content"], g.def)
			g.emit(map[string]any{"ev": "message", "type": "system", "sender": "", "plain": plain, "ansi": ansi})
		case "chat": // 1.17 ~ 1.18 的 Chat Message
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				break
			}
			pos := toInt64(p["position"])
			if pos == 2 {
				break // action bar
			}
			plain, ansi := compText(p["message"], g.def)
			typ := "chat"
			if pos == 1 {
				typ = "system"
			}
			sender := ""
			if typ == "chat" {
				if idx := strings.Index(plain, ">"); strings.HasPrefix(plain, "<") && idx > 1 {
					sender = plain[1:idx]
				}
			}
			g.emit(map[string]any{"ev": "message", "type": typ, "sender": sender, "plain": plain, "ansi": ansi})
		case "player_chat":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "player_chat decode: %v", err)
				break
			}
			if err := g.trackChat(p); err != nil {
				return err
			}
			msg := strOf(p["plainMessage"])
			plain, ansi := msg, msg
			for _, key := range []string{"unsignedChatContent", "formattedMessage", "signedChatContent"} {
				if p[key] != nil {
					if x, y := compText(p[key], g.def); x != "" {
						plain, ansi = x, y
						break
					}
				}
			}
			sender := g.playerName(strOf(p["senderUuid"]))
			nameComp := p["networkName"]
			if nameComp == nil {
				nameComp = p["senderName"]
			}
			shown, style := compText(nameComp, g.def)
			if shown == "" {
				shown, style = sender, sender
			}
			if sender == "" {
				sender = shown
			}
			if shown != "" && !strings.HasPrefix(plain, "<") {
				plain = "<" + shown + "> " + plain
				ansi = "<" + style + "> " + ansi
			}
			g.emit(map[string]any{"ev": "message", "type": "chat", "sender": sender, "plain": plain, "ansi": ansi})
		case "profileless_chat":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				break
			}
			plainMsg, ansiMsg := compText(p["message"], g.def)
			plainName, ansiName := compText(p["name"], g.def)
			plain, ansi := plainMsg, ansiMsg
			sender := ""
			if plainName != "" {
				plain = plainName + ": " + plainMsg
				ansi = ansiName + ": " + ansiMsg
				sender = plainName
			}
			g.emit(map[string]any{"ev": "message", "type": "chat", "sender": sender, "plain": plain, "ansi": ansi})
		case "action_bar":
			// 不上聊天列表
		case "tab_complete":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				break
			}
			g.emitTabComplete(p)
		case "player_info":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "player_info decode: %v", err)
				break
			}
			g.handlePlayerInfo(p)
		case "player_remove":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				break
			}
			g.handlePlayerRemove(p)
		case "open_window", "open_screen":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "%s decode: %v", name, err)
				break
			}
			g.handleContainerOpen(p)
		case "window_items":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "window_items decode: %v", err)
				break
			}
			g.handleWindowItems(p)
		case "set_slot":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "set_slot decode: %v", err)
				break
			}
			g.handleSetSlot(p)
		case "close_window":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "close_window decode: %v", err)
				break
			}
			g.handleContainerClose(p)
		case "craft_progress_bar":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				break
			}
			g.handleContainerProperty(p)
		case "set_cursor_item":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				break
			}
			item := normalizeContainerSlot(p["contents"], g.def)
			g.cMu.Lock()
			if g.container != nil {
				g.container.carried = item
			}
			open := g.container != nil
			g.cMu.Unlock()
			if open {
				g.emit(map[string]any{"ev": "container_cursor", "carried": item})
			}
		case "transfer":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				g.logf("warn", "transfer decode: %v", err)
				break
			}
			if err := g.handleTransferPacket(p); err != nil {
				return err
			}
		case "position":
			p, err := g.decode("play", "toClient", name, payload)
			if err != nil {
				return fmt.Errorf("解析服务器坐标: %w", err)
			}
			if err = g.acceptPosition(p); err != nil {
				return err
			}
		case "chat_suggestions":
			// Clientbound Custom Chat Completions：客户端缓存用，忽略
		default:
		}
	}
}

func toF64(v any) float64 {
	f, _ := toFloat64(v)
	return f
}

func isActionBar(p map[string]any) bool {
	if b, ok := p["isActionBar"].(bool); ok {
		return b
	}
	// 1.19：system_chat 用 type varint，2 = action bar
	if t, ok := p["type"]; ok {
		return toInt64(t) == 2
	}
	return false
}

func (g *genClient) applyWorldStats(p map[string]any) {
	if b, ok := p["enforcesSecureChat"].(bool); ok {
		g.secureChatRequired.Store(b)
	}
	if w := asMap(p["worldState"]); w != nil {
		p = w
	}
	for _, k := range []string{"worldName", "dimensionName", "dimension"} {
		if dim := strOf(p[k]); dim != "" {
			g.stats.dimension = strings.TrimPrefix(dim, "minecraft:")
			break
		}
	}
	for _, k := range []string{"gameMode", "gamemode"} {
		if mode, ok := p[k]; ok && mode != nil {
			if str, ok := mode.(string); ok {
				g.stats.gamemode = str
			} else if n := toInt64(mode); n >= 0 && n < 4 {
				g.stats.gamemode = [...]string{"survival", "creative", "adventure", "spectator"}[n]
			}
			break
		}
	}
	g.emitStats()
}

func (g *genClient) emitStats() {
	v := g.stats
	g.emit(map[string]any{"ev": "stats", "gamemode": v.gamemode, "dimension": v.dimension, "level": v.level, "points": v.points, "progress": v.progress, "tps": v.tps, "mspt": v.mspt, "brand": v.brand})
}

func (g *genClient) onPlayLogin() error {
	if g.inGameFlag.Load() {
		return nil
	}
	if g.hasSend("play", "settings") && !g.def.HasPhase("configuration") {
		if err := g.send("play", "settings", settingsParams()); err != nil {
			return err
		}
	}
	if g.chat.cert != nil && g.hasSend("play", "chat_session_update") && g.enc != nil {
		if _, err := rand.Read(g.chat.session[:]); err != nil {
			return err
		}
		g.chat.session[6] = (g.chat.session[6] & 15) | 0x40
		g.chat.session[8] = (g.chat.session[8] & 63) | 0x80
		cert := g.chat.cert
		if err := g.send("play", "chat_session_update", map[string]any{"sessionUUID": formatUUID(g.chat.session[:]), "expireTime": cert.expires.UnixMilli(), "publicKey": cert.public, "signature": cert.signature}); err != nil {
			return err
		}
		g.chat.active = true
	}
	g.emit(map[string]any{"ev": "version", "value": g.def.Version})
	g.inGameFlag.Store(true)
	g.setState("playing")
	return nil
}

func (g *genClient) acceptPosition(p map[string]any) error {
	flags := toInt64(p["flags"])
	if f := asMap(p["flags"]); f != nil {
		flags = toInt64(f["_value"])
	}
	pos := p
	if v := asMap(p["position"]); v != nil {
		pos = v
	}
	known := g.hasPosition || flags&7 == 0
	if known {
		for i, k := range []string{"x", "y", "z"} {
			v := toF64(pos[k])
			if flags&(1<<i) != 0 {
				v += g.position[i]
			}
			g.position[i] = v
		}
		g.hasPosition = true
		g.emit(map[string]any{"ev": "position", "x": g.position[0], "y": g.position[1], "z": g.position[2]})
		for i, k := range []string{"yaw", "pitch"} {
			v := toF64(p[k])
			if flags&(1<<(i+3)) != 0 {
				v += g.angles[i]
			}
			g.angles[i] = v
		}
	}
	fields := map[string]any{"teleportId": p["teleportId"], "x": g.position[0], "y": g.position[1], "z": g.position[2], "yaw": g.angles[0], "pitch": g.angles[1]}
	if g.def.Protocol >= 777 && !known {
		return errors.New("服务器在初始坐标未知时发送了相对传送")
	}
	if err := g.send("play", "teleport_confirm", fields); err != nil {
		return err
	}
	if g.def.Protocol < 777 && known && g.hasSend("play", "position_look") {
		if err := g.send("play", "position_look", fields); err != nil {
			return err
		}
	}
	if !g.loaded && g.hasSend("play", "player_loaded") {
		if err := g.send("play", "player_loaded", nil); err != nil {
			return err
		}
		g.loaded = true
	}
	return nil
}

func (g *genClient) declinePack(phase, name string, payload []byte) error {
	if !g.hasSend(phase, "resource_pack_receive") {
		return nil
	}
	p, err := g.decode(phase, "toClient", name, payload)
	if err != nil {
		return err
	}
	return g.send(phase, "resource_pack_receive", map[string]any{"uuid": p["uuid"], "result": 1})
}

func (g *genClient) emitTabComplete(p map[string]any) {
	txID := toInt64(p["transactionId"])
	start := toInt64(p["start"])
	length := toInt64(p["length"])
	matches := []map[string]any{}
	if arr, ok := p["matches"].([]any); ok {
		for _, it := range arr {
			m, ok := it.(map[string]any)
			if !ok {
				continue
			}
			name, _ := m["match"].(string)
			var tooltip any = nil
			if tv, ok := m["tooltip"]; ok && tv != nil {
				tp, _ := compText(tv, g.def)
				tooltip = tp
			}
			matches = append(matches, map[string]any{"match": name, "tooltip": tooltip})
		}
	}
	g.logf("debug", "tab suggestions id=%d start=%d len=%d count=%d", txID, start, length, len(matches))
	g.emit(map[string]any{
		"ev": "tabcomplete", "id": int(txID), "start": int(start), "length": int(length), "matches": matches,
	})
}

func (g *genClient) playerName(uuid string) string {
	g.pMu.Lock()
	defer g.pMu.Unlock()
	if p, ok := g.players[uuid]; ok {
		return p.Name
	}
	return ""
}

func (g *genClient) ensurePlayer(uuid string) *genPlayer {
	if p, ok := g.players[uuid]; ok {
		return p
	}
	p := &genPlayer{Listed: true}
	g.players[uuid] = p
	g.playerSeq = append(g.playerSeq, uuid)
	return p
}

func boolValue(v any) bool {
	switch x := v.(type) {
	case bool:
		return x
	case int8:
		return x != 0
	case int16:
		return x != 0
	case int32:
		return x != 0
	case int64:
		return x != 0
	case uint8:
		return x != 0
	case uint16:
		return x != 0
	case uint32:
		return x != 0
	case uint64:
		return x != 0
	}
	return toInt64(v) != 0
}

func (g *genClient) setPlayerDisplay(pl *genPlayer, v any) {
	if v == nil {
		pl.DisplayPlain, pl.DisplayAnsi = "", ""
		return
	}
	pl.DisplayPlain, pl.DisplayAnsi = compText(v, g.def)
}

// Both removal formats delete profiles first, then prune the order in one
// pass under pMu. A rejoining UUID must not revive a previous slot.
func (g *genClient) prunePlayerOrderLocked() {
	g.playerSeq = slices.DeleteFunc(g.playerSeq, func(uuid string) bool {
		_, present := g.players[uuid]
		return !present
	})
}

func (g *genClient) handlePlayerInfo(p map[string]any) {
	g.pMu.Lock()
	defer g.pMu.Unlock()
	data, _ := p["data"].([]any)
	switch act := p["action"].(type) {
	case string: // 1.17 ~ 1.19.2：action 是名字
		for _, it := range data {
			m, ok := it.(map[string]any)
			if !ok {
				continue
			}
			u, _ := m["uuid"].(string)
			switch act {
			case "add_player":
				pl := g.ensurePlayer(u)
				pl.Listed = true
				if n, ok := m["name"].(string); ok {
					pl.Name = n
				}
				pl.GameMode = int32(toInt64(m["gamemode"]))
				pl.Latency = int32(toInt64(m["ping"]))
				if raw, ok := m["displayName"]; ok {
					g.setPlayerDisplay(pl, raw)
				}
			case "update_game_mode":
				if pl, ok := g.players[u]; ok {
					pl.GameMode = int32(toInt64(m["gamemode"]))
				}
			case "update_latency":
				if pl, ok := g.players[u]; ok {
					pl.Latency = int32(toInt64(m["ping"]))
				}
			case "update_display_name":
				if pl, ok := g.players[u]; ok {
					g.setPlayerDisplay(pl, m["displayName"])
				}
			case "remove_player":
				delete(g.players, u)
			}
		}
		if act == "remove_player" {
			g.prunePlayerOrderLocked()
		}
	case map[string]any: // 1.19.3+：action 是位标志
		add, _ := act["add_player"].(bool)
		updGM, _ := act["update_game_mode"].(bool)
		updPing, _ := act["update_latency"].(bool)
		updListed, _ := act["update_listed"].(bool)
		updDisplay, _ := act["update_display_name"].(bool)
		updOrder, _ := act["update_list_order"].(bool)
		for _, it := range data {
			m, ok := it.(map[string]any)
			if !ok {
				continue
			}
			u, _ := m["uuid"].(string)
			var pl *genPlayer
			if add {
				pl = g.ensurePlayer(u)
				if prof, ok := m["player"].(map[string]any); ok {
					if n, ok := prof["name"].(string); ok {
						pl.Name = n
					}
				}
			} else if existing, ok := g.players[u]; ok {
				pl = existing
			}
			if pl == nil {
				continue
			}
			if updGM {
				pl.GameMode = int32(toInt64(m["gamemode"]))
			}
			if updPing {
				pl.Latency = int32(toInt64(m["latency"]))
			}
			if updListed {
				pl.Listed = boolValue(m["listed"])
			}
			if updDisplay {
				g.setPlayerDisplay(pl, m["displayName"])
			}
			if updOrder {
				pl.ListOrder = int32(toInt64(m["listPriority"]))
			}
		}
	}
	g.emitPlayersLocked()
}

func (g *genClient) handlePlayerRemove(p map[string]any) {
	g.pMu.Lock()
	defer g.pMu.Unlock()
	if arr, ok := p["players"].([]any); ok {
		for _, it := range arr {
			if u, ok := it.(string); ok {
				delete(g.players, u)
			}
		}
		g.prunePlayerOrderLocked()
	}
	g.emitPlayersLocked()
}

func (g *genClient) emitPlayersLocked() {
	list := make([]map[string]any, 0, len(g.players))
	for _, u := range g.playerSeq {
		pl, ok := g.players[u]
		if !ok || pl.Name == "" {
			continue
		}
		entry := map[string]any{
			"name":     pl.Name,
			"uuid":     u,
			"ping":     pl.Latency,
			"gamemode": pl.GameMode,
			"self":     pl.Name == g.username,
			"listed":   pl.Listed,
			"order":    pl.ListOrder,
		}
		displayPlain, displayAnsi := g.displayForPlayer(pl)
		if displayPlain != "" || displayAnsi != "" {
			entry["display"] = displayPlain
			entry["displayAnsi"] = displayAnsi
		}
		list = append(list, entry)
	}
	g.emit(map[string]any{"ev": "players", "list": list})
}

// ─────────────────────────── 发消息 / 补全（给 Session 调） ───────────────────────────

func (g *genClient) trackChat(p map[string]any) error {
	g.chatMu.Lock()
	defer g.chatMu.Unlock()
	sig, _ := p["signature"].([]byte)
	g.chat.track(g.def.Protocol, strOf(p["senderUuid"]), sig)
	if g.chat.pending > 64 && g.hasSend("play", "message_acknowledgement") {
		if err := g.send("play", "message_acknowledgement", map[string]any{"count": g.chat.pending, "previousMessages": g.chat.olderParams()}); err != nil {
			return err
		}
		g.chat.pending = 0
	}
	return nil
}

func (g *genClient) sendChat(msg string) error { return g.sendText(msg, false) }
func (g *genClient) sendCommand(cmd string) error {
	return g.sendText(strings.TrimPrefix(cmd, "/"), true)
}
func (g *genClient) sendText(text string, command bool) error {
	g.chatMu.Lock()
	defer g.chatMu.Unlock()
	if !g.inGameFlag.Load() {
		return errors.New("尚未进入游戏")
	}
	if strings.TrimSpace(text) == "" {
		return errors.New("消息或指令为空")
	}
	if !utf8.ValidString(text) {
		return errors.New("消息或指令包含无效的 UTF-8")
	}
	units := 0
	for _, c := range text {
		if c < 32 || c == 127 || c == 0xa7 {
			return errors.New("消息或指令包含服务器不允许的控制字符或分节符")
		}
		units++
		if c > 0xffff {
			units++
		}
	}
	limit := 256
	if command && g.hasSend("play", "chat_command_signed") {
		limit = 32767
	}
	if command && g.hasSend("play", "chat") {
		units++
	}
	if units > limit {
		return fmt.Errorf("消息或指令过长（上限 %d 个 UTF-16 单位），未发送", limit)
	}

	if g.hasSend("play", "chat") {
		if command {
			text = "/" + text
		}
		return g.send("play", "chat", map[string]any{"message": text})
	}
	ts, salt := time.Now().UnixMilli(), chatSalt()
	bits, seen, checksum := g.chat.acknowledgements()
	args := map[string]any{"timestamp": ts, "salt": salt, "messageCount": g.chat.pending, "offset": g.chat.pending, "acknowledged": bits, "checksum": checksum, "previousMessages": g.chat.olderParams()}
	name := "chat_message"
	commits := true
	oldIndex, oldPrevious := g.chat.index, g.chat.previous
	if command {
		name = "chat_command"
		args["command"] = text
		argName, value := commandMessage(g.commands, text)
		if argName != "" && g.secureChatRequired.Load() && !g.chat.active {
			return errors.New("服务器要求指令消息参数签名，当前没有可用的正版聊天证书")
		}
		if argName != "" && g.chat.active {
			sig, err := g.chat.sign(g.def.Protocol, g.uuid, value, ts, salt, seen)
			if err != nil {
				return err
			}
			args["argumentSignatures"] = []map[string]any{{"argumentName": argName, "signature": sig}}
			if g.hasSend("play", "chat_command_signed") {
				name = "chat_command_signed"
			}
		} else if g.hasSend("play", "chat_command_signed") {
			commits = false
		}
	} else {
		args["message"] = text
		if g.secureChatRequired.Load() && !g.chat.active {
			return errors.New("服务器要求聊天签名，当前没有可用的正版聊天证书")
		}
		if g.chat.active {
			sig, err := g.chat.sign(g.def.Protocol, g.uuid, text, ts, salt, seen)
			if err != nil {
				return err
			}
			args["signature"] = sig
		}
	}
	if err := g.send("play", name, args); err != nil {
		g.chat.index, g.chat.previous = oldIndex, oldPrevious
		return err
	}
	if commits {
		g.chat.pending = 0
	}
	return nil
}

func (g *genClient) requestTabComplete(id int32, text string) error {
	g.chatMu.Lock()
	defer g.chatMu.Unlock()
	if !g.inGameFlag.Load() {
		return errors.New("尚未连接")
	}
	if !g.hasSend("play", "tab_complete") {
		return errors.New("该版本不支持补全")
	}
	return g.send("play", "tab_complete", map[string]any{"transactionId": id, "text": text})
}

// ─────────────────────────── 组件文本 ───────────────────────────

func toNBTValue(v any) any {
	switch m := v.(type) {
	case map[string]any:
		out := nbtCompound{}
		for k, vv := range m {
			out[k] = toNBTValue(vv)
		}
		return out
	case []any:
		out := make([]any, len(m))
		for i, vv := range m {
			out[i] = toNBTValue(vv)
		}
		return out
	default:
		return v
	}
}

// compText 把协议里的聊天组件（1.20.2 及以前是 JSON 字符串，1.20.3+ 是 NBT）转成文本。
func compText(v any, _ *ProtoDef) (plain, ansi string) {
	if text, ok := v.(string); ok {
		return formatJSONComponent(text)
	}
	return formatChatComponent(toNBTValue(v))
}

func compString(v any) string { plain, _ := compText(v, nil); return plain }
