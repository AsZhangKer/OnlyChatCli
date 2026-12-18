package main

import (
	"bytes"
	"regexp"
	"strconv"

	"github.com/Tnze/go-mc/bot"
	"github.com/Tnze/go-mc/chat"
	"github.com/Tnze/go-mc/data/packetid"
	pk "github.com/Tnze/go-mc/net/packet"
)

// ─────────────────────────── 状态栏数据 ───────────────────────────
//
// 前端的状态栏会显示：游戏模式、坐标、经验等级、TPS、服务器品牌。
// 这里把对应的事件补齐。
//
// 注意：前端每收到一次 stats 事件就会用事件里的值覆盖全部字段，
// 所以每次都要发「全量」，不能只发变化的字段，否则没带的字段会被清空。

var gamemodeNames = []string{"survival", "creative", "adventure", "spectator"}

func gamemodeName(b byte) string {
	if int(b) < len(gamemodeNames) {
		return gamemodeNames[b]
	}
	return ""
}

type statsState struct {
	gamemode  string
	dimension string
	level     int
	points    int
	progress  float64
	brand     string
	tps       float64
	mspt      float64
}

// initStatsHandlers 注册经验、游戏模式、服务器品牌相关的包处理。
func (s *Session) initStatsHandlers() {
	c := s.client

	// 经验条 / 等级 / 总经验
	c.Events.AddListener(bot.PacketHandler{
		ID: packetid.ClientboundSetExperience,
		F: func(p pk.Packet) error {
			var bar pk.Float
			var level, total pk.VarInt
			if err := p.Scan(&bar, &level, &total); err != nil {
				return nil // 包格式不符就当没收到，别把连接搞断
			}
			s.statsMu.Lock()
			s.stats.progress = float64(bar)
			s.stats.level = int(level)
			s.stats.points = int(total)
			s.statsMu.Unlock()
			s.emitStats()
			return nil
		},
	})

	// 游戏模式切换（event == 3 表示 change game mode）
	c.Events.AddListener(bot.PacketHandler{
		ID: packetid.ClientboundGameEvent,
		F: func(p pk.Packet) error {
			var ev pk.Byte
			var val pk.Float
			if err := p.Scan(&ev, &val); err != nil {
				return nil
			}
			if int(ev) == 3 {
				s.statsMu.Lock()
				s.stats.gamemode = gamemodeName(byte(val))
				s.statsMu.Unlock()
				s.emitStats()
			}
			return nil
		},
	})

	// 登录包：basic 的解析 handler 是 Priority 0，GameStart 回调是 64（先跑），
	// 所以这里用 -1 排在解析之后，才能读到真正的游戏模式和维度。
	c.Events.AddListener(bot.PacketHandler{
		Priority: -1,
		ID:       packetid.ClientboundLogin,
		F: func(p pk.Packet) error {
			s.refreshStatsFromPlayer()
			s.emitStats()
			return nil
		},
	})

	// 换维度 / 重生后同步游戏模式和维度。
	// Priority 用 -1 保证排在 basic.Player(0) 之后执行，这样读到的才是更新后的值。
	c.Events.AddListener(bot.PacketHandler{
		Priority: -1,
		ID:       packetid.ClientboundRespawn,
		F: func(p pk.Packet) error {
			s.refreshStatsFromPlayer()
			s.emitStats()
			return nil
		},
	})

	// 服务器品牌（minecraft:brand 自定义负载）
	c.Events.AddListener(bot.PacketHandler{
		ID: packetid.ClientboundCustomPayload,
		F: func(p pk.Packet) error {
			var id pk.String
			var data pk.ByteArray
			if err := p.Scan(&id, &data); err != nil {
				return nil
			}
			if string(id) != "minecraft:brand" {
				return nil
			}
			r := bytes.NewReader(data)
			var brand pk.String
			if _, err := brand.ReadFrom(r); err != nil {
				return nil
			}
			s.statsMu.Lock()
			s.stats.brand = string(brand)
			s.statsMu.Unlock()
			s.emitStats()
			return nil
		},
	})

	// TPS：原版协议没有这个字段，常见做法是从 tab 列表的页眉/页脚里读。
	// 服务器通常每秒推一次，所以只在数值真的变了才通知前端，避免刷屏。
	c.Events.AddListener(bot.PacketHandler{
		ID: packetid.ClientboundTabList,
		F: func(p pk.Packet) error {
			var header, footer chat.Message
			if err := p.Scan(&header, &footer); err != nil {
				return nil
			}
			text := header.ClearString() + "\n" + footer.ClearString()
			tps, ok := parseTps(text)
			if !ok {
				return nil
			}
			s.statsMu.Lock()
			changed := tps != s.stats.tps
			s.stats.tps = tps
			s.statsMu.Unlock()
			if changed {
				s.emitStats()
			}
			return nil
		},
	})
}

// tpsRe 从 tab 列表的页眉/页脚里抠 TPS。常见格式：
//   "TPS: 20.0"  "TPS 19.98, 20.0, 20.0"  "tps:20.00"
var tpsRe = regexp.MustCompile(`(?i)tps[^0-9]{0,6}([0-9]{1,3}(?:\.[0-9]+)?)`)

// parseTps 返回文本里第一个像 TPS 的数字，取不到返回 false。
func parseTps(text string) (float64, bool) {
	m := tpsRe.FindStringSubmatch(text)
	if len(m) < 2 {
		return 0, false
	}
	v, err := strconv.ParseFloat(m[1], 64)
	if err != nil || v <= 0 || v > 1000 {
		return 0, false
	}
	return v, true
}

// initPlayerListHandlers 在玩家列表变化后把最新列表推给前端。
//
// playerlist 包本身不频繁（加入/离开/改名时才发），所以不需要防抖，
// 但要注意必须排在 playerlist.PlayerList 的处理之后（Priority -1），否则推的是旧数据。
func (s *Session) initPlayerListHandlers() {
	c := s.client
	push := func(p pk.Packet) error {
		s.pushPlayers()
		return nil
	}
	c.Events.AddListener(
		bot.PacketHandler{Priority: -1, ID: packetid.ClientboundPlayerInfoUpdate, F: push},
		bot.PacketHandler{Priority: -1, ID: packetid.ClientboundPlayerInfoRemove, F: push},
	)
}

// emitStats 把当前状态整份推给前端。
func (s *Session) emitStats() {
	s.statsMu.Lock()
	st := s.stats
	s.statsMu.Unlock()
	emitSession(s.id, map[string]any{
		"ev":        "stats",
		"gamemode":  st.gamemode,
		"dimension": st.dimension,
		"level":     st.level,
		"points":    st.points,
		"progress":  st.progress,
		"tps":       st.tps,
		"mspt":      st.mspt,
		"brand":     st.brand,
	})
}

// refreshStatsFromPlayer 从 basic.Player 里同步游戏模式和维度。
// 登录包和重生包都会更新这两个字段，所以进出维度后要重新取一次。
func (s *Session) refreshStatsFromPlayer() {
	if s.player == nil {
		return
	}
	s.statsMu.Lock()
	s.stats.gamemode = gamemodeName(s.player.Gamemode)
	s.stats.dimension = s.player.DimensionName
	s.statsMu.Unlock()
}
