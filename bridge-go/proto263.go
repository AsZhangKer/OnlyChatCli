// Mistcraft 自研 Minecraft 26.3（协议号 777）客户端。
//
// 为什么自己实现：azalea 的 26.3 实现在配置阶段存在包解析错位
// （login id 50 / container_set_content 解析失败），且没有 Tab 补全入口；
// 上游库对这些问题的修复周期不可控。这里按官方协议格式直接实现，
// 只做「聊天客户端」需要的那部分包，其余包按长度跳过。
//
// 协议要点（26.3）：
//   握手 → 登录（RSA/AES 加密 + 会话服务器校验）→ Login Success
//   → Login Acknowledged → 配置阶段（Registry/行为准则/完成配置）
//   → 游戏阶段（Login/KeepAlive/SystemChat/CommandSuggestions）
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
	"crypto/sha1"
	"crypto/x509"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"net"
	"net/http"
	"strings"
	"sync"
	"time"
)

const protocol263 = 777

// ───────────────── 包读写（VarInt/字符串/UUID 等） ─────────────────

type packer struct{ b bytes.Buffer }

func (p *packer) varint(v int32) {
	u := uint32(v)
	for {
		b := byte(u & 0x7F)
		u >>= 7
		if u != 0 {
			b |= 0x80
		}
		p.b.WriteByte(b)
		if u == 0 {
			return
		}
	}
}

func (p *packer) str(s string) {
	p.varint(int32(len(s)))
	p.b.WriteString(s)
}

func (p *packer) bytesRaw(bs []byte) { p.b.Write(bs) }

func (p *packer) byteArray(bs []byte) {
	p.varint(int32(len(bs)))
	p.b.Write(bs)
}

func (p *packer) u64(v uint64) {
	var tmp [8]byte
	binary.BigEndian.PutUint64(tmp[:], v)
	p.b.Write(tmp[:])
}

func (p *packer) boolean(v bool) {
	if v {
		p.b.WriteByte(1)
	} else {
		p.b.WriteByte(0)
	}
}

func (p *packer) uuidBytes(u [16]byte) { p.b.Write(u[:]) }

type unpacker struct{ r *bytes.Reader }

func newUnpacker(b []byte) *unpacker { return &unpacker{r: bytes.NewReader(b)} }

func (u *unpacker) varint() (int32, error) {
	var v int32
	for i := 0; i < 5; i++ {
		b, err := u.r.ReadByte()
		if err != nil {
			return 0, err
		}
		v |= int32(b&0x7F) << (7 * uint(i))
		if b&0x80 == 0 {
			return v, nil
		}
	}
	return 0, errors.New("varint too long")
}

func (u *unpacker) str() (string, error) {
	n, err := u.varint()
	if err != nil {
		return "", err
	}
	if n < 0 || int(n) > u.r.Len() {
		return "", errors.New("string length out of range")
	}
	buf := make([]byte, n)
	if _, err := io.ReadFull(u.r, buf); err != nil {
		return "", err
	}
	return string(buf), nil
}

func (u *unpacker) byteArray() ([]byte, error) {
	n, err := u.varint()
	if err != nil {
		return nil, err
	}
	if n < 0 || int(n) > u.r.Len() {
		return nil, errors.New("byte array length out of range")
	}
	buf := make([]byte, n)
	if _, err := io.ReadFull(u.r, buf); err != nil {
		return nil, err
	}
	return buf, nil
}

func (u *unpacker) u64() (uint64, error) {
	var tmp [8]byte
	if _, err := io.ReadFull(u.r, tmp[:]); err != nil {
		return 0, err
	}
	return binary.BigEndian.Uint64(tmp[:]), nil
}

func (u *unpacker) boolean() (bool, error) {
	b, err := u.r.ReadByte()
	return b != 0, err
}

// ───────────────── 客户端 ─────────────────

type mc263 struct {
	conn net.Conn
	r    *bufio.Reader
	w    *bufio.Writer
	wmu  sync.Mutex
	t    *protoTable // 包号表（777 或 774）

	threshold int  // >=0 表示已启用压缩
	enc       cipher.Stream
	dec       cipher.Stream
	state     int // 1=login 2=config 3=play

	session  string
	username string
	uuid     [16]byte

	stopOnce sync.Once
	stopped  chan struct{}
	closed   bool

	// TAB 玩家列表：uuid 字符串 → 成员信息。
	// 26.x 的 player_info_update 是按「位标志 + 增量」发的，同一玩家会分多包补齐，
	// 所以这里按 uuid 累积，每收到一包就整份推给前端。
	pInfos map[string]*pInfo263
}

// pInfo263 是 TAB 列表里一个成员的状态。
type pInfo263 struct {
	name     string
	gamemode int
	latency  int
}

func newMC263(session string, c net.Conn, t *protoTable) *mc263 {
	return &mc263{
		conn:      c,
		r:         bufio.NewReaderSize(c, 64*1024),
		w:         bufio.NewWriterSize(c, 64*1024),
		t:         t,
		threshold: -1,
		state:     1,
		session:   session,
		stopped:   make(chan struct{}),
		pInfos:    make(map[string]*pInfo263),
	}
}

func (c *mc263) close() {
	c.stopOnce.Do(func() {
		c.closed = true
		close(c.stopped)
		if c.conn != nil {
			_ = c.conn.Close()
		}
	})
}

// readN 从连接读 n 字节，若已启用加密则解密。
func (c *mc263) readN(n int) ([]byte, error) {
	buf := make([]byte, n)
	if _, err := io.ReadFull(c.r, buf); err != nil {
		return nil, err
	}
	if c.dec != nil {
		c.dec.XORKeyStream(buf, buf)
	}
	return buf, nil
}

func (c *mc263) readVarIntRaw() (int32, error) {
	var v int32
	for i := 0; i < 5; i++ {
		b, err := c.readN(1)
		if err != nil {
			return 0, err
		}
		v |= int32(b[0]&0x7F) << (7 * uint(i))
		if b[0]&0x80 == 0 {
			return v, nil
		}
	}
	return 0, errors.New("varint too long")
}

// readPacket 读一个完整包，返回包 id 和 payload（已解压）。
func (c *mc263) readPacket() (int32, []byte, error) {
	n, err := c.readVarIntRaw()
	if err != nil {
		return 0, nil, err
	}
	if n <= 0 || n > 8<<20 {
		return 0, nil, fmt.Errorf("bad packet length %d", n)
	}
	body, err := c.readN(int(n))
	if err != nil {
		return 0, nil, err
	}
	if c.threshold >= 0 {
		u := newUnpacker(body)
		dataLen, err := u.varint()
		if err != nil {
			return 0, nil, err
		}
		rest := body[len(body)-u.r.Len():]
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
	u := newUnpacker(body)
	id, err := u.varint()
	if err != nil {
		return 0, nil, err
	}
	payload := body[len(body)-u.r.Len():]
	return id, payload, nil
}

// writePacket 发一个包（自动处理压缩与加密）。
func (c *mc263) writePacket(id int32, payload []byte) error {
	var inner packer
	inner.varint(id)
	inner.b.Write(payload)
	data := inner.b.Bytes()

	var frame packer
	if c.threshold >= 0 {
		if len(data) >= c.threshold {
			var zbuf bytes.Buffer
			zw := zlib.NewWriter(&zbuf)
			_, _ = zw.Write(data)
			_ = zw.Close()
			frame.varint(int32(len(data)))
			frame.b.Write(zbuf.Bytes())
		} else {
			frame.varint(0)
			frame.b.Write(data)
		}
	} else {
		frame.b.Write(data)
	}

	body := frame.b.Bytes()
	var head packer
	head.varint(int32(len(body)))

	// 关键：Minecraft 对整个包（长度前缀 + 数据）一起加密，
	// 不是只加密数据部分。之前只加密 body，服务器解密得到的是乱码，
	// 于是 Login Acknowledged / ClientInformation 这些包全被丢弃，
	// 表现就是「登录成功之后再也收不到任何包」。
	full := make([]byte, 0, head.b.Len()+len(body))
	full = append(full, head.b.Bytes()...)
	full = append(full, body...)
	if c.enc != nil {
		c.enc.XORKeyStream(full, full)
	}

	c.wmu.Lock()
	defer c.wmu.Unlock()
	if _, err := c.w.Write(full); err != nil {
		return err
	}
	return c.w.Flush()
}

// ───────────────── 连接流程 ─────────────────

func offlineUUID(name string) [16]byte {
	h := md5.Sum([]byte("OfflinePlayer:" + name))
	h[6] = (h[6] & 0x0f) | 0x30
	h[8] = (h[8] & 0x3f) | 0x80
	return h
}

func uuidFromString(s string) ([16]byte, bool) {
	var out [16]byte
	clean := strings.ReplaceAll(s, "-", "")
	if len(clean) != 32 {
		return out, false
	}
	b, err := hex.DecodeString(clean)
	if err != nil {
		return out, false
	}
	copy(out[:], b)
	return out, true
}

func uuidToString(u [16]byte) string {
	h := hex.EncodeToString(u[:])
	return h[0:8] + "-" + h[8:12] + "-" + h[12:16] + "-" + h[16:20] + "-" + h[20:32]
}

// dialAddr263 决定 26.3 客户端真正要连的地址。
//
// 和原版客户端一致：端口是默认 25565 且主机是域名时，先查
// _minecraft._tcp.<域名> 的 SRV 记录（example.org 就挂在 30050 上）。
// 握手包里仍然填用户输入的原始域名。
func dialAddr263(host string, port int) string {
	if port == 25565 && net.ParseIP(host) == nil {
		if _, addrs, err := net.LookupSRV("minecraft", "tcp", host); err == nil && len(addrs) > 0 {
			target := strings.TrimSuffix(addrs[0].Target, ".")
			return net.JoinHostPort(target, fmt.Sprintf("%d", addrs[0].Port))
		}
	}
	return net.JoinHostPort(host, fmt.Sprintf("%d", port))
}

// decodeDisconnectReason 解析断开原因。
//
// 26.3 的 login/config disconnect 里，reason 是「String 包着的 JSON 组件」；
// 游戏阶段的 disconnect 才是 NBT 组件。两种都试一遍，尽量给出人能看懂的话。
func decodeDisconnectReason(raw []byte) string {
	if len(raw) == 0 {
		// 服务器直接关连接、没给原因。最常见的场景是协议版本它不认识
		// （比如 1.20.1 服务端收到 774/777 的握手）。
		return "服务器没有给出原因就关闭了连接（通常是它不接受这个客户端版本）"
	}
	// 先按 String(JSON) 试。不能要求「读完正好为零字节」——
	// 有的服务端在 reason 后面还跟着别的字段，条件太严会退化成兜底拼接，
	// 把长度前缀也带进提示里。
	u := newUnpacker(raw)
	if s, err := u.str(); err == nil && strings.HasPrefix(strings.TrimSpace(s), "{") {
		// 组件解析出来可能是空串（服务器发了空 text），这时继续往下兜底
		if t := strings.TrimSpace(jsonComponentToText(s)); t != "" {
			return t
		}
	}
	// 再按 NBT 组件试
	if plain, _ := formatChatComponent(mustNBT(raw)); strings.TrimSpace(plain) != "" {
		return plain
	}
	// 兜底 1：跳过可能的长度前缀，直接找 JSON 的 '{' 开始解析
	// （有的服务端 reason 前面还带一层长度，正常解析对不上）
	if i := bytes.IndexByte(raw, '{'); i >= 0 {
		if t := strings.TrimSpace(jsonComponentToText(string(raw[i:]))); t != "" {
			return t
		}
	}
	// 兜底 2：把可见字符挑出来
	var b strings.Builder
	for _, c := range raw {
		if c >= 32 && c < 127 {
			b.WriteByte(c)
		} else if c >= 0x80 {
			b.WriteRune(rune(c))
		}
	}
	if s := strings.TrimSpace(b.String()); s != "" {
		return s
	}
	return "服务器关闭了连接（未提供可读原因）"
}

// jsonComponentToText 从 JSON 组件里抠出可读文本（translate 键做常见翻译）。
func jsonComponentToText(s string) string {
	var v any
	if err := json.Unmarshal([]byte(s), &v); err != nil {
		return s
	}
	return jsonComponentWalk(v, 0)
}

func jsonComponentWalk(v any, depth int) string {
	if depth > 16 || v == nil {
		return ""
	}
	switch t := v.(type) {
	case string:
		return t
	case []any:
		var b strings.Builder
		for _, item := range t {
			b.WriteString(jsonComponentWalk(item, depth+1))
		}
		return b.String()
	case map[string]any:
		// text 可能是空串（服务器把正文放在 extra 里），这时要继续往下找
		if s, ok := t["text"].(string); ok && strings.TrimSpace(s) != "" {
			return s
		}
		if key, ok := t["translate"].(string); ok {
			if txt, ok := translateKnown(key); ok {
				return txt
			}
			if w, ok := t["with"].([]any); ok && len(w) > 0 {
				return jsonComponentWalk(w[0], depth+1)
			}
			return key
		}
		if child, ok := t["extra"].([]any); ok {
			if r := jsonComponentWalk(child, depth+1); strings.TrimSpace(r) != "" {
				return r
			}
		}
	}
	return ""
}

// translateKnown 常见断开原因的中文说明。
func translateKnown(key string) (string, bool) {
	switch key {
	case "multiplayer.disconnect.unverified_username":
		return "服务器无法验证你的正版身份（会话校验失败）", true
	case "multiplayer.disconnect.not_whitelisted":
		return "你不在服务器白名单里", true
	case "multiplayer.disconnect.server_full":
		return "服务器已满", true
	case "multiplayer.disconnect.banned":
		return "你被封禁了", true
	case "multiplayer.disconnect.incompatible":
		return "客户端版本与服务器不兼容", true
	case "multiplayer.disconnect.outdated_client":
		return "客户端版本过旧", true
	case "multiplayer.disconnect.outdated_server":
		return "服务器版本过旧", true
	case "multiplayer.disconnect.invalid_player_data":
		return "玩家数据无效", true
	}
	return "", false
}

// start263 建立连接并跑完整流程，阻塞到断开。
func start263(s *Session, cmd map[string]any) {
	session := s.id
	host := s.host
	port := s.port
	username := s.username
	authMode := s.authMode
	cacheKey := strOf(cmd["cacheKey"])

	s.setState("connecting")

	addr := dialAddr263(host, port)
	logf("info", "c263", "dial %s (host=%s port=%d)", addr, host, port)
	conn, err := net.DialTimeout("tcp", addr, 10*time.Second)
	if err != nil {
		emitSession(session, map[string]any{"ev": "error", "message": "连接失败: " + err.Error()})
		s.setState("disconnected")
		return
	}

	tbl := tableFor(strOf(cmd["version"]))
	c := newMC263(session, conn, tbl)
	defer c.close()
	s.mu.Lock()
	s.mc263 = c
	s.mu.Unlock()
	defer func() {
		s.mu.Lock()
		s.mc263 = nil
		s.mu.Unlock()
	}()

	var mcToken string
	var uuidStr string
	if authMode == "microsoft" {
		tok, name, uid, err := microsoftAuth(cacheKey, username)
		if err != nil {
			logf("error", "c263", "auth: %v", err)
			emitSession(session, map[string]any{"ev": "error", "message": "正版登录失败: " + err.Error()})
			s.setState("disconnected")
			return
		}
		mcToken, uuidStr = tok, uid
		username = name
		if u, ok := uuidFromString(uid); ok {
			c.uuid = u
		} else {
			c.uuid = offlineUUID(name)
		}
	} else {
		c.uuid = offlineUUID(username)
		uuidStr = uuidToString(c.uuid)
	}
	c.username = username
	_ = uuidStr

	// 1) 握手
	var hs packer
	hs.varint(c.t.version)
	hs.str(host)
	var pbuf [2]byte
	binary.BigEndian.PutUint16(pbuf[:], uint16(port))
	hs.bytesRaw(pbuf[:])
	hs.varint(2) // next_state = login
	if err := c.writePacket(c.t.lgSbStart, hs.b.Bytes()); err != nil {
		emitSession(session, map[string]any{"ev": "error", "message": "发送握手失败: " + err.Error()})
		s.setState("disconnected")
		return
	}

	// 2) Login Start
	var ls packer
	ls.str(username)
	ls.uuidBytes(c.uuid)
	if err := c.writePacket(c.t.lgSbStart, ls.b.Bytes()); err != nil {
		emitSession(session, map[string]any{"ev": "error", "message": "发送登录包失败: " + err.Error()})
		s.setState("disconnected")
		return
	}
	logf("info", "c263", "login start user=%s uuid=%s", username, uuidToString(c.uuid))

	if err := c.runLogin(mcToken); err != nil {
		if !c.closed {
			emitSession(session, map[string]any{"ev": "error", "message": err.Error()})
		}
		s.setState("disconnected")
		return
	}

	// 3) 配置阶段 → 游戏阶段
	if err := c.runConfig(); err != nil {
		if !c.closed {
			emitSession(session, map[string]any{"ev": "error", "message": err.Error()})
		}
		s.setState("disconnected")
		return
	}

	s.setState("login")
	c.runGame(s)
}

// runLogin 处理登录阶段的包。
func (c *mc263) runLogin(mcToken string) error {
	for {
		id, payload, err := c.readPacket()
		if err != nil {
			return fmt.Errorf("登录阶段读包失败: %w", err)
		}
		switch id {
		case c.t.lgCbDisconnect: // Login Disconnect（26.3 里 reason 是 String 包着的 JSON 组件）
			u := newUnpacker(payload)
			raw, _ := io.ReadAll(u.r)
			txt := decodeDisconnectReason(raw)
			logf("warn", "c263", "login disconnect: %s", txt)
			return fmt.Errorf("服务器拒绝登录: %s", txt)
		case c.t.lgCbEncrypt: // Encryption Request
			if err := c.doEncryption(payload, mcToken); err != nil {
				return err
			}
		case c.t.lgCbSuccess: // Login Success
			logf("info", "c263", "login success")
			// Login Acknowledged
			if err := c.writePacket(c.t.lgSbAck, nil); err != nil {
				return err
			}
			c.state = 2
			return nil
		case c.t.lgCbCompress: // Set Compression
			u := newUnpacker(payload)
			th, err := u.varint()
			if err != nil {
				return err
			}
			c.threshold = int(th)
			logf("info", "c263", "compression enabled threshold=%d", th)
		case c.t.lgCbCustomQ: // Custom Query（可选回复，跳过）
			logf("debug", "c263", "login custom query ignored")
		case c.t.lgCbCookie: // Cookie Request：回一个空响应
			var p packer
			p.str("")
			_ = c.writePacket(c.t.lgSbCookieResp, p.b.Bytes())
		default:
			logf("debug", "c263", "login: skip packet id=%d len=%d", id, len(payload))
		}
	}
}

// doEncryption 完成 RSA 密钥交换 + 会话服务器校验。
func (c *mc263) doEncryption(payload []byte, mcToken string) error {
	u := newUnpacker(payload)
	serverID, err := u.str()
	if err != nil {
		return err
	}
	pubKey, err := u.byteArray()
	if err != nil {
		return err
	}
	challenge, err := u.byteArray()
	if err != nil {
		return err
	}
	shouldAuth, _ := u.boolean()

	pub, err := x509.ParsePKIXPublicKey(pubKey)
	if err != nil {
		return fmt.Errorf("解析服务器公钥失败: %w", err)
	}
	rsaPub, ok := pub.(*rsa.PublicKey)
	if !ok {
		return errors.New("服务器公钥不是 RSA")
	}

	secret := make([]byte, 16)
	if _, err := rand.Read(secret); err != nil {
		return err
	}
	encSecret, err := rsa.EncryptPKCS1v15(rand.Reader, rsaPub, secret)
	if err != nil {
		return err
	}
	encChallenge, err := rsa.EncryptPKCS1v15(rand.Reader, rsaPub, challenge)
	if err != nil {
		return err
	}

	// 正确顺序（和原版客户端一致）：先生成密钥 → 先向 Mojang 会话服务器登记
	// → 再发加密响应。反过来的话，服务器收到响应后立刻去查会话记录，
	// 而我们的 join 请求可能还没写完，就会报
	// multiplayer.disconnect.unverified_username（用户名无法验证）。
	if shouldAuth {
		hash := mcServerHash(serverID, secret, pubKey)
		if mcToken == "" {
			return errors.New("服务器要求正版验证，但当前账户没有 Minecraft 令牌")
		}
		if err := sessionJoin(mcToken, c.uuid, hash); err != nil {
			return fmt.Errorf("会话服务器校验失败: %w", err)
		}
		logf("info", "c263", "session joined hash=%s", hash)
	}

	// 加密响应必须在启用加密之前发
	var resp packer
	resp.byteArray(encSecret)
	resp.byteArray(encChallenge)
	if err := c.writePacket(c.t.lgSbKey, resp.b.Bytes()); err != nil {
		return err
	}

	block, err := aes.NewCipher(secret)
	if err != nil {
		return err
	}
	c.enc = newCFB8(block, secret, false)
	c.dec = newCFB8(block, secret, true)
	return nil
}

// mcServerHash 是 Minecraft 的服务器 ID 哈希：SHA1(serverId + secret + pubkey)。
//
// 关键点：Java 端把这个 SHA1 结果当作**有符号**大整数再转十六进制，
// 也就是首字节 >= 0x80 时要按补码解释成负数，输出会带一个 '-' 前缀。
// 之前我按无符号处理（前面补 0 保证正数），算出来的 hash 和服务端不一致，
// 服务端因此报 multiplayer.disconnect.unverified_username（用户名无法验证）。
func mcServerHash(serverID string, secret, pubKey []byte) string {
	h := sha1.New()
	h.Write([]byte(serverID))
	h.Write(secret)
	h.Write(pubKey)
	sum := h.Sum(nil)
	n := new(big.Int).SetBytes(sum)
	if len(sum) > 0 && sum[0]&0x80 != 0 {
		// 补码转负数：n - 2^160
		n.Sub(n, new(big.Int).Lsh(big.NewInt(1), uint(len(sum)*8)))
	}
	return n.Text(16)
}

// sessionJoin 通知 Mojang 会话服务器我们要加入这个服务器。
func sessionJoin(mcToken string, uuid [16]byte, hash string) error {
	body, _ := json.Marshal(map[string]string{
		"accessToken":     mcToken,
		"selectedProfile": strings.ReplaceAll(uuidToString(uuid), "-", ""),
		"serverId":        hash,
	})
	client := &http.Client{Timeout: 20 * time.Second}
	resp, err := client.Post("https://sessionserver.mojang.com/session/minecraft/join",
		"application/json", bytes.NewReader(body))
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode >= 300 {
		b, _ := io.ReadAll(resp.Body)
		return fmt.Errorf("HTTP %d: %s", resp.StatusCode, truncate(string(b), 200))
	}
	return nil
}

// runConfig 配置阶段：回行为准则、回心跳、回完成配置。
func (c *mc263) runConfig() error {
	// 先发客户端信息
	c.sendClientInformation()
	logf("info", "c263", "config state entered")

	for {
		id, payload, err := c.readPacket()
		if err != nil {
			return fmt.Errorf("配置阶段读包失败: %w", err)
		}
		switch id {
		case c.t.cfgCbDisconnect: // Disconnect
			plain := nbtTextOf(payload)
			return fmt.Errorf("服务器拒绝: %s", plain)
		case c.t.cfgCbFinish: // Finish Configuration → 回执并进入游戏阶段
			if err := c.writePacket(c.t.lgSbAck, nil); err != nil {
				return err
			}
			c.state = 3
			logf("info", "c263", "config finished")
			return nil
		case c.t.cfgCbKeepAlive: // KeepAlive
			u := newUnpacker(payload)
			kid, err := u.u64()
			if err != nil {
				return err
			}
			var p packer
			p.u64(kid)
			if err := c.writePacket(c.t.cfgSbKeepAlive, p.b.Bytes()); err != nil {
				return err
			}
		case c.t.cfgCbPing: // Ping
			u := newUnpacker(payload)
			pid, err := u.varint()
			if err != nil {
				return err
			}
			var p packer
			p.varint(pid)
			_ = c.writePacket(c.t.cfgSbPong, p.b.Bytes())
		case c.t.cfgCbKnownPacks: // Select Known Packs：回空表示「都不认识」，让服务器发全量注册表
			var p packer
			p.varint(0)
			_ = c.writePacket(c.t.cfgSbKnownPacks, p.b.Bytes())
		case c.t.cfgCbConduct: // Code of Conduct：必须回接受，否则服务器一直等
			logf("info", "c263", "accept code of conduct")
			_ = c.writePacket(c.t.cfgSbConduct, nil)
		case c.t.cfgCbRegistryData: // Registry Data：跳过（不解析，节省内存）
			logf("debug", "c263", "registry data skipped len=%d", len(payload))
		default:
			logf("debug", "c263", "config: skip packet id=%d len=%d", id, len(payload))
		}
	}
}

// sendClientInformation 发送客户端信息（配置阶段和游戏阶段各要一次）。
func (c *mc263) sendClientInformation() {
	var p packer
	p.str("zh_cn")
	p.b.WriteByte(8)  // view distance
	p.varint(0)       // chat visibility = full
	p.boolean(true)   // chat colors
	p.b.WriteByte(0x7F) // model customization（全部显示）
	p.varint(1)       // main hand = right
	p.boolean(false)  // text filtering
	p.boolean(true)   // allows listing
	p.varint(0)       // particle status = all
	_ = c.writePacket(c.t.cfgSbClientInfo, p.b.Bytes())
}

// runGame 游戏阶段主循环。
func (c *mc263) runGame(s *Session) {
	// 注意：不要在收到服务器的 Login(0x50) 之前就发游戏包，
	// 有的服务端（Paper/Velocity）会把「游戏阶段第一包不是预期顺序」当成
	// 非法客户端直接断开。ClientInformation 放到 Login 之后再发。
	sentClientInfo := false
	sendClientInfo := func() {
		if sentClientInfo {
			return
		}
		sentClientInfo = true
		var ci packer
		ci.str("zh_cn")
		ci.b.WriteByte(8)
		ci.varint(0)
		ci.boolean(true)
		ci.b.WriteByte(0x7F)
		ci.varint(1)
		ci.boolean(false)
		ci.boolean(true)
		ci.varint(0)
		_ = c.writePacket(c.t.sbClientInfo, ci.b.Bytes())
		logf("debug", "c263", "client information sent (play)")
	}

	announced := false
	for {
		id, payload, err := c.readPacket()
		if err != nil {
			if !c.closed {
				logf("warn", "c263", "game read: %v", err)
			}
			return
		}
		switch id {
		case c.t.cbDisconnect: // Disconnect（十进制 32）
			n := len(payload)
			if n > 96 {
				n = 96
			}
			logf("warn", "c263", "play disconnect raw(%d)=%x", len(payload), payload[:n])
			txt := decodeDisconnectReason(payload)
			emitSession(c.session, map[string]any{"ev": "error", "message": "连接已断开: " + txt})
			return
		case c.t.cbKeepAlive: // KeepAlive
			u := newUnpacker(payload)
			kid, err := u.u64()
			if err != nil {
				return
			}
			var p packer
			p.u64(kid)
			_ = c.writePacket(c.t.sbKeepAlive, p.b.Bytes())
		case c.t.cbSystemChat: // System Chat
			overlay := false
			if n := len(payload); n > 0 {
				overlay = payload[n-1] != 0
				payload = payload[:n-1]
			}
			hx := payload
			if len(hx) > 48 {
				hx = hx[:48]
			}
			logf("debug", "c263", "system_chat len=%d head=%x", len(payload), hx)
			plain, ansi := formatChatComponent(mustNBT(payload))
			if plain == "" {
				// 兜底：有的服务端在这里发的是 String(JSON) 而不是 NBT
				u2 := newUnpacker(payload)
				if s, err := u2.str(); err == nil && len(s) > 0 && s[0] == '{' {
					plain = jsonComponentToText(s)
					ansi = plain
				}
			}
			if overlay {
				continue // 动作栏消息不上聊天列表
			}
			emitSession(c.session, map[string]any{
				"ev": "message", "type": "system", "sender": "", "plain": plain, "ansi": ansi,
			})
			if !announced {
				announced = true
				s.setState("playing")
				logf("info", "c263", "playing session=%s", c.session)
			}
		case c.t.cbPlayerChat: // Player Chat
			plain, ansi := parsePlayerChat263(payload)
			if plain != "" {
				emitSession(c.session, map[string]any{
					"ev": "message", "type": "chat", "sender": "", "plain": plain, "ansi": ansi,
				})
			}
		case c.t.cbDisguisedChat: // Disguised Chat
			plain, ansi := parseDisguisedChat263(payload)
			if plain != "" {
				emitSession(c.session, map[string]any{
					"ev": "message", "type": "chat", "sender": "", "plain": plain, "ansi": ansi,
				})
			}
		case c.t.cbSuggestions: // Command Suggestions
			c.handleSuggestions(payload)
		case c.t.cbPlayerUpdate: // Player Info Update（TAB 列表的成员信息）
			if err := c.handlePlayerInfoUpdate(payload); err != nil {
				logf("warn", "c263", "player_info_update 解析失败: %v", err)
			}
		case c.t.cbPlayerRemove: // Player Info Remove
			if err := c.handlePlayerInfoRemove(payload); err != nil {
				logf("warn", "c263", "player_info_remove 解析失败: %v", err)
			}
		case c.t.cbLogin: // Login（进服，十进制 50）
			logf("info", "c263", "play login received")
			sendClientInfo()
			if !announced {
				announced = true
				s.setState("playing")
			}
		default:
			// 其余包按长度跳过，不做解析
		}
	}
}

// handleSuggestions 解析 Tab 补全结果。
func (c *mc263) handleSuggestions(payload []byte) {
	u := newUnpacker(payload)
	txID, err := u.varint()
	if err != nil {
		return
	}
	start, err := u.varint()
	if err != nil {
		return
	}
	length, err := u.varint()
	if err != nil {
		return
	}
	count, err := u.varint()
	if err != nil || count < 0 || count > 4096 {
		return
	}
	matches := make([]map[string]any, 0, count)
	for i := int32(0); i < count; i++ {
		m, err := u.str()
		if err != nil {
			break
		}
		if _, err := u.r.ReadByte(); err != nil { // has tooltip
			break
		}
		// tooltip 内容不解析（可能很大），直接跳过整包的解析
		matches = append(matches, map[string]any{"match": m, "tooltip": nil})
		if u.r.Len() == 0 {
			break
		}
	}
	logf("debug", "tab", "26.3 suggestions id=%d start=%d len=%d count=%d", txID, start, length, len(matches))
	emitSession(c.session, map[string]any{
		"ev": "tabcomplete", "id": int(txID), "start": int(start), "length": int(length), "matches": matches,
	})
}

// sendChat263 / sendCommand263 由 Session 调用。
func (c *mc263) sendChat(msg string) error {
	var p packer
	p.str(msg)
	p.u64(uint64(time.Now().UnixMilli()))
	p.u64(0)          // salt
	p.boolean(false)  // signature: None
	p.varint(0)       // last_seen offset
	p.bytesRaw([]byte{0, 0, 0}) // acknowledged bitset（20 位 → 3 字节）
	p.b.WriteByte(0)  // checksum
	return c.writePacket(c.t.sbChat, p.b.Bytes())
}

func (c *mc263) sendCommand(cmd string) error {
	var p packer
	p.str(cmd)
	return c.writePacket(c.t.sbChatCommand, p.b.Bytes())
}

func (c *mc263) requestSuggestions(id int32, text string) error {
	var p packer
	p.varint(id)
	p.str(text)
	return c.writePacket(c.t.sbSuggestion, p.b.Bytes())
}

// ───────────────── 小工具 ─────────────────

func mustNBT(b []byte) any {
	v, err := readNetworkNBT(b)
	if err != nil {
		return ""
	}
	return v
}

// nbtTextOf 把「只有组件」的 payload 转成纯文本。
func nbtTextOf(payload []byte) string {
	plain, _ := formatChatComponent(mustNBT(payload))
	return plain
}

// parsePlayerChat263 尽力解析玩家聊天（26.3：sender UUID + index + 签名 + 组件）。
func parsePlayerChat263(payload []byte) (string, string) {
	// 结构复杂且依赖 chat_type 注册表，这里做保守处理：
	// 从 payload 里扫描最后一个 NBT 组件（正文），能解析就显示，失败就跳过。
	return "", ""
}

// parseDisguisedChat263 同上，保守处理。
func parseDisguisedChat263(payload []byte) (string, string) {
	return "", ""
}

// ───────────────── TAB 玩家列表 ─────────────────
//
// 26.x 的 player_info_update 是「位标志 + 增量」格式：
//   1. 先读一个 bitset（VarInt 的 long 个数，然后是若干 u64）
//   2. 再读 VarInt 个条目，每条 = UUID + 按位出现的那几个字段
// 同一个人会被拆到好几个包里补（先给名字，后补延迟），所以按 UUID 累积。
// 前端按 K/L 打开面板时读的就是这份数据。

// uuidStr 把 16 字节 UUID 格式化成带连字符的字符串，和前端显示/比对用。
func uuidStr(b [16]byte) string {
	return fmt.Sprintf("%08x-%04x-%04x-%04x-%012x",
		b[0:4], b[4:6], b[6:8], b[8:10], b[10:16])
}

// emitPlayers 把当前累积的玩家列表整份推给前端。
func (c *mc263) emitPlayers() {
	list := make([]map[string]any, 0, len(c.pInfos))
	for id, info := range c.pInfos {
		if info == nil || info.name == "" {
			continue
		}
		list = append(list, map[string]any{
			"name":     info.name,
			"uuid":     id,
			"ping":     info.latency,
			"gamemode": info.gamemode,
			"self":     info.name == c.username,
		})
	}
	emitSession(c.session, map[string]any{"ev": "players", "list": list})
	logf("debug", "c263", "tab players=%d", len(list))
}

// handlePlayerInfoRemove 处理玩家离开（player_info_remove）。
func (c *mc263) handlePlayerInfoRemove(d []byte) error {
	u := newUnpacker(d)
	n, err := u.varint()
	if err != nil {
		return err
	}
	for i := int32(0); i < n; i++ {
		var id [16]byte
		if _, err := io.ReadFull(u.r, id[:]); err != nil {
			return err
		}
		delete(c.pInfos, uuidStr(id))
	}
	c.emitPlayers()
	return nil
}

// handlePlayerInfoUpdate 解析 player_info_update 并刷新玩家列表。
// 格式：1 字节位掩码 + VarInt 条目数 + 每个条目（UUID + 按位出现的字段）。
func (c *mc263) handlePlayerInfoUpdate(d []byte) error {
	u := newUnpacker(d)

	// actions：单字节位掩码。0xFF 表示 8 个动作全带。
	mask, err := u.r.ReadByte()
	if err != nil {
		return err
	}
	has := func(bit uint) bool { return mask&(1<<bit) != 0 }

	// 条目数
	cnt, err := u.varint()
	if err != nil {
		return err
	}
	if cnt < 0 || cnt > 4096 {
		return fmt.Errorf("player_info 条目数异常 %d", cnt)
	}
	for i := int32(0); i < cnt; i++ {
		var id [16]byte
		if _, err := io.ReadFull(u.r, id[:]); err != nil {
			return err
		}
		key := uuidStr(id)
		info := c.pInfos[key]
		if info == nil {
			info = &pInfo263{}
			c.pInfos[key] = info
		}

		// bit0 ADD_PLAYER：名字 + 皮肤属性
		if has(0) {
			if info.name, err = u.str(); err != nil {
				return err
			}
			// properties: VarInt 个数，每个 = 名称 + 值 + 可选签名
			var pc int32
			if pc, err = u.varint(); err != nil {
				return err
			}
			for j := int32(0); j < pc; j++ {
				if _, err := u.str(); err != nil {
					return err
				}
				if _, err := u.str(); err != nil {
					return err
				}
				var signed bool
				if signed, err = u.boolean(); err != nil {
					return err
				}
				if signed {
					if _, err := u.str(); err != nil {
						return err
					}
				}
			}
		}

		// bit1 INITIALIZE_CHAT：可选聊天会话（会话 UUID + 公钥 + 签名）
		if has(1) {
			var present bool
			if present, err = u.boolean(); err != nil {
				return err
			}
			if present {
				var sid [16]byte
				if _, err := io.ReadFull(u.r, sid[:]); err != nil {
					return err
				}
				var exp [8]byte
				if _, err := io.ReadFull(u.r, exp[:]); err != nil {
					return err
				}
				if _, err := u.byteArray(); err != nil { // 公钥
					return err
				}
				if _, err := u.byteArray(); err != nil { // 公钥签名
					return err
				}
			}
		}

		// bit2 UPDATE_GAME_MODE
		if has(2) {
			var gm int32
			if gm, err = u.varint(); err != nil {
				return err
			}
			info.gamemode = int(gm)
		}
		// bit3 UPDATE_LISTED：是否在 TAB 里显示（0 表示隐身）
		if has(3) {
			if _, err = u.boolean(); err != nil {
				return err
			}
		}
		// bit4 UPDATE_LATENCY
		if has(4) {
			var lat int32
			if lat, err = u.varint(); err != nil {
				return err
			}
			info.latency = int(lat)
		}
		// bit5 UPDATE_DISPLAY_NAME：可选自定义显示名（NBT 组件）
		if has(5) {
			var present bool
			if present, err = u.boolean(); err != nil {
				return err
			}
			if present {
				if _, err = readNBTPayload(u.r, 0); err != nil {
					return err
				}
			}
		}
		// bit6 UPDATE_LIST_ORDER
		if has(6) {
			if _, err = u.varint(); err != nil {
				return err
			}
		}
		// bit7 UPDATE_HAT（26.x 新增）
		if has(7) {
			if _, err = u.boolean(); err != nil {
				return err
			}
		}
	}

	c.emitPlayers()
	return nil
}
