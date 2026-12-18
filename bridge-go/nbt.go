// 最小的 NBT 解析器，只做「读」，够解析聊天组件和 registry 数据就够了。
//
// 为什么自己写：1.20.3 之后聊天组件从 JSON 改成了 NBT 编码，而我们要在 Go 端
// 自己实现 26.3 协议（不再依赖 azalea），解析组件是必需的一步。
//
// Minecraft 网络传输用的是「无根名称」的 NBT：第一个字节是 tag 类型，
// 后面直接跟 payload，不带根 tag 的名字。文件格式才有名字。
package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"math"
)

const (
	tagEnd       = 0
	tagByte      = 1
	tagShort     = 2
	tagInt       = 3
	tagLong      = 4
	tagFloat     = 5
	tagDouble    = 6
	tagByteArray = 7
	tagString    = 8
	tagList      = 9
	tagCompound  = 10
	tagIntArray  = 11
	tagLongArray = 12
)

// nbtCompound 就是一个有序的 map，key 是 tag 名。
type nbtCompound map[string]any

var errNBT = errors.New("nbt: malformed")

// readNetworkNBT 读取 Minecraft 网络传输格式的 NBT。
// 返回的值可能是 nbtCompound / string / []any / int32 / float32 / byte 等。
func readNetworkNBT(data []byte) (any, error) {
	r := bytes.NewReader(data)
	return readNBTPayload(r, -1)
}

// readNBTPayload 读一个 tag 的 payload。depth 用于限制递归深度，防恶意数据。
func readNBTPayload(r *bytes.Reader, depth int) (any, error) {
	if depth > 64 {
		return nil, errNBT
	}
	t, err := r.ReadByte()
	if err != nil {
		return nil, err
	}
	return readTagOfType(r, t, depth, false)
}

// readTagOfType 按类型读 payload；withName 为 true 时先读 tag 名（子 tag 需要）。
func readTagOfType(r *bytes.Reader, t byte, depth int, withName bool) (any, error) {
	if withName {
		if _, err := readNBTString(r); err != nil {
			return nil, err
		}
	}
	switch t {
	case tagEnd:
		return nil, nil
	case tagByte:
		b, err := r.ReadByte()
		if err != nil {
			return nil, err
		}
		return int8(b), nil
	case tagShort:
		var v int16
		if err := binary.Read(r, binary.BigEndian, &v); err != nil {
			return nil, err
		}
		return v, nil
	case tagInt:
		var v int32
		if err := binary.Read(r, binary.BigEndian, &v); err != nil {
			return nil, err
		}
		return v, nil
	case tagLong:
		var v int64
		if err := binary.Read(r, binary.BigEndian, &v); err != nil {
			return nil, err
		}
		return v, nil
	case tagFloat:
		var v uint32
		if err := binary.Read(r, binary.BigEndian, &v); err != nil {
			return nil, err
		}
		return math.Float32frombits(v), nil
	case tagDouble:
		var v uint64
		if err := binary.Read(r, binary.BigEndian, &v); err != nil {
			return nil, err
		}
		return math.Float64frombits(v), nil
	case tagByteArray:
		n, err := readNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int64(n) > int64(r.Len()) {
			return nil, errNBT
		}
		buf := make([]byte, n)
		if _, err := ioReadFull(r, buf); err != nil {
			return nil, err
		}
		return buf, nil
	case tagString:
		return readNBTString(r)
	case tagList:
		elemType, err := r.ReadByte()
		if err != nil {
			return nil, err
		}
		n, err := readNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || n > 1<<20 {
			return nil, errNBT
		}
		list := make([]any, 0, n)
		for i := int32(0); i < n; i++ {
			v, err := readTagOfType(r, elemType, depth+1, false)
			if err != nil {
				return nil, err
			}
			list = append(list, v)
		}
		return list, nil
	case tagCompound:
		m := nbtCompound{}
		for {
			childType, err := r.ReadByte()
			if err != nil {
				return nil, err
			}
			if childType == tagEnd {
				return m, nil
			}
			name, err := readNBTString(r)
			if err != nil {
				return nil, err
			}
			v, err := readTagOfType(r, childType, depth+1, false)
			if err != nil {
				return nil, err
			}
			m[name] = v
		}
	case tagIntArray:
		n, err := readNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int64(n)*4 > int64(r.Len()) {
			return nil, errNBT
		}
		arr := make([]int32, n)
		for i := range arr {
			var v int32
			if err := binary.Read(r, binary.BigEndian, &v); err != nil {
				return nil, err
			}
			arr[i] = v
		}
		return arr, nil
	case tagLongArray:
		n, err := readNBTInt(r)
		if err != nil {
			return nil, err
		}
		if n < 0 || int64(n)*8 > int64(r.Len()) {
			return nil, errNBT
		}
		arr := make([]int64, n)
		for i := range arr {
			var v int64
			if err := binary.Read(r, binary.BigEndian, &v); err != nil {
				return nil, err
			}
			arr[i] = v
		}
		return arr, nil
	}
	return nil, fmt.Errorf("nbt: unknown tag type %d", t)
}

func readNBTInt(r *bytes.Reader) (int32, error) {
	var v int32
	err := binary.Read(r, binary.BigEndian, &v)
	return v, err
}

func readNBTString(r *bytes.Reader) (string, error) {
	// NBT 的字符串长度是 2 字节无符号短整数（不是 4 字节 int）。
	// 用错长度会导致整个组件树解析失败，消息全变空白。
	var n uint16
	if err := binary.Read(r, binary.BigEndian, &n); err != nil {
		return "", err
	}
	if int(n) > r.Len() {
		return "", errNBT
	}
	buf := make([]byte, n)
	if _, err := ioReadFull(r, buf); err != nil {
		return "", err
	}
	return string(buf), nil
}

func ioReadFull(r *bytes.Reader, buf []byte) (int, error) {
	total := 0
	for total < len(buf) {
		n, err := r.Read(buf[total:])
		total += n
		if err != nil {
			return total, err
		}
	}
	return total, nil
}
