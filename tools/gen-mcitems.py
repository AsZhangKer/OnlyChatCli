#!/usr/bin/env python3
# 生成容器物品 ID → 名称表：bridge-go/mcgen/items/<协议数据名>.json.gz
# 数据来源：PrismarineJS/minecraft-data（MIT）各版本的 items.json。
# 产物是按下标对应的名称数组（minecraft-data 中物品 id 是连续 0..N-1）。
# 用法：python tools/gen-mcitems.py

import gzip
import json
import os
import time
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "bridge-go", "mcgen", "items")
# mcGenVersions 里用到的 Data 名 → minecraft-data 版本目录
TARGETS = {
    "26.1": "26.1", "26.3": "26.1",
    "1.21.11": "1.21.11", "1.21.9": "1.21.9", "1.21.8": "1.21.8",
    "1.21.6": "1.21.6", "1.21.5": "1.21.5", "1.21.4": "1.21.4",
    "1.21.3": "1.21.3", "1.21.1": "1.21.1",
    "1.20.5": "1.20.5", "1.20.3": "1.20.3", "1.20.2": "1.20.2", "1.20": "1.20",
    "1.19.4": "1.19.4", "1.19.3": "1.19.3", "1.19.2": "1.19.2", "1.19": "1.19",
    "1.18.2": "1.18.2", "1.18": "1.18",
    "1.17.1": "1.17.1", "1.17": "1.17",
}
BASES = (
    "https://cdn.jsdelivr.net/gh/PrismarineJS/minecraft-data@master/",
    "https://raw.githubusercontent.com/PrismarineJS/minecraft-data/master/",
)


def fetch(path):
    last = None
    for attempt in range(8):
        for base in BASES:
            try:
                return urllib.request.urlopen(base + path, timeout=45).read()
            except Exception as e:  # noqa: BLE001 - retry both mirrors
                last = e
        time.sleep(1 + attempt)
    raise SystemExit(f"failed to fetch {path}: {last}")


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    paths = json.loads(fetch("data/dataPaths.json"))["pc"]
    cached = {}
    for data_name, remote_version in TARGETS.items():
        path = paths[remote_version]["items"]
        if path not in cached:
            raw = fetch("data/" + path + "/items.json")
            items = json.loads(raw)
            names = [""] * (max(int(x["id"]) for x in items) + 1)
            for x in items:
                names[int(x["id"])] = str(x["name"]).removeprefix("minecraft:")
            if names and not names[0]:
                names[0] = "air"  # 1.18 的 items.json 没列空气
            cached[path] = names
            print(f"fetched {path} ({len(names)} items)")
        names = cached[path]
        out = os.path.join(OUT_DIR, data_name + ".json.gz")
        raw = json.dumps(names, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
        with open(out, "wb") as f:
            f.write(gzip.compress(raw, compresslevel=9, mtime=0))
    print(f"wrote {len(TARGETS)} files in {OUT_DIR}")


if __name__ == "__main__":
    main()
