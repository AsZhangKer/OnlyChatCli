// ProtoDef 运行时：按 minecraft-data 的 protocol.json 编解码任意版本的数据包。
//
// 设计目标：一个 Go 版本覆盖 1.17 ~ 26.1（数据来自 PrismarineJS/minecraft-data），
// 不必再为每个 MC 版本手写包号表和字段布局。protocol.json 里的类型是 ProtoDef
// 描述语言（container / switch / array / option / mapper / bitflags / bitfield /
// pstring / buffer + 几个原生类型），这里实现它们的解释器。
//
// 只做「聊天客户端」用得上的包：其它包不解析，按帧长度跳过。
package main

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math"
	"strconv"
	"strings"
)

// pdPacket 一个数据包在协议定义里的条目：名字、包号、参数类型（通常是 "packet_xxx"）。
type pdPacket struct {
	Name   string
	ID     int32
	Params any
}

type pdPhase struct {
	types  map[string]any
	byID   map[int32]*pdPacket
	byName map[string]*pdPacket
}

// ProtoDef 一个 MC 版本的协议定义。
type ProtoDef struct {
	Version  string
	Protocol int32
	Data     string // mcgen/data 与 mcgen/items 共用的数据名
	types    map[string]any
	phases   map[string]map[string]*pdPhase // phase -> toClient/toServer -> 定义
}

func asMap(v any) map[string]any {
	if m, ok := v.(map[string]any); ok {
		return m
	}
	return nil
}

// parsePID 解析 protocol.json 里 mapper 的键（"0x00" 或 "12" 两种写法都有）。
func parsePID(s string) (int64, error) {
	if strings.HasPrefix(s, "0x") || strings.HasPrefix(s, "0X") {
		return strconv.ParseInt(s[2:], 16, 64)
	}
	return strconv.ParseInt(s, 10, 64)
}

func parseProtoDef(version string, protocol int32, raw []byte) (*ProtoDef, error) {
	var doc map[string]any
	if err := json.Unmarshal(raw, &doc); err != nil {
		return nil, fmt.Errorf("parse protocol.json (%s): %w", version, err)
	}
	pd := &ProtoDef{
		Version:  version,
		Protocol: protocol,
		types:    asMap(doc["types"]),
		phases:   map[string]map[string]*pdPhase{},
	}
	if pd.types == nil {
		return nil, fmt.Errorf("protocol.json (%s): no top-level types", version)
	}
	for _, phase := range []string{"handshaking", "status", "login", "configuration", "play"} {
		phRaw, ok := doc[phase]
		if !ok {
			continue
		}
		phMap := asMap(phRaw)
		pd.phases[phase] = map[string]*pdPhase{}
		for _, dir := range []string{"toClient", "toServer"} {
			d := asMap(phMap[dir])
			if d == nil {
				continue
			}
			ts := asMap(d["types"])
			if ts == nil {
				continue
			}
			pp := &pdPhase{types: ts, byID: map[int32]*pdPacket{}, byName: map[string]*pdPacket{}}
			if err := pp.parsePacketTable(); err != nil {
				return nil, fmt.Errorf("%s %s.%s: %w", version, phase, dir, err)
			}
			pd.phases[phase][dir] = pp
		}
	}
	return pd, nil
}

func (pp *pdPhase) parsePacketTable() error {
	pktDef, ok := pp.types["packet"]
	if !ok {
		return nil
	}
	arr, ok := pktDef.([]any)
	if !ok || len(arr) < 2 {
		return errors.New("bad packet definition")
	}
	fields, ok := arr[1].([]any)
	if !ok || len(fields) < 2 {
		return errors.New("bad packet fields")
	}
	nameField := asMap(fields[0])
	paramsField := asMap(fields[1])
	nameType, ok := nameField["type"].([]any)
	if !ok || len(nameType) < 2 {
		return errors.New("bad packet name field")
	}
	mapperSpec := asMap(nameType[1])
	mappings := asMap(mapperSpec["mappings"])
	paramsType, ok := paramsField["type"].([]any)
	if !ok || len(paramsType) < 2 {
		return errors.New("bad packet params field")
	}
	swSpec := asMap(paramsType[1])
	fmap := asMap(swSpec["fields"])
	for k, v := range mappings {
		id, err := parsePID(k)
		if err != nil {
			continue
		}
		name, _ := v.(string)
		p := &pdPacket{Name: name, ID: int32(id), Params: fmap[name]}
		pp.byID[p.ID] = p
		pp.byName[name] = p
	}
	return nil
}

// phaseDir 取某阶段的包表；没有该阶段（比如 1.17 没有 configuration）返回 nil。
func (pd *ProtoDef) phaseDir(phase, dir string) *pdPhase {
	if m, ok := pd.phases[phase]; ok {
		return m[dir]
	}
	return nil
}

func (pd *ProtoDef) HasPhase(phase string) bool {
	_, ok := pd.phases[phase]
	return ok
}

func (pd *ProtoDef) PacketID(phase, dir, name string) (int32, bool) {
	pp := pd.phaseDir(phase, dir)
	if pp == nil {
		return 0, false
	}
	p, ok := pp.byName[name]
	if !ok {
		return 0, false
	}
	return p.ID, true
}

func (pd *ProtoDef) PacketName(phase, dir string, id int32) (string, bool) {
	pp := pd.phaseDir(phase, dir)
	if pp == nil {
		return "", false
	}
	p, ok := pp.byID[id]
	if !ok {
		return "", false
	}
	return p.Name, true
}

func (pd *ProtoDef) HasPacket(phase, dir, name string) bool {
	pp := pd.phaseDir(phase, dir)
	if pp == nil {
		return false
	}
	_, ok := pp.byName[name]
	return ok
}

func (pd *ProtoDef) lookupType(name string, pp *pdPhase) (any, bool) {
	if pp != nil {
		if t, ok := pp.types[name]; ok {
			return t, true
		}
	}
	if t, ok := pd.types[name]; ok {
		return t, true
	}
	return nil, false
}

// ─────────────────────────── 解码 ───────────────────────────

type pdReader struct {
	b   []byte
	off int
}

func newPDReader(b []byte) *pdReader { return &pdReader{b: b} }

func (r *pdReader) rem() int { return len(r.b) - r.off }

func (r *pdReader) bytes(n int) ([]byte, error) {
	if n < 0 || n > r.rem() {
		return nil, io.ErrUnexpectedEOF
	}
	out := r.b[r.off : r.off+n]
	r.off += n
	return out, nil
}

func (r *pdReader) u8() (uint8, error) {
	b, err := r.bytes(1)
	if err != nil {
		return 0, err
	}
	return b[0], nil
}

func (r *pdReader) varint32() (int32, error) {
	var v uint32
	for i := 0; i < 5; i++ {
		b, err := r.u8()
		if err != nil {
			return 0, err
		}
		v |= uint32(b&0x7F) << (7 * uint(i))
		if b&0x80 == 0 {
			return int32(v), nil
		}
	}
	return 0, errors.New("varint too long")
}

func (r *pdReader) varint64() (int64, error) {
	var v uint64
	for i := 0; i < 10; i++ {
		b, err := r.u8()
		if err != nil {
			return 0, err
		}
		v |= uint64(b&0x7F) << (7 * uint(i))
		if b&0x80 == 0 {
			return int64(v), nil
		}
	}
	return 0, errors.New("varlong too long")
}

// pdScope 容器作用域链：switch 的 compareTo 路径（含 ".."）从这里查值。
type pdScope struct {
	parent *pdScope
	vals   map[string]any
}

func (s *pdScope) lookup(path string) (any, bool) {
	if s == nil || path == "" {
		return nil, false
	}
	segs := strings.Split(path, "/")
	cur := s
	i := 0
	for i < len(segs) && segs[i] == ".." {
		if cur == nil {
			return nil, false
		}
		cur = cur.parent
		i++
	}
	if cur == nil || i >= len(segs) {
		return nil, false
	}
	v, ok := cur.vals[segs[i]]
	if !ok {
		for p := cur.parent; p != nil && !ok; p = p.parent {
			v, ok = p.vals[segs[i]]
		}
	}
	if !ok {
		return nil, false
	}
	i++
	for ; i < len(segs); i++ {
		m, ok2 := v.(map[string]any)
		if !ok2 {
			return nil, false
		}
		v, ok2 = m[segs[i]]
		if !ok2 {
			return nil, false
		}
	}
	return v, true
}

func toInt64(v any) int64 {
	switch x := v.(type) {
	case int8:
		return int64(x)
	case int16:
		return int64(x)
	case int32:
		return int64(x)
	case int64:
		return x
	case int:
		return int64(x)
	case uint8:
		return int64(x)
	case uint16:
		return int64(x)
	case uint32:
		return int64(x)
	case uint64:
		return int64(x)
	case float32:
		return int64(x)
	case float64:
		return int64(x)
	}
	return 0
}

func switchKey(v any) string {
	switch x := v.(type) {
	case nil:
		return ""
	case bool:
		if x {
			return "true"
		}
		return "false"
	case string:
		return x
	case float64:
		if x == math.Trunc(x) {
			return strconv.FormatInt(int64(x), 10)
		}
		return strconv.FormatFloat(x, 'g', -1, 64)
	default:
		return strconv.FormatInt(toInt64(v), 10)
	}
}

var nativeNames = map[string]bool{
	"varint": true, "varlong": true, "u8": true, "u16": true, "u32": true, "u64": true,
	"i8": true, "i16": true, "i32": true, "i64": true, "f32": true, "f64": true,
	"bool": true, "UUID": true, "restBuffer": true, "void": true,
	"nbt": true, "optionalNbt": true, "anonymousNbt": true, "anonOptionalNbt": true,
}

// DecodePacket 按包号解码一个数据包。未知包返回 ok=false。
func (pd *ProtoDef) DecodeParams(phase, dir string, name string, payload []byte) (map[string]any, error) {
	pp := pd.phaseDir(phase, dir)
	if pp == nil {
		return nil, fmt.Errorf("no phase %s.%s", phase, dir)
	}
	p, ok := pp.byName[name]
	if !ok {
		return nil, fmt.Errorf("unknown packet %s.%s.%s", phase, dir, name)
	}
	if p.Params == nil {
		return map[string]any{}, nil
	}
	r := newPDReader(payload)
	root := &pdScope{vals: map[string]any{}}
	v, err := pd.decodeValue(p.Params, r, root, pp)
	if err != nil {
		return nil, err
	}
	m, _ := v.(map[string]any)
	if m == nil {
		m = map[string]any{}
	}
	return m, nil
}

func (pd *ProtoDef) decodeValue(t any, r *pdReader, scope *pdScope, pp *pdPhase) (any, error) {
	switch tt := t.(type) {
	case string:
		def, ok := pd.lookupType(tt, pp)
		if !ok {
			if nativeNames[tt] {
				return pd.decodeNative(tt, r, scope, pp)
			}
			return nil, fmt.Errorf("unknown type %q", tt)
		}
		if s, ok := def.(string); ok {
			if s == "native" {
				return pd.decodeNative(tt, r, scope, pp)
			}
			return pd.decodeValue(def, r, scope, pp)
		}
		return pd.decodeValue(def, r, scope, pp)
	case []any:
		if len(tt) < 2 {
			return nil, errors.New("empty type")
		}
		head, _ := tt[0].(string)
		switch head {
		case "container":
			return pd.decodeContainer(tt, r, scope, pp)
		case "array":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad array spec")
			}
			count := 0
			if ct, ok := spec["countType"]; ok {
				cv, err := pd.decodeValue(ct, r, scope, pp)
				if err != nil {
					return nil, err
				}
				count = int(toInt64(cv))
			} else if c, ok := spec["count"]; ok {
				// count 可以是字面量，也可以是容器里前面字段的名字（1.20.5+ 的
				// Slot: addedComponentCount / removedComponentCount）。
				if name, ok := c.(string); ok {
					if v, found := scope.lookup(name); found {
						count = int(toInt64(v))
					}
				} else {
					count = int(toInt64(c))
				}
			}
			if count < 0 || count > 1<<16 {
				return nil, fmt.Errorf("bad array count %d", count)
			}
			out := make([]any, 0, count)
			for i := 0; i < count; i++ {
				v, err := pd.decodeValue(spec["type"], r, scope, pp)
				if err != nil {
					return nil, err
				}
				out = append(out, v)
			}
			return out, nil
		case "switch":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad switch spec")
			}
			cmp, _ := spec["compareTo"].(string)
			key := ""
			if cmp != "" && cmp != "$compareTo" {
				if v, ok := scope.lookup(cmp); ok {
					key = switchKey(v)
				}
			}
			var branch any = "void"
			if f := asMap(spec["fields"]); f != nil {
				if b, ok := f[key]; ok {
					branch = b
				} else if d, ok := spec["default"]; ok {
					branch = d
				}
			} else if d, ok := spec["default"]; ok {
				branch = d
			}
			if s, ok := branch.(string); ok && s == "void" {
				return nil, nil
			}
			return pd.decodeValue(branch, r, scope, pp)
		case "option":
			b, err := r.u8()
			if err != nil {
				return nil, err
			}
			if b == 0 {
				return nil, nil
			}
			return pd.decodeValue(tt[1], r, scope, pp)
		case "mapper":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad mapper spec")
			}
			raw, err := pd.decodeValue(spec["type"], r, scope, pp)
			if err != nil {
				return nil, err
			}
			n := toInt64(raw)
			for k, v := range asMap(spec["mappings"]) {
				if id, err := parsePID(k); err == nil && id == n {
					return v, nil
				}
			}
			return raw, nil
		case "bitflags":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad bitflags spec")
			}
			raw, err := pd.decodeValue(spec["type"], r, scope, pp)
			if err != nil {
				return nil, err
			}
			n := toInt64(raw)
			out := map[string]any{"_value": n}
			if arr, ok := spec["flags"].([]any); ok {
				for i, f := range arr {
					if name, ok := f.(string); ok {
						out[name] = (n>>uint(i))&1 != 0
					}
				}
			}
			return out, nil
		case "bitfield":
			var specs []map[string]any
			total := 0
			if arr, ok := tt[1].([]any); ok {
				for _, s := range arr {
					sm := asMap(s)
					if sm == nil {
						continue
					}
					specs = append(specs, sm)
					total += int(toInt64(sm["size"]))
				}
			}
			nbytes := (total + 7) / 8
			raw, err := r.bytes(nbytes)
			if err != nil {
				return nil, err
			}
			var u uint64
			for _, bb := range raw {
				u = (u << 8) | uint64(bb)
			}
			out := map[string]any{}
			shift := total
			for _, sm := range specs {
				size := int(toInt64(sm["size"]))
				shift -= size
				if size <= 0 || size > 64 {
					continue
				}
				var mask uint64
				if size == 64 {
					mask = ^uint64(0)
				} else {
					mask = (uint64(1) << uint(size)) - 1
				}
				val := (u >> uint(shift)) & mask
				signed, _ := sm["signed"].(bool)
				name, _ := sm["name"].(string)
				if signed && val&(uint64(1)<<uint(size-1)) != 0 && size < 64 {
					out[name] = int64(val) - (int64(1) << uint(size))
				} else {
					out[name] = int64(val)
				}
			}
			return out, nil
		case "pstring":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad pstring spec")
			}
			cv, err := pd.decodeValue(spec["countType"], r, scope, pp)
			if err != nil {
				return nil, err
			}
			n := int(toInt64(cv))
			bs, err := r.bytes(n)
			if err != nil {
				return nil, err
			}
			return string(bs), nil
		case "buffer":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad buffer spec")
			}
			n := 0
			if c, ok := spec["count"]; ok {
				if name, ok := c.(string); ok {
					if v, found := scope.lookup(name); found {
						n = int(toInt64(v))
					}
				} else {
					n = int(toInt64(c))
				}
			} else if ct, ok := spec["countType"]; ok {
				cv, err := pd.decodeValue(ct, r, scope, pp)
				if err != nil {
					return nil, err
				}
				n = int(toInt64(cv))
			}
			bs, err := r.bytes(n)
			if err != nil {
				return nil, err
			}
			out := make([]byte, len(bs))
			copy(out, bs)
			return out, nil
		case "void":
			return nil, nil
		case "registryEntryHolder":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad registryEntryHolder spec")
			}
			n, err := r.varint32()
			if err != nil {
				return nil, err
			}
			baseName, _ := spec["baseName"].(string)
			ow := asMap(spec["otherwise"])
			if n != 0 {
				return map[string]any{baseName: int32(n - 1)}, nil
			}
			if ow == nil {
				return nil, nil
			}
			v, err := pd.decodeValue(ow["type"], r, scope, pp)
			if err != nil {
				return nil, err
			}
			name, _ := ow["name"].(string)
			return map[string]any{name: v}, nil
		case "registryEntryHolderSet":
			spec := asMap(tt[1])
			if spec == nil {
				return nil, errors.New("bad registryEntryHolderSet spec")
			}
			n, err := r.varint32()
			if err != nil {
				return nil, err
			}
			base := asMap(spec["base"])
			ow := asMap(spec["otherwise"])
			if n == 0 {
				if base == nil {
					return nil, nil
				}
				v, err := pd.decodeValue(base["type"], r, scope, pp)
				if err != nil {
					return nil, err
				}
				name, _ := base["name"].(string)
				return map[string]any{name: v}, nil
			}
			if n < 1 || n > 1<<16 {
				return nil, errors.New("invalid registry set count")
			}
			out := make([]any, 0, n-1)
			for i := int32(0); i < n-1; i++ {
				v, err := pd.decodeValue(ow["type"], r, scope, pp)
				if err != nil {
					return nil, err
				}
				out = append(out, v)
			}
			name, _ := ow["name"].(string)
			return map[string]any{name: out}, nil
		default:
			// 少见/不支持的组合类型（particleData 等）：不解析的包不会走到这
			return nil, fmt.Errorf("unsupported type form %q", head)
		}
	case nil:
		return nil, nil
	default:
		return nil, fmt.Errorf("bad type def %T", t)
	}
}

func (pd *ProtoDef) decodeContainer(tt []any, r *pdReader, parent *pdScope, pp *pdPhase) (any, error) {
	fields, _ := tt[1].([]any)
	sc := &pdScope{parent: parent, vals: map[string]any{}}
	res := map[string]any{}
	for _, f := range fields {
		fm := asMap(f)
		if fm == nil {
			// 字符串形式的内联类型
			v, err := pd.decodeValue(f, r, sc, pp)
			if err != nil {
				return nil, err
			}
			_ = v
			continue
		}
		v, err := pd.decodeValue(fm["type"], r, sc, pp)
		if err != nil {
			return nil, err
		}
		if anon, _ := fm["anon"].(bool); anon {
			if m, ok := v.(map[string]any); ok {
				for k, vv := range m {
					res[k] = vv
					sc.vals[k] = vv
				}
			}
			continue
		}
		name, _ := fm["name"].(string)
		res[name] = v
		sc.vals[name] = v
	}
	return res, nil
}

func (pd *ProtoDef) decodeNative(name string, r *pdReader, scope *pdScope, pp *pdPhase) (any, error) {
	switch name {
	case "varint":
		return r.varint32()
	case "varlong":
		return r.varint64()
	case "u8":
		b, err := r.u8()
		return b, err
	case "u16":
		bs, err := r.bytes(2)
		if err != nil {
			return nil, err
		}
		return binary.BigEndian.Uint16(bs), nil
	case "u32":
		bs, err := r.bytes(4)
		if err != nil {
			return nil, err
		}
		return binary.BigEndian.Uint32(bs), nil
	case "u64":
		bs, err := r.bytes(8)
		if err != nil {
			return nil, err
		}
		return binary.BigEndian.Uint64(bs), nil
	case "i8":
		b, err := r.u8()
		return int8(b), err
	case "i16":
		bs, err := r.bytes(2)
		if err != nil {
			return nil, err
		}
		return int16(binary.BigEndian.Uint16(bs)), nil
	case "i32":
		bs, err := r.bytes(4)
		if err != nil {
			return nil, err
		}
		return int32(binary.BigEndian.Uint32(bs)), nil
	case "i64":
		bs, err := r.bytes(8)
		if err != nil {
			return nil, err
		}
		return int64(binary.BigEndian.Uint64(bs)), nil
	case "f32":
		bs, err := r.bytes(4)
		if err != nil {
			return nil, err
		}
		return math.Float32frombits(binary.BigEndian.Uint32(bs)), nil
	case "f64":
		bs, err := r.bytes(8)
		if err != nil {
			return nil, err
		}
		return math.Float64frombits(binary.BigEndian.Uint64(bs)), nil
	case "bool":
		b, err := r.u8()
		return b != 0, err
	case "UUID":
		bs, err := r.bytes(16)
		if err != nil {
			return nil, err
		}
		return formatUUID(bs), nil
	case "restBuffer":
		bs, err := r.bytes(r.rem())
		if err != nil {
			return nil, err
		}
		out := make([]byte, len(bs))
		copy(out, bs)
		return out, nil
	case "nbt":
		return pdReadNBT(r, true)
	case "optionalNbt":
		return pdReadOptNBT(r, true)
	case "anonymousNbt":
		return pdReadNBT(r, false)
	case "anonOptionalNbt":
		return pdReadOptNBT(r, false)
	case "void":
		return nil, nil
	}
	return nil, fmt.Errorf("unsupported native %q", name)
}

func formatUUID(b []byte) string {
	if len(b) != 16 {
		return hex.EncodeToString(b)
	}
	h := hex.EncodeToString(b)
	return h[0:8] + "-" + h[8:12] + "-" + h[12:16] + "-" + h[16:20] + "-" + h[20:32]
}

// ─────────────────────────── 编码 ───────────────────────────

type pdWriter struct {
	buf bytes.Buffer
}

func (w *pdWriter) u8(b byte) { w.buf.WriteByte(b) }

func (w *pdWriter) varint32(v int32) {
	u := uint32(v)
	for {
		b := byte(u & 0x7F)
		u >>= 7
		if u != 0 {
			b |= 0x80
		}
		w.buf.WriteByte(b)
		if u == 0 {
			break
		}
	}
}

func (w *pdWriter) varint64(v int64) {
	u := uint64(v)
	for {
		b := byte(u & 0x7F)
		u >>= 7
		if u != 0 {
			b |= 0x80
		}
		w.buf.WriteByte(b)
		if u == 0 {
			break
		}
	}
}

// EncodePacket 编码一个数据包：返回包号与 payload（不含包号）。
func (pd *ProtoDef) EncodeParams(phase, dir, name string, params map[string]any) ([]byte, error) {
	pp := pd.phaseDir(phase, dir)
	if pp == nil {
		return nil, fmt.Errorf("no phase %s.%s", phase, dir)
	}
	p, ok := pp.byName[name]
	if !ok {
		return nil, fmt.Errorf("unknown packet %s.%s.%s", phase, dir, name)
	}
	w := &pdWriter{}
	if p.Params != nil {
		root := &pdScope{vals: map[string]any{}}
		if params != nil {
			for k, v := range params {
				root.vals[k] = v
			}
		}
		if err := pd.encodeValue(p.Params, params, w, root, pp); err != nil {
			return nil, fmt.Errorf("encode %s.%s.%s: %w", phase, dir, name, err)
		}
	}
	return w.buf.Bytes(), nil
}

func (pd *ProtoDef) encodeValue(t any, val any, w *pdWriter, scope *pdScope, pp *pdPhase) error {
	// 解析命名类型（含別名、native）
	for {
		s, ok := t.(string)
		if !ok {
			break
		}
		if nativeNames[s] {
			return pd.encodeNative(s, val, w, scope, pp)
		}
		def, ok := pd.lookupType(s, pp)
		if !ok {
			return fmt.Errorf("unknown type %q", s)
		}
		if ds, ok := def.(string); ok && ds == "native" {
			return pd.encodeNative(s, val, w, scope, pp)
		}
		t = def
	}
	tt, ok := t.([]any)
	if !ok || len(tt) == 0 {
		return fmt.Errorf("bad type def %T", t)
	}
	head, _ := tt[0].(string)
	switch head {
	case "container":
		return pd.encodeContainer(tt, val, w, scope, pp)
	case "array":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad array spec")
		}
		arr := toAnySlice(val)
		if ct, ok := spec["countType"]; ok {
			if err := pd.encodeValue(ct, int32(len(arr)), w, scope, pp); err != nil {
				return err
			}
		}
		for _, item := range arr {
			if err := pd.encodeValue(spec["type"], item, w, scope, pp); err != nil {
				return err
			}
		}
		return nil
	case "switch":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad switch spec")
		}
		cmp, _ := spec["compareTo"].(string)
		key := ""
		if cmp != "" && cmp != "$compareTo" {
			if v, ok := scope.lookup(cmp); ok {
				key = switchKey(v)
			}
		}
		var branch any = "void"
		if f := asMap(spec["fields"]); f != nil {
			if b, ok := f[key]; ok {
				branch = b
			} else if d, ok := spec["default"]; ok {
				branch = d
			}
		} else if d, ok := spec["default"]; ok {
			branch = d
		}
		if s, ok := branch.(string); ok && s == "void" {
			return nil
		}
		return pd.encodeValue(branch, val, w, scope, pp)
	case "option":
		if val == nil {
			w.u8(0)
			return nil
		}
		w.u8(1)
		return pd.encodeValue(tt[1], val, w, scope, pp)
	case "mapper":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad mapper spec")
		}
		mappings := asMap(spec["mappings"])
		if want, ok := val.(string); ok {
			for k, v := range mappings {
				if s, ok := v.(string); ok && s == want {
					id, err := parsePID(k)
					if err != nil {
						continue
					}
					return pd.encodeValue(spec["type"], id, w, scope, pp)
				}
			}
			return fmt.Errorf("mapper: no mapping for %q", want)
		}
		// 也接受直接给数值（例如 particleStatus: 0）
		if val == nil {
			val = int64(0)
		}
		return pd.encodeValue(spec["type"], val, w, scope, pp)
	case "bitflags":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad bitflags spec")
		}
		var n int64
		switch x := val.(type) {
		case nil:
			n = 0
		case map[string]any:
			if v, ok := x["_value"]; ok {
				n = toInt64(v)
			} else if arr, ok := spec["flags"].([]any); ok {
				for i, f := range arr {
					if name, ok := f.(string); ok {
						if b, ok := x[name].(bool); ok && b {
							n |= int64(1) << uint(i)
						}
					}
				}
			}
		default:
			n = toInt64(val)
		}
		return pd.encodeValue(spec["type"], n, w, scope, pp)
	case "bitfield":
		var specs []map[string]any
		total := 0
		if arr, ok := tt[1].([]any); ok {
			for _, s := range arr {
				sm := asMap(s)
				if sm == nil {
					continue
				}
				specs = append(specs, sm)
				total += int(toInt64(sm["size"]))
			}
		}
		var u uint64
		if m, ok := val.(map[string]any); ok {
			shift := total
			for _, sm := range specs {
				size := int(toInt64(sm["size"]))
				shift -= size
				if size <= 0 || size > 64 {
					continue
				}
				name, _ := sm["name"].(string)
				fv := uint64(toInt64(m[name]))
				mask := uint64(1)<<uint(size) - 1
				u |= (fv & mask) << uint(shift)
			}
		}
		nbytes := (total + 7) / 8
		out := make([]byte, nbytes)
		for i := nbytes - 1; i >= 0; i-- {
			out[i] = byte(u)
			u >>= 8
		}
		w.buf.Write(out)
		return nil
	case "pstring":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad pstring spec")
		}
		s, _ := val.(string)
		if err := pd.encodeValue(spec["countType"], int32(len(s)), w, scope, pp); err != nil {
			return err
		}
		w.buf.WriteString(s)
		return nil
	case "buffer":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad buffer spec")
		}
		bs := toBytes(val)
		if c, ok := spec["count"]; ok {
			n := int(toInt64(c))
			if len(bs) >= n {
				w.buf.Write(bs[:n])
			} else {
				w.buf.Write(bs)
				w.buf.Write(make([]byte, n-len(bs)))
			}
			return nil
		}
		if ct, ok := spec["countType"]; ok {
			if err := pd.encodeValue(ct, int32(len(bs)), w, scope, pp); err != nil {
				return err
			}
		}
		w.buf.Write(bs)
		return nil
	case "void":
		return nil
	case "registryEntryHolder":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad registryEntryHolder spec")
		}
		m, _ := val.(map[string]any)
		baseName, _ := spec["baseName"].(string)
		ow := asMap(spec["otherwise"])
		if m != nil {
			if bv, ok := m[baseName]; ok && bv != nil {
				return pd.encodeValue("varint", int64(toInt64(bv))+1, w, scope, pp)
			}
			if ow != nil {
				if name, _ := ow["name"].(string); name != "" {
					if ov, ok := m[name]; ok && ov != nil {
						if err := pd.encodeValue("varint", int64(0), w, scope, pp); err != nil {
							return err
						}
						return pd.encodeValue(ow["type"], ov, w, scope, pp)
					}
				}
			}
		}
		// 都没给：编码成编号 0（默认条目）
		return pd.encodeValue("varint", int64(1), w, scope, pp)
	case "registryEntryHolderSet":
		spec := asMap(tt[1])
		if spec == nil {
			return errors.New("bad registryEntryHolderSet spec")
		}
		m, _ := val.(map[string]any)
		base := asMap(spec["base"])
		ow := asMap(spec["otherwise"])
		if m != nil && base != nil {
			if name, _ := base["name"].(string); name != "" {
				if bv, ok := m[name]; ok && bv != nil {
					if err := pd.encodeValue("varint", int64(0), w, scope, pp); err != nil {
						return err
					}
					return pd.encodeValue(base["type"], bv, w, scope, pp)
				}
			}
			if ow != nil {
				if name, _ := ow["name"].(string); name != "" {
					if ov, ok := m[name]; ok && ov != nil {
						arr := toAnySlice(ov)
						if err := pd.encodeValue("varint", int64(len(arr)+1), w, scope, pp); err != nil {
							return err
						}
						for _, it := range arr {
							if err := pd.encodeValue(ow["type"], it, w, scope, pp); err != nil {
								return err
							}
						}
						return nil
					}
				}
			}
		}
		return pd.encodeValue("varint", int64(1), w, scope, pp)
	default:
		return fmt.Errorf("unsupported type form %q", head)
	}
}

func (pd *ProtoDef) encodeContainer(tt []any, val any, w *pdWriter, parent *pdScope, pp *pdPhase) error {
	fields, _ := tt[1].([]any)
	var m map[string]any
	if val != nil {
		m, _ = val.(map[string]any)
	}
	if m == nil {
		m = map[string]any{}
	}
	sc := &pdScope{parent: parent, vals: map[string]any{}}
	// 先把所有字段放进作用域，switch 的 compareTo 可以引用后面才编码的字段
	for _, f := range fields {
		fm := asMap(f)
		if fm == nil {
			continue
		}
		if anon, _ := fm["anon"].(bool); anon {
			continue
		}
		if name, ok := fm["name"].(string); ok {
			sc.vals[name] = m[name]
		}
	}
	for _, f := range fields {
		fm := asMap(f)
		if fm == nil {
			if err := pd.encodeValue(f, m, w, sc, pp); err != nil {
				return err
			}
			continue
		}
		if anon, _ := fm["anon"].(bool); anon {
			if err := pd.encodeValue(fm["type"], m, w, sc, pp); err != nil {
				return err
			}
			continue
		}
		name, _ := fm["name"].(string)
		if err := pd.encodeValue(fm["type"], m[name], w, sc, pp); err != nil {
			return err
		}
	}
	return nil
}

func (pd *ProtoDef) encodeNative(name string, val any, w *pdWriter, scope *pdScope, pp *pdPhase) error {
	switch name {
	case "varint":
		w.varint32(int32(toInt64(val)))
	case "varlong":
		w.varint64(toInt64(val))
	case "u8":
		w.u8(byte(toInt64(val)))
	case "u16":
		var b [2]byte
		binary.BigEndian.PutUint16(b[:], uint16(toInt64(val)))
		w.buf.Write(b[:])
	case "u32":
		var b [4]byte
		binary.BigEndian.PutUint32(b[:], uint32(toInt64(val)))
		w.buf.Write(b[:])
	case "u64":
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], uint64(toInt64(val)))
		w.buf.Write(b[:])
	case "i8":
		w.u8(byte(int8(toInt64(val))))
	case "i16":
		var b [2]byte
		binary.BigEndian.PutUint16(b[:], uint16(int16(toInt64(val))))
		w.buf.Write(b[:])
	case "i32":
		var b [4]byte
		binary.BigEndian.PutUint32(b[:], uint32(int32(toInt64(val))))
		w.buf.Write(b[:])
	case "i64":
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], uint64(toInt64(val)))
		w.buf.Write(b[:])
	case "f32":
		f, _ := toFloat64(val)
		var b [4]byte
		binary.BigEndian.PutUint32(b[:], math.Float32bits(float32(f)))
		w.buf.Write(b[:])
	case "f64":
		f, _ := toFloat64(val)
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], math.Float64bits(f))
		w.buf.Write(b[:])
	case "bool":
		b, _ := val.(bool)
		if b {
			w.u8(1)
		} else {
			w.u8(0)
		}
	case "UUID":
		bs := uuidBytesOf(val)
		if len(bs) != 16 {
			return fmt.Errorf("bad UUID value %v", val)
		}
		w.buf.Write(bs)
	case "restBuffer":
		w.buf.Write(toBytes(val))
	case "nbt":
		return pdWriteNBT(w, val, true, false)
	case "optionalNbt":
		if val == nil {
			w.u8(0)
			return nil
		}
		return pdWriteNBT(w, val, true, true)
	case "anonymousNbt":
		return pdWriteNBT(w, val, false, false)
	case "anonOptionalNbt":
		if val == nil {
			w.u8(0)
			return nil
		}
		return pdWriteNBT(w, val, false, true)
	case "void":
		return nil
	default:
		return fmt.Errorf("unsupported native %q", name)
	}
	return nil
}

func toAnySlice(v any) []any {
	switch x := v.(type) {
	case nil:
		return nil
	case []any:
		return x
	case []string:
		out := make([]any, len(x))
		for i, s := range x {
			out[i] = s
		}
		return out
	case []byte:
		out := make([]any, len(x))
		for i, b := range x {
			out[i] = b
		}
		return out
	case []map[string]any:
		out := make([]any, len(x))
		for i, m := range x {
			out[i] = m
		}
		return out
	}
	return nil
}

func toBytes(v any) []byte {
	switch x := v.(type) {
	case nil:
		return nil
	case []byte:
		return x
	case string:
		return []byte(x)
	}
	return nil
}

func toFloat64(v any) (float64, bool) {
	switch x := v.(type) {
	case float64:
		return x, true
	case float32:
		return float64(x), true
	case int8:
		return float64(x), true
	case int16:
		return float64(x), true
	case int32:
		return float64(x), true
	case int64:
		return float64(x), true
	case int:
		return float64(x), true
	case uint8:
		return float64(x), true
	case uint16:
		return float64(x), true
	case uint32:
		return float64(x), true
	case uint64:
		return float64(x), true
	}
	return 0, false
}

func uuidBytesOf(v any) []byte {
	switch x := v.(type) {
	case []byte:
		if len(x) == 16 {
			return x
		}
	case string:
		s := strings.ReplaceAll(x, "-", "")
		if len(s) == 32 {
			if b, err := hex.DecodeString(s); err == nil && len(b) == 16 {
				return b
			}
		}
	}
	return nil
}

// ─────────────────────────── NBT（最小实现） ───────────────────────────

const (
	pdTagEnd       = 0
	pdTagByte      = 1
	pdTagShort     = 2
	pdTagInt       = 3
	pdTagLong      = 4
	pdTagFloat     = 5
	pdTagDouble    = 6
	pdTagByteArray = 7
	pdTagString    = 8
	pdTagList      = 9
	pdTagCompound  = 10
	pdTagIntArray  = 11
	pdTagLongArray = 12
)

var errPDNBT = errors.New("nbt: malformed")

func pdReadOptNBT(r *pdReader, named bool) (any, error) { return pdReadNBT(r, named) }

func pdReadNBT(r *pdReader, named bool) (any, error) {
	b, err := r.u8()
	if err != nil {
		return nil, err
	}
	if b == 0 {
		return nil, nil
	}
	if named {
		if _, err := pdReadNBTString(r); err != nil {
			return nil, err
		}
	}
	return pdReadNBTPayload(r, b, 0)
}

func pdReadNBTPayload(r *pdReader, t byte, depth int) (any, error) {
	if depth > 64 {
		return nil, errPDNBT
	}
	switch t {
	case pdTagByte:
		b, err := r.u8()
		return int8(b), err
	case pdTagShort:
		bs, err := r.bytes(2)
		if err != nil {
			return nil, err
		}
		return int16(binary.BigEndian.Uint16(bs)), nil
	case pdTagInt:
		bs, err := r.bytes(4)
		if err != nil {
			return nil, err
		}
		return int32(binary.BigEndian.Uint32(bs)), nil
	case pdTagLong:
		bs, err := r.bytes(8)
		if err != nil {
			return nil, err
		}
		return int64(binary.BigEndian.Uint64(bs)), nil
	case pdTagFloat:
		bs, err := r.bytes(4)
		if err != nil {
			return nil, err
		}
		return math.Float32frombits(binary.BigEndian.Uint32(bs)), nil
	case pdTagDouble:
		bs, err := r.bytes(8)
		if err != nil {
			return nil, err
		}
		return math.Float64frombits(binary.BigEndian.Uint64(bs)), nil
	case pdTagByteArray:
		n, err := pdReadNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int(n) > r.rem() {
			return nil, errPDNBT
		}
		bs, err := r.bytes(int(n))
		if err != nil {
			return nil, err
		}
		out := make([]byte, len(bs))
		copy(out, bs)
		return out, nil
	case pdTagString:
		return pdReadNBTString(r)
	case pdTagList:
		et, err := r.u8()
		if err != nil {
			return nil, err
		}
		n, err := pdReadNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int(n) > 1<<20 {
			return nil, errPDNBT
		}
		out := make([]any, 0, n)
		for i := 0; i < int(n); i++ {
			v, err := pdReadNBTPayload(r, et, depth+1)
			if err != nil {
				return nil, err
			}
			out = append(out, v)
		}
		return out, nil
	case pdTagCompound:
		out := map[string]any{}
		for {
			ct, err := r.u8()
			if err != nil {
				return nil, err
			}
			if ct == pdTagEnd {
				break
			}
			name, err := pdReadNBTString(r)
			if err != nil {
				return nil, err
			}
			v, err := pdReadNBTPayload(r, ct, depth+1)
			if err != nil {
				return nil, err
			}
			out[name] = v
		}
		return out, nil
	case pdTagIntArray:
		n, err := pdReadNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int(n) > 1<<20 {
			return nil, errPDNBT
		}
		out := make([]int32, 0, n)
		for i := 0; i < int(n); i++ {
			bs, err := r.bytes(4)
			if err != nil {
				return nil, err
			}
			out = append(out, int32(binary.BigEndian.Uint32(bs)))
		}
		return out, nil
	case pdTagLongArray:
		n, err := pdReadNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int(n) > 1<<20 {
			return nil, errPDNBT
		}
		out := make([]int64, 0, n)
		for i := 0; i < int(n); i++ {
			bs, err := r.bytes(8)
			if err != nil {
				return nil, err
			}
			out = append(out, int64(binary.BigEndian.Uint64(bs)))
		}
		return out, nil
	}
	return nil, errPDNBT
}

func pdReadNBTInt(r *pdReader) (int32, error) {
	bs, err := r.bytes(4)
	if err != nil {
		return 0, err
	}
	return int32(binary.BigEndian.Uint32(bs)), nil
}

func pdReadNBTString(r *pdReader) (string, error) {
	bs, err := r.bytes(2)
	if err != nil {
		return "", err
	}
	n := int(binary.BigEndian.Uint16(bs))
	s, err := r.bytes(n)
	if err != nil {
		return "", err
	}
	return string(s), nil
}

// pdWriteNBT 把普通 Go 值写成网络 NBT。
// named=true 写根 tag 名称（长度 0），false 为 anonymousNbt（1.20.3+ 聊天组件用）。
func pdWriteNBT(w *pdWriter, val any, named bool, _ bool) error {
	if val == nil {
		w.u8(pdTagEnd)
		return nil
	}
	tag, payload, err := pdNBTEncodeValue(val)
	if err != nil {
		return err
	}
	w.u8(tag)
	if named {
		w.buf.Write([]byte{0, 0}) // 根名称长度 0
	}
	w.buf.Write(payload)
	return nil
}

func pdNBTEncodeValue(val any) (byte, []byte, error) {
	switch x := val.(type) {
	case map[string]any:
		var b bytes.Buffer
		for k, v := range x {
			tag, payload, err := pdNBTEncodeValue(v)
			if err != nil {
				return 0, nil, err
			}
			b.WriteByte(tag)
			var lb [2]byte
			binary.BigEndian.PutUint16(lb[:], uint16(len(k)))
			b.Write(lb[:])
			b.WriteString(k)
			b.Write(payload)
		}
		b.WriteByte(pdTagEnd)
		return pdTagCompound, b.Bytes(), nil
	case nbtCompound:
		return pdNBTEncodeValue(map[string]any(x))
	case string:
		var b bytes.Buffer
		var lb [2]byte
		binary.BigEndian.PutUint16(lb[:], uint16(len(x)))
		b.Write(lb[:])
		b.WriteString(x)
		return pdTagString, b.Bytes(), nil
	case bool:
		if x {
			return pdTagByte, []byte{1}, nil
		}
		return pdTagByte, []byte{0}, nil
	case int8:
		return pdTagByte, []byte{byte(x)}, nil
	case int16:
		var b [2]byte
		binary.BigEndian.PutUint16(b[:], uint16(x))
		return pdTagShort, b[:], nil
	case int32:
		var b [4]byte
		binary.BigEndian.PutUint32(b[:], uint32(x))
		return pdTagInt, b[:], nil
	case int:
		var b [4]byte
		binary.BigEndian.PutUint32(b[:], uint32(int32(x)))
		return pdTagInt, b[:], nil
	case int64:
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], uint64(x))
		return pdTagLong, b[:], nil
	case float32:
		var b [4]byte
		binary.BigEndian.PutUint32(b[:], math.Float32bits(x))
		return pdTagFloat, b[:], nil
	case float64:
		var b [8]byte
		binary.BigEndian.PutUint64(b[:], math.Float64bits(x))
		return pdTagDouble, b[:], nil
	case []byte:
		var b bytes.Buffer
		var lb [4]byte
		binary.BigEndian.PutUint32(lb[:], uint32(len(x)))
		b.Write(lb[:])
		b.Write(x)
		return pdTagByteArray, b.Bytes(), nil
	case []any:
		var b bytes.Buffer
		var et byte = pdTagEnd
		var body bytes.Buffer
		for i, item := range x {
			tag, payload, err := pdNBTEncodeValue(item)
			if err != nil {
				return 0, nil, err
			}
			if i == 0 {
				et = tag
			}
			body.Write(payload)
		}
		b.WriteByte(et)
		var lb [4]byte
		binary.BigEndian.PutUint32(lb[:], uint32(len(x)))
		b.Write(lb[:])
		b.Write(body.Bytes())
		return pdTagList, b.Bytes(), nil
	case []int32:
		var b bytes.Buffer
		var lb [4]byte
		binary.BigEndian.PutUint32(lb[:], uint32(len(x)))
		b.Write(lb[:])
		for _, v := range x {
			var e [4]byte
			binary.BigEndian.PutUint32(e[:], uint32(v))
			b.Write(e[:])
		}
		return pdTagIntArray, b.Bytes(), nil
	case []int64:
		var b bytes.Buffer
		var lb [4]byte
		binary.BigEndian.PutUint32(lb[:], uint32(len(x)))
		b.Write(lb[:])
		for _, v := range x {
			var e [8]byte
			binary.BigEndian.PutUint64(e[:], uint64(v))
			b.Write(e[:])
		}
		return pdTagLongArray, b.Bytes(), nil
	}
	return 0, nil, fmt.Errorf("nbt: unsupported value type %T", val)
}
