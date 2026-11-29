#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""pack —— 打云端部署包（纯标准库，Windows/Linux 都能跑）

产物：dist/shipais-relay-<version>.tar.gz，结构刻意「扁平化」——
install.sh 与 relay/ 同级，这样服务器上 `tar xf && cd && bash install.sh` 就能跑：

    shipais-relay-1.0.0/
      install.sh                 ← 一键安装（systemd）
      shipais-relay.service
      Dockerfile
      DEPLOY.md
      relay/*.js                 ← 中继本体（无第三方依赖）
      docs/preview/ships_global.json   ← 离线快照（5.9MB，VOC 不可用时兜底）

用法：
  python relay/deploy/pack.py            # 输出到 dist/
  python relay/deploy/pack.py --no-snapshot   # 不打包快照（服务器只要实时数据时）
"""

import argparse
import io
import os
import sys
import tarfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEPLOY = os.path.join(ROOT, "relay", "deploy")
DIST = os.path.join(ROOT, "dist")

# (源路径, 包内路径)
FLAT = [
    ("relay/deploy/install.sh", "install.sh"),
    ("relay/deploy/shipais-relay.service", "shipais-relay.service"),
    ("relay/deploy/Dockerfile", "Dockerfile"),
    ("relay/deploy/DEPLOY.md", "DEPLOY.md"),
]
JS = ["server.js", "codec.js", "tiles.js", "hotspots.js", "voc.js"]


def version():
    with open(os.path.join(ROOT, "version.txt"), "r", encoding="utf-8") as f:
        return f.read().strip()


def main():
    ap = argparse.ArgumentParser(description="打 SHIPAIS relay 部署包")
    ap.add_argument("--no-snapshot", action="store_true", help="不打包离线快照 JSON")
    ap.add_argument("-o", "--out", default=DIST, help="输出目录（默认 dist/）")
    args = ap.parse_args()

    ver = version()
    os.makedirs(args.out, exist_ok=True)
    name = "shipais-relay-%s" % ver
    out = os.path.join(args.out, name + ".tar.gz")

    snap = os.path.join(ROOT, "docs", "preview", "ships_global.json")
    if not args.no_snapshot and not os.path.isfile(snap):
        print("⚠️ 找不到 %s —— 本次不打包快照（VOC 不可用就没数据了）" % snap,
              file=sys.stderr)

    added = []

    def add_file(tf, src, arc, mode=0o644):
        if not os.path.isfile(src):
            print("⚠️ 跳过缺失文件：%s" % src, file=sys.stderr)
            return
        info = tf.gettarinfo(src, arcname=arc)
        info.mode = mode
        info.uid = info.gid = 0
        info.uname = info.gname = "root"
        info.mtime = int(time.time())
        with open(src, "rb") as f:
            tf.addfile(info, f)
        added.append((arc, os.path.getsize(src)))

    with tarfile.open(out, "w:gz", compresslevel=6) as tf:
        for src_rel, arc in FLAT:
            mode = 0o755 if arc == "install.sh" else 0o644
            add_file(tf, os.path.join(ROOT, src_rel.replace("/", os.sep)),
                     "%s/%s" % (name, arc), mode)
        for js in JS:
            add_file(tf, os.path.join(ROOT, "relay", js),
                     "%s/relay/%s" % (name, js))
        add_file(tf, os.path.join(ROOT, "relay", "README.md"),
                 "%s/relay/README.md" % name)
        if not args.no_snapshot and os.path.isfile(snap):
            add_file(tf, snap, "%s/docs/preview/ships_global.json" % name)

    total = sum(s for _, s in added)
    print("✅ %s" % out)
    print("   版本 %s / %d 个文件 / 原始 %.1f MB / 包 %.1f MB"
          % (ver, len(added), total / 1048576.0, os.path.getsize(out) / 1048576.0))
    for arc, size in added:
        print("   %-46s %8.1f KB" % (arc, size / 1024.0))
    print("\n上传：scp %s root@<服务器>:/root/" % os.path.basename(out))
    print("安装：ssh root@<服务器> 'mkdir -p /root/sr && tar xzf /root/%s -C /root/sr "
          "&& bash /root/sr/%s/install.sh'" % (os.path.basename(out), name))
    return 0


if __name__ == "__main__":
    sys.exit(main())
