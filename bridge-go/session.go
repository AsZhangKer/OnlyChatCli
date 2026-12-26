package main

import (
	"bytes"
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/Tnze/go-mc/bot"
	"github.com/Tnze/go-mc/bot/basic"
	"github.com/Tnze/go-mc/bot/msg"
	"github.com/Tnze/go-mc/bot/playerlist"
	"github.com/Tnze/go-mc/chat"
	"github.com/Tnze/go-mc/data/packetid"
	pk "github.com/Tnze/go-mc/net/packet"
	"github.com/Tnze/go-mc/offline"
)

func timeNow() time.Time { return time.Now() }

const version = "1.20.1"

// supportedVersions 返回本后端支持的版本。
// 注意不要再带 "auto"：前端会自己把 auto 插到列表最前面，后端给了就会重复。
func supportedVersions() []string {
	seen := map[string]bool{}
	out := make([]string, 0, len(mcGenVersions)+2)
	for _, v := range mcGenVersions {
		if !seen[v.Version] {
			seen[v.Version] = true
			out = append(out, v.Version)
		}
	}
	for _, v := range []string{"26.2", "26.3"} {
		if !seen[v] {
			out = append(out, v)
		}
	}
	return out
}

// ─────────────────────────── 会话 ───────────────────────────

// srvAddr 决定 TCP 真正要连的地址。
//
// 原生客户端有一条容易被忽略的规则：地址里没写端口时，先查
// _minecraft._tcp.<域名> 的 SRV 记录，用 SRV 给出的 target:port 建连，
// 但握手包里仍然填用户输入的原始域名（Velocity / BungeeCord 靠这个字段
// 做虚拟主机路由）。很多服务器把入口挂在非 25565 端口上，就是靠 SRV 暴露的。
//
// go-mc 的 Dialer 只在「地址里不含端口」时才去查 SRV，而前端总是把
// host 和 port 分开传过来，拼出来一律带端口，于是 SRV 永远不生效 —— 之前
// example.com / example.org 连不上就是这个原因。
//
// 这里把「端口是默认 25565 且主机不是 IP」还原成不带端口的写法交给 go-mc：
// 它会自己查 SRV 并按结果建连，而 join() 里的 SplitHostPort 会回退成
// host=原域名、port=25565，握手地址因此保持正确。
func srvAddr(host string, port int) string {
	if port == 25565 && net.ParseIP(host) == nil {
		return host
	}
	return net.JoinHostPort(host, strconv.Itoa(port))
}

type Session struct {
	id       string
	host     string
	port     int
	username string
	authMode string

	client  *bot.Client
	player  *basic.Player
	pl      *playerlist.PlayerList
	chatMgr *msg.Manager

	mu    sync.Mutex
	state string // connecting / playing / disconnected

	statsMu sync.Mutex
	stats   statsState

	// 移动包循环（反作弊兼容）
	posMu       sync.Mutex
	px, py, pz  float64
	onGround    bool
	hasPos      bool
	moveRunning bool
	stopCh      chan struct{}
	writeMu     sync.Mutex // 保护 Conn.Writer，避免多 goroutine 写包交错

	pendingTabs sync.Map // transactionId -> struct{}
	closed      bool

	// 26.3 自研协议客户端（非 nil 表示这个会话走自己实现的协议栈）
	mc263 *mc263
	// 26.3 的 Tab 补全请求序号
	tabID263 int32

	// 数据驱动的通用协议客户端（1.17 ~ 26.1，见 genclient.go）
	gen *genClient
}

func (s *Session) genClient() *genClient {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.gen
}

func (s *Session) setState(st string) {
	s.mu.Lock()
	changed := s.state != st
	s.state = st
	s.mu.Unlock()
	if changed {
		emitSession(s.id, map[string]any{"ev": "state", "value": st})
	}
}

// ─────────────────────────── 管理器 ───────────────────────────

type Manager struct {
	mu       sync.Mutex
	sessions map[string]*Session
}

func NewManager() *Manager {
	return &Manager{sessions: make(map[string]*Session)}
}

func (m *Manager) get(id string) *Session {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.sessions[id]
}

func (m *Manager) Connect(id string, cmd map[string]any) {
	m.mu.Lock()
	if old, ok := m.sessions[id]; ok {
		m.mu.Unlock()
		old.Close("reconnect")
		m.mu.Lock()
		delete(m.sessions, id)
	}
	m.mu.Unlock()

	host := strOf(cmd["host"])
	if host == "" {
		emitSession(id, map[string]any{"ev": "error", "message": "服务器地址为空"})
		return
	}
	port := int(numOf(cmd["port"], 25565))
	username := strOf(cmd["username"])
	if username == "" {
		username = "mccli"
	}
	auth := strOf(cmd["auth"])
	if auth != "microsoft" {
		auth = "offline"
	}

	logf("info", "connect", "session=%s host=%s:%d user=%s auth=%s", id, host, port, username, auth)

	s := &Session{
		id:       id,
		host:     host,
		port:     port,
		username: username,
		authMode: auth,
		onGround: true, // 聊天 bot 不模拟重力，默认贴地
		stopCh:   make(chan struct{}),
	}
	m.mu.Lock()
	m.sessions[id] = s
	m.mu.Unlock()

	s.setState("connecting")

	ver := strOf(cmd["version"])
	if ver == "1.20.x" {
		cmd["version"] = version
	}
	go startGenClient(s, cmd)
}

func (s *Session) run(cmd map[string]any) {
	client := bot.NewClient()
	s.client = client

	// 认证：离线用名字派生 UUID；正版用登录阶段拿到的 token
	if s.authMode == "microsoft" {
		tok, name, id, err := microsoftAuth(strOf(cmd["cacheKey"]), s.username)
		if err != nil {
			logf("error", "auth", "microsoft login failed: %v", err)
			emitSession(s.id, map[string]any{"ev": "error", "message": "正版登录失败: " + err.Error()})
			s.setState("disconnected")
			return
		}
		client.Auth = bot.Auth{Name: name, UUID: id, AsTk: tok}
		s.username = name
	} else {
		client.Auth = bot.Auth{
			Name: s.username,
			UUID: hex.EncodeToString(func() []byte { u := offline.NameToUUID(s.username); return u[:] }()),
		}
	}

	// 基础玩家状态（GameStart / Disconnect / 血量）
	s.player = basic.NewPlayer(client, basic.DefaultSettings, basic.EventsListener{
		GameStart: func() error {
			logf("info", "event", "game start session=%s version=%s", s.id, version)
			s.setState("playing")
			emitSession(s.id, map[string]any{"ev": "version", "value": version})
			s.pushPlayers()
			// 注意：GameStart 的 Priority(64) 比解析登录包的 handler(0) 先执行，
			// 这里读到的 Gamemode/DimensionName 还是默认值。
			// 真正的状态刷新放在 initStatsHandlers 里那个 Priority -1 的登录包 handler。
			// 移动包循环要等坐标就位后才真正发包，这里先启动起来。
			s.startMoveLoop()
			return nil
		},
		// 服务器强制传送（出生、/tp、进维度）时更新坐标
		Teleported: func(x, y, z float64, yaw, pitch float32, flags byte, teleportID int32) error {
			s.setPosition(x, y, z)
			// 必须回确认包，否则服务器会一直等确认、不再接受后续移动包
			if s.player != nil {
				if err := s.player.AcceptTeleportation(pk.VarInt(teleportID)); err != nil {
					logf("warn", "move", "accept teleport failed session=%s: %v", s.id, err)
				}
			}
			emitSession(s.id, map[string]any{
				"ev": "position", "x": x, "y": y, "z": z, "yaw": yaw, "pitch": pitch,
			})
			return nil
		},
		Disconnect: func(reason chat.Message) error {
			text := reason.ClearString()
			logf("warn", "event", "disconnect session=%s reason=%s", s.id, text)
			emitSession(s.id, map[string]any{"ev": "kicked", "reason": text})
			// 统一走 setState，它会去重，避免同一次断开推好几遍
			s.setState("disconnected")
			return errors.New("disconnected by server")
		},
		HealthChange: func(health float32, food int32, sat float32) error {
			emitSession(s.id, map[string]any{
				"ev": "health", "health": health, "food": food, "saturation": sat,
			})
			return nil
		},
	})

	s.pl = playerlist.New(client)

	s.chatMgr = msg.New(client, s.player, s.pl, msg.EventsHandler{
		SystemChat: func(m chat.Message, overlay bool) error {
			s.emitMessage(m, "system", overlay)
			return nil
		},
		PlayerChatMessage: func(m chat.Message, validated bool) error {
			s.emitMessage(m, "chat", false)
			return nil
		},
		DisguisedChat: func(m chat.Message) error {
			s.emitMessage(m, "chat", false)
			return nil
		},
	})

	// 补全响应
	client.Events.AddListener(bot.PacketHandler{
		ID: packetid.ClientboundCommandSuggestions,
		F:  s.handleSuggestions,
	})

	// 状态栏：经验、游戏模式、服务器品牌
	s.initStatsHandlers()

	// 玩家列表变化时实时推送
	s.initPlayerListHandlers()

	addr := srvAddr(s.host, s.port)
	// 连接超时：SRV/DNS 解析 + TCP 建连 + 登录握手总共 20 秒。
	// 不加超时的话，服务器不响应（防火墙丢包、端口假死）时会一直卡在「连接中」，
	// 用户既看不到失败原因也退不出来。
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	if err := client.JoinServerWithOptions(addr, bot.JoinOptions{Context: ctx}); err != nil {
		logf("error", "connect", "join failed session=%s: %v", s.id, err)
		msg := "连接失败: " + err.Error()
		if errors.Is(err, context.DeadlineExceeded) {
			msg = "连接超时：服务器没有响应，检查地址/端口是否可达、是否需要代理"
		}
		emitSession(s.id, map[string]any{"ev": "error", "message": msg})
		s.setState("disconnected")
		return
	}
	logf("info", "connect", "joined session=%s", s.id)

	// 进入 play 状态后接管 Writer：移动包由独立 goroutine 定时发送，
	// 必须保证整包原子写出，否则会和聊天/补全的包交错。
	if client.Conn != nil {
		client.Conn.Writer = lockedWriter{mu: &s.writeMu, w: client.Conn.Writer}
	}

	var endReason error
	for {
		err := client.HandleGame()
		if err == nil {
			continue
		}
		var perr bot.PacketHandlerError
		if errors.As(err, &perr) {
			// 单个包处理出错不影响连接，记日志继续。
			// 注意：handlePacket 返回的是值类型 PacketHandlerError（不是指针），
			// 这里必须用值来 As，否则永远匹配不上——以前写成 *bot.PacketHandlerError，
			// 导致这层保护形同虚设，任何 handler 报错都会直接断开整条连接。
			logf("warn", "packet", "handler error session=%s: %v", s.id, perr)
			continue
		}
		logf("warn", "event", "connection ended session=%s: %v", s.id, err)
		endReason = err
		break
	}

	s.stopMove() // 连接已断，停止发移动包

	// 把断开原因告诉前端，否则用户只看到「掉线了」，完全不知道断在哪。
	// 主动断开/正常关闭不提示（那些是用户自己点的，报错反而吓人）。
	if endReason != nil {
		msg := endReason.Error()
		low := strings.ToLower(msg)
		quiet := strings.Contains(low, "use of closed") ||
			strings.Contains(low, "eof") ||
			strings.Contains(low, "disconnected by server")
		if !quiet {
			emitSession(s.id, map[string]any{"ev": "error", "message": "连接中断: " + msg})
		}
	}
	s.setState("disconnected")
}

// emitMessage 把聊天组件转成前端要的格式
func (s *Session) emitMessage(m chat.Message, typ string, overlay bool) {
	plain := m.ClearString()
	if overlay {
		typ = "actionbar"
	}
	// 玩家聊天的明文通常形如 "<Steve> 你好"，把尖括号里的名字抽出来给前端做私聊。
	sender := ""
	if strings.HasPrefix(plain, "<") {
		if idx := strings.Index(plain, ">"); idx > 1 {
			sender = plain[1:idx]
		}
	}
	logf("debug", "msg", "%s session=%s %s", typ, s.id, truncate(plain, 200))
	emitSession(s.id, map[string]any{
		"ev":     "message",
		"type":   typ,
		"plain":  plain,
		"ansi":   m.String(), // go-mc 的 String() 直接输出 ANSI 转义序列
		"sender": sender,
	})
}

// ─────────────────────────── 命令 ───────────────────────────

func (m *Manager) Chat(id, text string, isCommand bool) {
	s := m.get(id)
	if s == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "未连接"})
		return
	}
	// 数据驱动通用协议栈（1.17 ~ 26.1）
	if gc := s.genClient(); gc != nil {
		if text == "" {
			return
		}
		logf("info", "send", "session=%s gen(%s) command=%v text=%s", id, gc.def.Version, isCommand, text)
		var err error
		if isCommand {
			err = gc.sendCommand(text)
		} else {
			err = gc.sendChat(text)
		}
		if err != nil {
			logf("error", "send", "gen failed: %v", err)
			emitSession(id, map[string]any{"ev": "error", "message": "发送失败: " + err.Error()})
		}
		return
	}
	// 26.3 走自研协议栈
	if c := s.mc263Client(); c != nil {
		if text == "" {
			return
		}
		logf("info", "send", "session=%s 26.3 command=%v text=%s", id, isCommand, text)
		var err error
		if isCommand {
			cmd := text
			for len(cmd) > 0 && cmd[0] == '/' {
				cmd = cmd[1:]
			}
			err = c.sendCommand(cmd)
		} else {
			err = c.sendChat(text)
		}
		if err != nil {
			logf("error", "send", "26.3 failed: %v", err)
			emitSession(id, map[string]any{"ev": "error", "message": "发送失败: " + err.Error()})
		}
		return
	}
	if s.client == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "未连接"})
		return
	}
	if text == "" {
		return
	}
	logf("info", "send", "session=%s command=%v text=%s", id, isCommand, text)
	var err error
	if isCommand {
		err = s.sendCommand(text)
	} else {
		err = s.chatMgr.SendMessage(text)
	}
	if err != nil {
		logf("error", "send", "failed: %v", err)
		emitSession(id, map[string]any{"ev": "error", "message": "发送失败: " + err.Error()})
	}
}

// sendCommand 发送 / 开头的命令（1.20.1 的 chat_command 包）
func (s *Session) sendCommand(cmd string) error {
	// 去掉前导斜杠
	for len(cmd) > 0 && cmd[0] == '/' {
		cmd = cmd[1:]
	}
	return s.client.Conn.WritePacket(pk.Marshal(
		packetid.ServerboundChatCommand,
		pk.String(cmd),
		pk.Long(time.Now().UnixMilli()),
		pk.Long(0),
		pk.VarInt(0),          // argumentSignatures 空
		pk.VarInt(0),          // messageCount
		pk.NewFixedBitSet(20), // acknowledged：1.20.1 是 20 位，必须写满 3 字节
	))
}

func (m *Manager) TabComplete(id string, cmd map[string]any) {
	s := m.get(id)
	if s == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "未连接"})
		return
	}
	text := strOf(cmd["text"])
	txID := int(numOf(cmd["id"], 1))
	logf("info", "tab", "request session=%s id=%d text=%s", id, txID, text)

	// 数据驱动协议栈的补全
	if gc := s.genClient(); gc != nil {
		if err := gc.requestTabComplete(int32(txID), text); err != nil {
			logf("error", "tab", "gen write failed: %v", err)
			emitSession(id, map[string]any{"ev": "tabcomplete", "id": txID, "matches": []string{}})
		}
		return
	}
	// 26.3：走自研协议栈（azalea 那套没暴露补全入口，我们自己发的）
	if c := s.mc263Client(); c != nil {
		if err := c.requestSuggestions(int32(txID), text); err != nil {
			logf("error", "tab", "26.3 write failed: %v", err)
			emitSession(id, map[string]any{"ev": "tabcomplete", "id": txID, "matches": []string{}})
		}
		return
	}
	if s.client == nil {
		emitSession(id, map[string]any{"ev": "error", "message": "未连接"})
		return
	}

	s.pendingTabs.Store(txID, struct{}{})
	err := s.client.Conn.WritePacket(pk.Marshal(
		packetid.ServerboundCommandSuggestion,
		pk.VarInt(txID),
		pk.String(text),
	))
	if err != nil {
		logf("error", "tab", "write failed: %v", err)
		emitSession(id, map[string]any{"ev": "tabcomplete", "id": txID, "matches": []string{}})
	}
}

// mc263Client 取这个会话的 26.3 客户端（加锁，避免和建连并发读写）。
func (s *Session) mc263Client() *mc263 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.mc263
}

// handleSuggestions 解析 ClientboundCommandSuggestions
func (s *Session) handleSuggestions(p pk.Packet) error {
	logf("debug", "tab", "suggestions packet in, %d bytes", len(p.Data))
	r := bytes.NewReader(p.Data)
	var txID, start, length, count pk.VarInt
	if _, err := txID.ReadFrom(r); err != nil {
		return nil
	}
	if _, err := start.ReadFrom(r); err != nil {
		return nil
	}
	if _, err := length.ReadFrom(r); err != nil {
		return nil
	}
	if _, err := count.ReadFrom(r); err != nil {
		return nil
	}

	matches := make([]map[string]any, 0, int(count))
	for i := 0; i < int(count); i++ {
		var match pk.String
		if _, err := match.ReadFrom(r); err != nil {
			break
		}
		// tooltip: Option<Chat>
		var hasTooltip pk.Boolean
		if _, err := hasTooltip.ReadFrom(r); err != nil {
			break
		}
		if hasTooltip {
			var tip chat.Message
			if _, err := tip.ReadFrom(r); err != nil {
				break
			}
		}
		matches = append(matches, map[string]any{"match": string(match), "tooltip": nil})
	}

	logf("debug", "tab", "response id=%d start=%d len=%d count=%d", int(txID), int(start), int(length), len(matches))
	emitSession(s.id, map[string]any{
		"ev":      "tabcomplete",
		"id":      int(txID),
		"start":   int(start),
		"length":  int(length),
		"matches": matches,
	})
	return nil
}

func (m *Manager) PushPlayers(id string) {
	if s := m.get(id); s != nil {
		s.pushPlayers()
	}
}

func (s *Session) pushPlayers() {
	if g := s.genClient(); g != nil {
		g.pMu.Lock()
		defer g.pMu.Unlock()
		g.emitPlayersLocked()
		return
	}
	if s.pl == nil {
		return
	}
	list := make([]map[string]any, 0, len(s.pl.PlayerInfos))
	for u, info := range s.pl.PlayerInfos {
		if info == nil {
			continue
		}
		list = append(list, map[string]any{
			"name":     info.Name,
			"uuid":     u.String(),
			"ping":     int(info.Latency),
			"gamemode": int(info.Gamemode),
			"self":     info.Name == s.username,
		})
	}
	emitSession(s.id, map[string]any{"ev": "players", "list": list})
}

func (m *Manager) Disconnect(id string) {
	m.mu.Lock()
	s := m.sessions[id]
	delete(m.sessions, id)
	m.mu.Unlock()
	if s != nil {
		s.Close("client request")
		s.setState("disconnected")
	}
}

func (m *Manager) CloseAll() {
	m.mu.Lock()
	all := make([]*Session, 0, len(m.sessions))
	for _, s := range m.sessions {
		all = append(all, s)
	}
	m.sessions = make(map[string]*Session)
	m.mu.Unlock()
	for _, s := range all {
		s.Close("shutdown")
	}
}

func (s *Session) Close(reason string) {
	s.mu.Lock()
	if s.closed {
		s.mu.Unlock()
		return
	}
	s.closed = true
	s.mu.Unlock()

	// 先停移动包循环，再关连接，避免往已关闭的连接里写包
	s.stopMove()

	logf("info", "disconnect", "session=%s reason=%s", s.id, reason)
	// 26.3 自研协议栈的连接也要关掉，否则 goroutine 和 socket 会泄漏
	s.mu.Lock()
	mc := s.mc263
	s.mc263 = nil
	gc := s.gen
	s.gen = nil
	s.mu.Unlock()
	if mc != nil {
		mc.close()
	}
	if gc != nil {
		gc.close()
	}
	// 连接没建立成功时 Conn 是 nil，go-mc 的 Client.Close 会直接解引用它导致 panic，
	// 所以必须逐层判空。
	if s.client != nil && s.client.Conn != nil {
		_ = s.client.Close()
	}
}

// ─────────────────────────── 占位（下一步实现）───────────────────────────

func doPing(cmd map[string]any) {
	host := strOf(cmd["host"])
	port := int(numOf(cmd["port"], 25565))
	key := strOf(cmd["key"])
	start := time.Now()
	resp, delay, err := bot.PingAndListTimeout(srvAddr(host, port), 6*time.Second)
	if err != nil {
		// ping 失败原因要记下来：DNS 解析、连接被拒、超时、协议不符，
		// 每种的处理方式都不一样，没有这条日志就只能猜。
		logf("warn", "ping", "%s:%d failed: %v", host, port, err)
		emit(map[string]any{"ev": "pong", "ok": false, "error": err.Error(), "key": key, "latency": -1})
		return
	}
	var data any
	_ = json.Unmarshal(resp, &data)
	motdPlain, motdAnsi := "", ""
	if m, ok := data.(map[string]any); ok {
		if desc, ok := m["description"]; ok {
			motdPlain, motdAnsi = compText(desc, nil)
		}
	}
	emit(map[string]any{
		"ev": "pong", "ok": true, "data": data, "key": key,
		"motd": motdPlain, "motdAnsi": motdAnsi,
		"latency": int(time.Since(start).Milliseconds()),
	})
	logf("debug", "ping", "%s:%d ok delay=%v", host, port, delay)
}

func doLogin(cmd map[string]any) {
	account := strOf(cmd["account"])
	// 前端用它自己的 "main" 会话 id 来接收 login / msa_code 事件
	emit(map[string]any{"ev": "login", "ok": nil, "stage": "start", "account": account})
	tok, name, id, err := microsoftAuth(account, "")
	if err != nil {
		emit(map[string]any{"ev": "login", "ok": false, "account": account, "error": err.Error()})
		return
	}
	_ = tok
	emit(map[string]any{"ev": "login", "ok": true, "account": account, "name": name, "uuid": id})
}
