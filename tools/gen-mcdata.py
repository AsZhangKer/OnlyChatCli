#!/usr/bin/env python3
# 生成数据驱动协议栈（bridge-go/genclient.go）需要的协议定义与版本清单。
#
# 数据来源：PrismarineJS/minecraft-data（MIT）里的 protocol.json（每个 MC 版本一份）。
# 产物：
#   bridge-go/mcgen/data/<协议目录>.json.gz   压缩后的 protocol.json
#   bridge-go/mcgen_data.go                   版本名 → 协议号 → 数据文件 清单 + 加载器
#
# 用法：python tools/gen-mcdata.py
#       （需要能访问 raw.githubusercontent.com；产物已提交，平时无需重跑）

import gzip
import json
import os
import urllib.request

BASE = "https://raw.githubusercontent.com/PrismarineJS/minecraft-data/master/"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "bridge-go", "mcgen", "data")
OUT_GO = os.path.join(ROOT, "bridge-go", "mcgen_data.go")

# 目标：1.17 ~ 26.1 的全部主流正式版（minecraft-data 最新只到 26.1，26.2+ 没有协议定义）
TARGET_VERSIONS = [
    "1.17", "1.17.1", "1.18", "1.18.1", "1.18.2",
    "1.19", "1.19.1", "1.19.2", "1.19.3", "1.19.4",
    "1.20", "1.20.1", "1.20.2", "1.20.3", "1.20.4", "1.20.5", "1.20.6",
    "1.21", "1.21.1", "1.21.2", "1.21.3", "1.21.4", "1.21.5",
    "1.21.6", "1.21.7", "1.21.8", "1.21.9", "1.21.10", "1.21.11",
    "26.1", "26.1.1", "26.1.2",
]

# minecraft-data 里没有单独目录的版本 → 借用同协议号的相邻版本
ALIAS = {
    "1.19.1": "1.19.2",
    "1.21.2": "1.21.3",
    "1.21.7": "1.21.8",
    "26.1.1": "26.1",
    "26.1.2": "26.1",
}


def fetch_json(url):
    return json.loads(urllib.request.urlopen(url, timeout=60).read())


def generate_263():
    """Apply repository wire IDs; 26.1 payload schemas are a compatibility approximation."""
    def wire_ids(version):
        with open(os.path.join(ROOT, "tools", f"protocol-{version}.txt"), encoding="utf-8") as f:
            rows = (line.split() for line in f)
            return {(phase, direction, int(number)): name for phase, direction, number, name in rows}
    old, new = wire_ids("261"), wire_ids("263")
    with gzip.open(os.path.join(OUT_DIR, "26.1.json.gz"), "rt", encoding="utf-8") as f:
        data = json.load(f)
    for phase, group in (("login", "login"), ("configuration", "config"), ("play", "game")):
        for direction, wire in (("toClient", "Clientbound"), ("toServer", "Serverbound")):
            names = {n: i for (p, d, i), n in new.items() if (p, d) == (group, wire)}
            spec = data[phase][direction]["types"]["packet"][1][0]["type"][1]
            remapped = {}
            for number, name in spec["mappings"].items():
                key = old.get((group, wire, int(number, 0)))
                if key in names:
                    remapped[hex(names[key])] = name
            spec["mappings"] = remapped
    # 26.3 carries the accepted position and rotation in the acknowledgement itself.
    data["play"]["toServer"]["types"]["packet_teleport_confirm"][1].extend(
        {"name": name, "type": kind} for name, kind in (
            ("x", "f64"), ("y", "f64"), ("z", "f64"), ("yaw", "f32"), ("pitch", "f32")))
    raw = json.dumps(data, separators=(",", ":")).encode("utf-8")
    with open(os.path.join(OUT_DIR, "26.3.json.gz"), "wb") as f:
        f.write(gzip.compress(raw, mtime=0))


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    data_paths = fetch_json(BASE + "data/dataPaths.json")["pc"]
    proto_versions = fetch_json(BASE + "data/pc/common/protocolVersions.json")
    proto_by_ver = {}
    for r in proto_versions:
        proto_by_ver.setdefault(r["minecraftVersion"], r["version"])

    rows = []
    saved = {}
    for v in TARGET_VERSIONS:
        key = ALIAS.get(v, v)
        path = data_paths.get(key, {}).get("protocol")
        if not path:
            raise SystemExit(f"{v}: minecraft-data 里没有 protocol 定义（dataPaths={data_paths.get(key)})")
        data = path.split("/")[-1]
        if data not in saved:
            raw = urllib.request.urlopen(BASE + "data/" + path + "/protocol.json", timeout=90).read()
            json.loads(raw)  # 校验 JSON 合法
            with gzip.open(os.path.join(OUT_DIR, data + ".json.gz"), "wb", compresslevel=9) as f:
                f.write(raw)
            saved[data] = len(raw)
            print(f"saved {data}.json.gz ({len(raw)} -> {os.path.getsize(os.path.join(OUT_DIR, data + '.json.gz'))})")
        rows.append((v, int(proto_by_ver[v]), data))

    generate_263()
    rows.sort(key=lambda r: -r[1])  # 新版本在前：按协议号查默认取最新的那个版本名

    lines = []
    lines.append("// 数据驱动的协议版本清单。protocol.json 来自 PrismarineJS/minecraft-data（MIT）。")
    lines.append("// 由 tools/gen-mcdata.py 生成，别手改。")
    lines.append("package main")
    lines.append("")
    lines.append("import (")
    lines.append('\t"compress/gzip"')
    lines.append('\t"embed"')
    lines.append('\t"fmt"')
    lines.append('\t"io"')
    lines.append('\t"sync"')
    lines.append(")")
    lines.append("")
    lines.append("//go:embed mcgen/data/*.json.gz")
    lines.append("var mcdefFS embed.FS")
    lines.append("")
    lines.append("type mcVersionDef struct {")
    lines.append("\tVersion  string")
    lines.append("\tProtocol int32")
    lines.append("\tData     string // mcgen/data/<Data>.json.gz")
    lines.append("}")
    lines.append("")
    lines.append("// mcGenVersions 按版本号从新到旧排列：先匹配到精确版本，再匹配协议号。")
    lines.append("var mcGenVersions = []mcVersionDef{")
    for v, p, d in rows:
        lines.append(f'\t{{Version: "{v}", Protocol: {p}, Data: "{d}"}},')
    lines.append("}")
    lines.append("""
var (
	protoDefMu    sync.Mutex
	protoDefCache = map[string]*ProtoDef{}
)

// FindVersion 按版本名查定义（精确匹配）。
func FindVersion(name string) (mcVersionDef, bool) {
 switch name {
 case "26.2": return mcVersionDef{Version:"26.2",Protocol:776,Data:"26.1"},true
 case "26.3", "26.x", "26": return mcVersionDef{Version:"26.3",Protocol:777,Data:"26.3"},true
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
 if p==776 {return FindVersion("26.2")}; if p==777 {return FindVersion("26.3")}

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
}""")
    with open(OUT_GO, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"wrote {OUT_GO} ({len(rows)} versions)")


if __name__ == "__main__":
    main()
