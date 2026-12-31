// 数据驱动的协议版本清单。protocol.json 来自 PrismarineJS/minecraft-data（MIT）。
// 由 tools/gen-mcdata.py 生成，别手改。
package main

import (
	"compress/gzip"
	"embed"
	"fmt"
	"io"
	"sync"
)

//go:embed mcgen/data/*.json.gz
var mcdefFS embed.FS

type mcVersionDef struct {
	Version  string
	Protocol int32
	Data     string // mcgen/data/<Data>.json.gz
}

// mcGenVersions 按版本号从新到旧排列：先匹配到精确版本，再匹配协议号。
var mcGenVersions = []mcVersionDef{
	{Version: "26.1", Protocol: 775, Data: "26.1"},
	{Version: "26.1.1", Protocol: 775, Data: "26.1"},
	{Version: "26.1.2", Protocol: 775, Data: "26.1"},
	{Version: "1.21.11", Protocol: 774, Data: "1.21.11"},
	{Version: "1.21.9", Protocol: 773, Data: "1.21.9"},
	{Version: "1.21.10", Protocol: 773, Data: "1.21.9"},
	{Version: "1.21.7", Protocol: 772, Data: "1.21.8"},
	{Version: "1.21.8", Protocol: 772, Data: "1.21.8"},
	{Version: "1.21.6", Protocol: 771, Data: "1.21.6"},
	{Version: "1.21.5", Protocol: 770, Data: "1.21.5"},
	{Version: "1.21.4", Protocol: 769, Data: "1.21.4"},
	{Version: "1.21.2", Protocol: 768, Data: "1.21.3"},
	{Version: "1.21.3", Protocol: 768, Data: "1.21.3"},
	{Version: "1.21", Protocol: 767, Data: "1.21.1"},
	{Version: "1.21.1", Protocol: 767, Data: "1.21.1"},
	{Version: "1.20.5", Protocol: 766, Data: "1.20.5"},
	{Version: "1.20.6", Protocol: 766, Data: "1.20.5"},
	{Version: "1.20.3", Protocol: 765, Data: "1.20.3"},
	{Version: "1.20.4", Protocol: 765, Data: "1.20.3"},
	{Version: "1.20.2", Protocol: 764, Data: "1.20.2"},
	{Version: "1.20", Protocol: 763, Data: "1.20"},
	{Version: "1.20.1", Protocol: 763, Data: "1.20"},
	{Version: "1.19.4", Protocol: 762, Data: "1.19.4"},
	{Version: "1.19.3", Protocol: 761, Data: "1.19.3"},
	{Version: "1.19.1", Protocol: 760, Data: "1.19.2"},
	{Version: "1.19.2", Protocol: 760, Data: "1.19.2"},
	{Version: "1.19", Protocol: 759, Data: "1.19"},
	{Version: "1.18.2", Protocol: 758, Data: "1.18.2"},
	{Version: "1.18", Protocol: 757, Data: "1.18"},
	{Version: "1.18.1", Protocol: 757, Data: "1.18"},
	{Version: "1.17.1", Protocol: 756, Data: "1.17.1"},
	{Version: "1.17", Protocol: 755, Data: "1.17"},
}

var (
	protoDefMu    sync.Mutex
	protoDefCache = map[string]*ProtoDef{}
)

// FindVersion 按版本名查定义（精确匹配）。
func FindVersion(name string) (mcVersionDef, bool) {
	switch name {
	case "26.2":
		return mcVersionDef{Version: "26.2", Protocol: 776, Data: "26.2"}, true
	case "26.3", "26.x", "26":
		return mcVersionDef{Version: "26.3", Protocol: 777, Data: "26.3"}, true
	}
	for _, v := range mcGenVersions {
		if v.Version == name {
			return v, true
		}
	}
	return mcVersionDef{}, false
}

// FindProtocol 按协议号查定义。同一协议号可能有多个版本名（如 1.18/1.18.1），
// 返回列表里最靠前的那个（清单从新到旧排序）。
func FindProtocol(p int32) (mcVersionDef, bool) {
	if p == 776 {
		return FindVersion("26.2")
	}
	if p == 777 {
		return FindVersion("26.3")
	}

	for _, v := range mcGenVersions {
		if v.Protocol == p {
			return v, true
		}
	}
	return mcVersionDef{}, false
}

// LoadProtoDef 加载（并缓存）某版本的数据驱动协议定义。
func LoadProtoDef(v mcVersionDef) (*ProtoDef, error) {
	protoDefMu.Lock()
	if pd, ok := protoDefCache[v.Version]; ok {
		protoDefMu.Unlock()
		return pd, nil
	}
	protoDefMu.Unlock()

	f, err := mcdefFS.Open("mcgen/data/" + v.Data + ".json.gz")
	if err != nil {
		return nil, err
	}
	defer f.Close()
	zr, err := gzip.NewReader(f)
	if err != nil {
		return nil, err
	}
	raw, err := io.ReadAll(zr)
	_ = zr.Close()
	if err != nil {
		return nil, err
	}
	pd, err := parseProtoDef(v.Version, v.Protocol, raw)
	if err != nil {
		return nil, err
	}
	pd.Data = v.Data
	protoDefMu.Lock()
	protoDefCache[v.Version] = pd
	protoDefMu.Unlock()
	return pd, nil
}

// LoadProtoDefByVersion 便捷入口：版本名 → 定义。
func LoadProtoDefByVersion(name string) (*ProtoDef, error) {
	v, ok := FindVersion(name)
	if !ok {
		return nil, fmt.Errorf("没有 %s 的协议定义", name)
	}
	return LoadProtoDef(v)
}
