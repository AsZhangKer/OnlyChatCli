// 假服务器：用来验证「客户端发 772 协议号时，服务端能不能正常解析它的包」。
//
// 目的不是做完整服务端，只是回答一个问题：把 azalea 的 PROTOCOL_VERSION
// 从 774(1.21.11) 改成 772(1.21.8) 之后，客户端发出来的握手和 Login Start
// 包结构，跟真正的 1.21.8 服务端预期是否一致。
//
// 流程：
//  1. 读 Handshake，打印协议号/地址/next_state
//  2. next_state=1 时回一个 Status Response（让 ping 也能过）
//  3. next_state=2 时走 Login：解析 Login Start 并打印，然后回 Login Success
//  4. 之后能读到什么就打印什么，用于观察客户端有没有崩
//
// 用法： go run main.go [端口]   默认 25599
package main

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"os"
)

func readVarInt(r io.Reader) (int32, error) {
	var value int32
	var pos uint
	for {
		var b [1]byte
		if _, err := io.ReadFull(r, b[:]); err != nil {
			return 0, err
		}
		value |= int32(b[0]&0x7F) << pos
		if b[0]&0x80 == 0 {
			break
		}
		pos += 7
		if pos > 35 {
			return 0, fmt.Errorf("varint 过长")
		}
	}
	return value, nil
}

func writeVarInt(w *bytes.Buffer, v int32) {
	uv := uint32(v)
	for {
		b := byte(uv & 0x7F)
		uv >>= 7
		if uv != 0 {
			b |= 0x80
		}
		w.WriteByte(b)
		if uv == 0 {
			break
		}
	}
}

func readString(r io.Reader) (string, error) {
	n, err := readVarInt(r)
	if err != nil {
		return "", err
	}
	if n < 0 || n > 32767*4 {
		return "", fmt.Errorf("字符串长度异常: %d", n)
	}
	buf := make([]byte, n)
	if _, err := io.ReadFull(r, buf); err != nil {
		return "", err
	}
	return string(buf), nil
}

func writeString(w *bytes.Buffer, s string) {
	writeVarInt(w, int32(len(s)))
	w.WriteString(s)
}

// 发一个包：varint(长度) + varint(包ID) + 负载
func sendPacket(c net.Conn, id int32, payload []byte) error {
	var body bytes.Buffer
	writeVarInt(&body, id)
	body.Write(payload)

	var out bytes.Buffer
	writeVarInt(&out, int32(body.Len()))
	out.Write(body.Bytes())
	_, err := c.Write(out.Bytes())
	return err
}

func handle(c net.Conn, n int) {
	defer c.Close()
	tag := fmt.Sprintf("[连接%d %s]", n, c.RemoteAddr())
	r := bufio.NewReader(c)

	// ── 握手 ──
	pktLen, err := readVarInt(r)
	if err != nil {
		fmt.Printf("%s 读握手长度失败: %v\n", tag, err)
		return
	}
	body := make([]byte, pktLen)
	if _, err := io.ReadFull(r, body); err != nil {
		fmt.Printf("%s 读握手内容失败: %v\n", tag, err)
		return
	}
	br := bytes.NewReader(body)
	pid, _ := readVarInt(br)
	proto, _ := readVarInt(br)
	host, _ := readString(br)
	var portBuf [2]byte
	io.ReadFull(br, portBuf[:])
	port := binary.BigEndian.Uint16(portBuf[:])
	next, _ := readVarInt(br)

	fmt.Printf("%s ── 握手 ──\n", tag)
	fmt.Printf("%s   包ID=%d 协议号=%d 目标=%s:%d next_state=%d\n", tag, pid, proto, host, port, next)
	if proto == 772 {
		fmt.Printf("%s   [OK] 协议号是 772（1.21.8），客户端确实在冒充\n", tag)
	} else {
		fmt.Printf("%s   [!!] 协议号是 %d，不是 772\n", tag, proto)
	}

	if next == 1 {
		// ── 状态查询 ──
		if l, err := readVarInt(r); err == nil {
			req := make([]byte, l)
			io.ReadFull(r, req)
			fmt.Printf("%s   收到状态请求（%d 字节）\n", tag, l)
		}
		status := map[string]any{
			"version":     map[string]any{"name": "Fake 1.21.8", "protocol": 772},
			"players":     map[string]any{"max": 100, "online": 0},
			"description": map[string]any{"text": "假端：用于验证 772 冒充"},
		}
		js, _ := json.Marshal(status)
		var pl bytes.Buffer
		writeString(&pl, string(js))
		sendPacket(c, 0x00, pl.Bytes())
		fmt.Printf("%s   <- 已回 Status Response\n", tag)
		// 读 ping，回 pong（原样回传 8 字节）
		if l, err := readVarInt(r); err == nil {
			data := make([]byte, l)
			io.ReadFull(r, data)
			pbr := bytes.NewReader(data)
			if _, err := readVarInt(pbr); err == nil {
				rest := make([]byte, pbr.Len())
				pbr.Read(rest)
				sendPacket(c, 0x01, rest)
				fmt.Printf("%s   <- 已回 Pong\n", tag)
			}
		}
		return
	}

	// ── 登录 ──
	l, err := readVarInt(r)
	if err != nil {
		fmt.Printf("%s 读 Login Start 失败: %v\n", tag, err)
		return
	}
	loginBody := make([]byte, l)
	if _, err := io.ReadFull(r, loginBody); err != nil {
		fmt.Printf("%s 读 Login Start 内容失败: %v\n", tag, err)
		return
	}
	lr := bytes.NewReader(loginBody)
	lpid, _ := readVarInt(lr)
	name, _ := readString(lr)
	fmt.Printf("%s ── Login Start ──\n", tag)
	fmt.Printf("%s   包ID=%d 玩家名=%s 剩余字节=%d\n", tag, lpid, name, lr.Len())
	if lpid == 0x00 {
		fmt.Printf("%s   [OK] Login Start 包结构解析正常\n", tag)
	} else {
		fmt.Printf("%s   [!!] Login Start 包ID 是 %d，预期 0x00\n", tag, lpid)
	}

	// 回 Login Success（0x02: uuid(16字节) + name + properties 数量）
	var payload bytes.Buffer
	payload.Write([]byte{
		0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc, 0x4d, 0xef,
		0x81, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
	})
	writeString(&payload, name)
	writeVarInt(&payload, 0) // properties 数量 0
	if err := sendPacket(c, 0x02, payload.Bytes()); err != nil {
		fmt.Printf("%s   发 Login Success 失败: %v\n", tag, err)
		return
	}
	fmt.Printf("%s   <- 已回 Login Success\n", tag)

	// 继续读，看客户端有没有回 Login Acknowledged，或者直接断开
	for i := 0; i < 6; i++ {
		pl, err := readVarInt(r)
		if err != nil {
			fmt.Printf("%s   客户端断开或读失败: %v\n", tag, err)
			return
		}
		b := make([]byte, pl)
		if _, err := io.ReadFull(r, b); err != nil {
			fmt.Printf("%s   读包失败: %v\n", tag, err)
			return
		}
		pbr := bytes.NewReader(b)
		id, _ := readVarInt(pbr)
		fmt.Printf("%s   <- 收到后续包 长度=%d 包ID=0x%02X 剩余=%d\n", tag, pl, id, pbr.Len())
	}
	fmt.Printf("%s   已收到 6 个后续包，测试结束\n", tag)
}

func main() {
	port := "25599"
	if len(os.Args) > 1 {
		port = os.Args[1]
	}
	ln, err := net.Listen("tcp", ":"+port)
	if err != nil {
		fmt.Printf("监听失败: %v\n", err)
		return
	}
	fmt.Printf("假服务器已启动，监听 :%s（期望协议号 772）\n", port)
	n := 0
	for {
		c, err := ln.Accept()
		if err != nil {
			continue
		}
		n++
		go handle(c, n)
	}
}
