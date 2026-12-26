// Mistcraft Client 协议后端（Go 版）
//
// 与 C++ 前端之间的约定完全不变：stdin 读 NDJSON 命令，stdout 写 NDJSON 事件，
// 日志一律走 stderr。这样前端不需要任何改动。
//
// 相比原来的 Node 版：
//   - 单个静态 exe，无运行时依赖（不需要 node / node_modules）
//   - 常驻内存约 20-40MB（Node 版是 90-170MB）
package main

import (
	"bufio"
	"encoding/json"
	"os"
	"runtime"
	"runtime/debug"
	"strconv"
	"sync"
	"syscall"
	"time"

	mcnet "github.com/Tnze/go-mc/net"
)

// ─────────────────────────── 输出 ───────────────────────────

var (
	outMu sync.Mutex
	out   = bufio.NewWriterSize(os.Stdout, 64*1024)
)

// emit 向 stdout 写一行 NDJSON。所有事件都要经过这里保证串行。
func emit(v any) {
	b, err := json.Marshal(v)
	if err != nil {
		return
	}
	outMu.Lock()
	defer outMu.Unlock()
	out.Write(b)
	out.WriteByte('\n')
	out.Flush() // 前端是按行读的，必须立刻刷
}

// emitSession 带上会话 id 的事件
func emitSession(session string, v map[string]any) {
	v["session"] = session
	emit(v)
}

// ─────────────────────────── 主循环 ───────────────────────────

var manager = NewManager()

// watchParent 监视启动它的前端进程句柄；前端被强制结束（任务管理器、
// 关闭控制台窗口等）时后端自行退出，避免残留后台进程。
func watchParent(pid uint32) {
	h, err := syscall.OpenProcess(syscall.SYNCHRONIZE, false, pid)
	if err != nil {
		return
	}
	defer syscall.CloseHandle(h)
	_, _ = syscall.WaitForSingleObject(h, 0xFFFFFFFF)
	os.Exit(0)
}

func main() {
	// 给 Go 的堆设一个软上限：GC 会更积极地把内存还给系统，
	// 代价是少量 CPU，换来的常驻内存能压到 30MB 上下。
	debug.SetMemoryLimit(48 << 20)
	runtime.GOMAXPROCS(2) // 只是聊天/补全，不需要多核并行

	// 全局拨号超时：服务器不可达时（防火墙丢包、端口假死）不让它无限等待。
	// 状态查询和登录都走这个 dialer。
	mcnet.DefaultDialer.Timeout = 10 * time.Second

	logf("info", "init", "go bridge starting version=%s go=%s os=%s arch=%s",
		version, runtime.Version(), runtime.GOOS, runtime.GOARCH)
	logf("info", "init", "cwd=%s appdata=%s", mustCwd(), os.Getenv("APPDATA"))

	// 前端用 --parent-pid 传入自己的 PID（老调用方没有该参数则只靠 stdin EOF）。
	for i := 1; i+1 < len(os.Args); i++ {
		if os.Args[i] == "--parent-pid" {
			if n, err := strconv.Atoi(os.Args[i+1]); err == nil && n > 0 {
				go watchParent(uint32(n))
			}
			break
		}
	}

	// 握手：告诉前端后端就绪
	emit(map[string]any{
		"ev":       "ready",
		"backend":  "go",
		"node":     runtime.Version(),
		"versions": supportedVersions(),
		"capabilities": []string{
			"connect", "chat", "command", "tabcomplete", "control", "look",
			"players", "ping", "login", "multisession",
		},
	})
	logf("info", "init", "bridge ready")

	sc := bufio.NewScanner(os.Stdin)
	sc.Buffer(make([]byte, 0, 64*1024), 8*1024*1024)
	for sc.Scan() {
		line := sc.Bytes()
		if len(line) == 0 {
			continue
		}
		var cmd map[string]any
		if err := json.Unmarshal(line, &cmd); err != nil {
			logf("warn", "stdin", "bad json: %s", truncate(string(line), 200))
			continue
		}
		dispatch(cmd)
	}
	logf("info", "init", "stdin closed")
	manager.CloseAll()
	outMu.Lock()
	out.Flush()
	outMu.Unlock()
}

// dispatch 分发一条命令
func dispatch(cmd map[string]any) {
	name, _ := cmd["cmd"].(string)
	session, _ := cmd["session"].(string)
	if session == "" {
		session = "main"
	}
	logf("debug", "cmd", "%s session=%s", name, session)

	switch name {
	case "connect":
		manager.Connect(session, cmd)
	case "chat":
		manager.Chat(session, strOf(cmd["text"]), false)
	case "command":
		manager.Chat(session, strOf(cmd["text"]), true)
	case "tabcomplete":
		manager.TabComplete(session, cmd)
	case "disconnect":
		manager.Disconnect(session)
	case "players":
		manager.PushPlayers(session)
	case "container_click":
		manager.ContainerClick(session, cmd)
	case "container_close":
		manager.ContainerClose(session, cmd)
	case "ping":
		go doPing(cmd)
	case "login":
		go doLogin(cmd)
	case "quit":
		manager.CloseAll()
		emit(map[string]any{"ev": "bye"})
		outMu.Lock()
		out.Flush()
		outMu.Unlock()
		os.Exit(0)
	default:
		emitSession(session, map[string]any{"ev": "error", "message": "未知命令: " + name})
	}
}

// ─────────────────────────── 小工具 ───────────────────────────

func strOf(v any) string {
	if s, ok := v.(string); ok {
		return s
	}
	return ""
}

func numOf(v any, def float64) float64 {
	if f, ok := v.(float64); ok {
		return f
	}
	return def
}

func truncate(s string, n int) string {
	r := []rune(s)
	if len(r) <= n {
		return s
	}
	return string(r[:n]) + "..."
}

func mustCwd() string {
	d, err := os.Getwd()
	if err != nil {
		return "?"
	}
	return d
}
