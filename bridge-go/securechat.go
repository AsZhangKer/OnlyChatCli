package main

import (
	"bytes"
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"crypto/x509"
	"encoding/base64"
	"encoding/binary"
	"encoding/pem"
	"errors"
	"strings"
	"time"
)

type chatCertificate struct {
	key                                *rsa.PrivateKey
	public, signature, legacySignature []byte
	expires                            time.Time
}

func fetchChatCertificate(token string) (*chatCertificate, error) {
	var data struct {
		KeyPair                                  struct{ PrivateKey, PublicKey string }
		PublicKeySignature, PublicKeySignatureV2 string
		ExpiresAt                                time.Time
	}
	if err := postJSON("https://api.minecraftservices.com/player/certificates", map[string]string{"Authorization": "Bearer " + token}, nil, &data); err != nil {
		return nil, errors.New("Minecraft 聊天证书请求失败")
	}
	block, _ := pem.Decode([]byte(data.KeyPair.PrivateKey))
	if block == nil {
		return nil, errors.New("聊天私钥格式无效")
	}
	key, err := x509.ParsePKCS1PrivateKey(block.Bytes)
	if err != nil {
		parsed, e := x509.ParsePKCS8PrivateKey(block.Bytes)
		if e != nil {
			return nil, errors.New("聊天私钥格式无效")
		}
		key, _ = parsed.(*rsa.PrivateKey)
	}
	if key == nil || key.Size() != 256 || !data.ExpiresAt.After(time.Now()) {
		return nil, errors.New("聊天证书已过期或密钥无效")
	}
	pub, err := x509.MarshalPKIXPublicKey(&key.PublicKey)
	if err != nil {
		return nil, err
	}
	sig, err := base64.StdEncoding.DecodeString(data.PublicKeySignatureV2)
	if err != nil || len(sig) == 0 {
		return nil, errors.New("聊天证书缺少签名")
	}
	legacy, _ := base64.StdEncoding.DecodeString(data.PublicKeySignature)
	return &chatCertificate{key: key, public: pub, signature: sig, legacySignature: legacy, expires: data.ExpiresAt}, nil
}

type seenChat struct {
	sender    string
	signature []byte
}

type chatSigning struct {
	cert          *chatCertificate
	session       [16]byte
	active        bool
	index         int32
	previous      []byte
	ring          [20][]byte
	next, pending int
	older         []seenChat
}

func (s *chatSigning) track(proto int32, sender string, sig []byte) {
	if len(sig) != 256 {
		return
	}
	if proto >= 761 {
		if bytes.Equal(s.ring[(s.next+19)%20], sig) {
			return
		}
		s.ring[s.next] = sig
		s.next = (s.next + 1) % 20
	} else if proto == 760 && len(uuidBytesOf(sender)) == 16 {
		i := 0
		for _, e := range s.older {
			if e.sender != sender {
				s.older[i] = e
				i++
			}
		}
		s.older = append([]seenChat{{sender, sig}}, s.older[:i]...)
		if len(s.older) > 5 {
			s.older = s.older[:5]
		}
	} else {
		return
	}
	s.pending++
}

func (s *chatSigning) acknowledgements() ([]byte, [][]byte, byte) {
	bits := make([]byte, 3)
	var signatures [][]byte
	checksum := uint32(1)
	for i := 0; i < 20; i++ {
		sig := s.ring[(s.next+i)%20]
		if len(sig) == 0 {
			continue
		}
		bits[i/8] |= 1 << uint(i%8)
		signatures = append(signatures, sig)
		var h uint32 = 1
		for _, b := range sig {
			h = 31*h + uint32(b)
		}
		checksum = 31*checksum + h
	}
	c := byte(checksum)
	if c == 0 {
		c = 1
	}
	return bits, signatures, c
}

func (s *chatSigning) olderParams() []map[string]any {
	out := make([]map[string]any, 0, len(s.older))
	for _, e := range s.older {
		out = append(out, map[string]any{"messageSender": e.sender, "messageSignature": e.signature})
	}
	return out
}

func chatSessionPayload(sender, session []byte, index int32, salt, timestamp int64, text string, seen [][]byte) []byte {
	b := binary.BigEndian.AppendUint32(nil, 1)
	b = append(b, sender...)
	b = append(b, session...)
	b = binary.BigEndian.AppendUint32(b, uint32(index))
	b = binary.BigEndian.AppendUint64(b, uint64(salt))
	b = binary.BigEndian.AppendUint64(b, uint64(timestamp/1000))
	b = binary.BigEndian.AppendUint32(b, uint32(len(text)))
	b = append(b, text...)
	b = binary.BigEndian.AppendUint32(b, uint32(len(seen)))
	for _, sig := range seen {
		b = append(b, sig...)
	}
	return b
}

func (s *chatSigning) sign(proto int32, uuid, text string, ts, salt int64, seen [][]byte) ([]byte, error) {
	sender := uuidBytesOf(uuid)
	if len(sender) != 16 || s.cert == nil || !s.cert.expires.After(time.Now()) {
		return nil, errors.New("聊天证书不可用，请重新连接")
	}
	var body []byte
	switch {
	case proto >= 761:
		body = chatSessionPayload(sender, s.session[:], s.index, salt, ts, text, seen)
	case proto == 760:
		b := binary.BigEndian.AppendUint64(nil, uint64(salt))
		b = binary.BigEndian.AppendUint64(b, uint64(ts/1000))
		b = append(b, text...)
		b = append(b, 70)
		for _, e := range s.older {
			b = append(b, 70)
			b = append(b, uuidBytesOf(e.sender)...)
			b = append(b, e.signature...)
		}
		h := sha256.Sum256(b)
		body = append(body, s.previous...)
		body = append(body, sender...)
		body = append(body, h[:]...)
	default:
		b := binary.BigEndian.AppendUint64(nil, uint64(salt))
		b = append(b, sender...)
		b = binary.BigEndian.AppendUint64(b, uint64(ts/1000))
		q := strings.NewReplacer(`\`, `\\`, `"`, `\"`).Replace(text)
		body = append(b, `{"text":"`+q+`"}`...)
	}
	digest := sha256.Sum256(body)
	sig, err := rsa.SignPKCS1v15(rand.Reader, s.cert.key, crypto.SHA256, digest[:])
	if err == nil {
		s.index++
		s.previous = sig
	}
	return sig, err
}

// Only sign an argument when the advertised tree unambiguously identifies its greedy message value.
// This covers direct literals and preceding single-token arguments (e.g. /msg Steve hello).
func commandMessage(tree map[string]any, cmd string) (name, value string) {
	nodes, _ := tree["nodes"].([]any)
	if len(nodes) == 0 {
		return "", ""
	}
	var matches [][2]string
	var visit func(int, int, int)
	budget := 256
	visit = func(i, pos, depth int) {
		if i < 0 || i >= len(nodes) || depth > 32 || budget <= 0 {
			return
		}
		budget--
		node := asMap(nodes[i])
		flags := asMap(node["flags"])
		extra := asMap(node["extraNodeData"])
		for pos < len(cmd) && cmd[pos] == ' ' {
			pos++
		}
		if pos >= len(cmd) {
			return
		}
		end := pos
		for end < len(cmd) && cmd[end] != ' ' {
			end++
		}
		n := strOf(extra["name"])
		switch toInt64(flags["command_node_type"]) {
		case 1:
			if cmd[pos:end] != n {
				return
			}
			pos = end
		case 2:
			switch strOf(extra["parser"]) {
			case "minecraft:message":
				if n != "" {
					matches = append(matches, [2]string{n, cmd[pos:]})
				}
				return
			case "minecraft:entity", "minecraft:game_profile", "brigadier:string", "minecraft:word", "brigadier:integer", "minecraft:resource_location":
				if strings.ContainsAny(cmd[pos:end], "\"'[]{}") {
					return
				}
				pos = end
			default:
				return
			}
		}
		children, _ := node["children"].([]any)
		for _, j := range children {
			visit(int(toInt64(j)), pos, depth+1)
		}
	}
	visit(int(toInt64(tree["rootIndex"])), 0, 0)
	if budget <= 0 || len(matches) == 0 {
		return "", ""
	}
	for _, m := range matches[1:] {
		if m != matches[0] {
			return "", ""
		}
	}
	return matches[0][0], matches[0][1]
}

func chatSalt() int64 {
	var b [8]byte
	_, _ = rand.Read(b[:])
	return int64(binary.BigEndian.Uint64(b[:]))
}

func signChatBytes(key *rsa.PrivateKey, data []byte) ([]byte, error) {
	digest := sha256.Sum256(data)
	return rsa.SignPKCS1v15(rand.Reader, key, crypto.SHA256, digest[:])
}
