package main

import (
	"compress/gzip"
	"embed"
	"encoding/json"
	"io"
	"sync"
)

// 各协议版本的物品数字 ID → 名字映射，数据来自 PrismarineJS/minecraft-data
// （MIT）的 items.json，由 tools/gen-mcitems.py 生成。
//
//go:embed mcgen/items/*.json.gz
var itemdefFS embed.FS

var (
	itemNamesMu    sync.Mutex
	itemNamesCache = map[string][]string{}
)

// itemName 返回 "dirt" / "diamond" 这样的物品名；未知 ID 返回空串。
func (pd *ProtoDef) itemName(id int) string {
	if pd == nil || id < 0 {
		return ""
	}
	if pd.Data == "" {
		return ""
	}
	itemNamesMu.Lock()
	names, ok := itemNamesCache[pd.Data]
	if !ok {
		f, err := itemdefFS.Open("mcgen/items/" + pd.Data + ".json.gz")
		if err == nil {
			defer f.Close()
			zr, zerr := gzip.NewReader(f)
			if zerr == nil {
				raw, rerr := io.ReadAll(zr)
				_ = zr.Close()
				if rerr == nil {
					var loaded []string
					if json.Unmarshal(raw, &loaded) == nil {
						names = loaded
						itemNamesCache[pd.Data] = names
					}
				}
			}
		}
	}
	itemNamesMu.Unlock()
	if id >= len(names) {
		return ""
	}
	return names[id]
}
