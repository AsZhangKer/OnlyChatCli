package main

import (
	"io"
	"sync"
	"time"

	"github.com/Tnze/go-mc/data/packetid"
	pk "github.com/Tnze/go-mc/net/packet"
)

// ─────────────────────────── 移动包与反作弊兼容 ───────────────────────────
//
// 纯聊天 bot 如果完全不发移动包，Grim 这类反作弊的 TickTimer 会认为客户端
// 没有按时上报 tick，长时间挂机会持续累加违规。
//
// 原版客户端即使站着不动，也是每 tick 发一次 onGround 状态、每秒补一次完整坐标。
// 这里按同样的节奏补包：
//   - 每 50ms 一个 tick
//   - 每个 tick 发 ServerboundMovePlayerStatusOnly（只带 onGround）
//   - 每 20 个 tick（1 秒）发一次 ServerboundMovePlayerPos（完整坐标）
//
// 注意 1.20.1 没有 ServerboundTickEnd 包（那是 1.21.2+ 才引入的），
// 所以这个版本不需要补 tick_end；将来换更高版本的后端时才需要加。

// lockedWriter 给底层连接加一把锁。
//
// go-mc 的 Conn.WritePacket 直接写 c.Writer，没有并发保护。
// 移动包由独立 goroutine 定时发送，会和聊天/补全的写操作撞车，
// 两个包的字节交错就会把整条连接写坏。
//
// 好在 Packet.Pack 无论压缩与否都是「攒好整个包再一次性 Write」，
// 所以只要保证 Write 互斥，就能保证整包原子写出。
type lockedWriter struct {
	mu *sync.Mutex
	w  io.Writer
}

func (l lockedWriter) Write(p []byte) (int, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.w.Write(p)
}

// startMoveLoop 启动 20Hz 的移动包循环。重复调用是安全的（只会起一个）。
func (s *Session) startMoveLoop() {
	s.posMu.Lock()
	if s.moveRunning || s.stopCh == nil {
		s.posMu.Unlock()
		return
	}
	s.moveRunning = true
	stop := s.stopCh
	s.posMu.Unlock()

	go func() {
		// Windows 的系统定时器精度约 15.6ms，50ms 的 ticker 实际会在 46~62ms 之间，
		// 和原版客户端在 Windows 上的表现一致，不必额外补偿。
		ticker := time.NewTicker(50 * time.Millisecond)
		defer ticker.Stop()
		var n int64
		var sent int64
		for {
			select {
			case <-stop:
				logf("debug", "move", "tick loop stopped session=%s sent=%d", s.id, sent)
				return
			case <-ticker.C:
				n++
				if s.sendMove(n%20 == 0) {
					sent++
				}
				// 每 10 秒记一次发包计数，方便事后确认反作弊补包真的在跑
				if n%200 == 0 {
					logf("debug", "move", "session=%s ticks=%d sent=%d", s.id, n, sent)
				}
			}
		}
	}()
	logf("debug", "move", "tick loop started session=%s", s.id)
}

// sendMove 发一个移动包。full=true 发完整坐标，否则只发 onGround。
// 返回是否真的写成功了。
func (s *Session) sendMove(full bool) bool {
	s.posMu.Lock()
	x, y, z := s.px, s.py, s.pz
	onGround := s.onGround
	ok := s.hasPos
	s.posMu.Unlock()

	if !ok || s.client == nil || s.client.Conn == nil {
		return false
	}

	var err error
	if full {
		err = s.client.Conn.WritePacket(pk.Marshal(
			packetid.ServerboundMovePlayerPos,
			pk.Double(x), pk.Double(y), pk.Double(z),
			pk.Boolean(onGround),
		))
	} else {
		err = s.client.Conn.WritePacket(pk.Marshal(
			packetid.ServerboundMovePlayerStatusOnly,
			pk.Boolean(onGround),
		))
	}
	if err != nil {
		logf("warn", "move", "write failed session=%s: %v", s.id, err)
		return false
	}
	return true
}

// stopMove 停掉移动包循环（幂等）。
func (s *Session) stopMove() {
	if s.stopCh == nil {
		return
	}
	select {
	case <-s.stopCh:
	default:
		close(s.stopCh)
	}
}

// setPosition 记录最新坐标（由 Teleported 回调调用）。
func (s *Session) setPosition(x, y, z float64) {
	s.posMu.Lock()
	s.px, s.py, s.pz = x, y, z
	s.hasPos = true
	s.posMu.Unlock()
}

// position 返回当前坐标快照。
func (s *Session) position() (x, y, z float64, ok bool) {
	s.posMu.Lock()
	defer s.posMu.Unlock()
	return s.px, s.py, s.pz, s.hasPos
}
