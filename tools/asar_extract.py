#!/usr/bin/env python3
"""Minimal Electron .asar extractor (stdlib only).

Handles entries marked "unpacked": their bytes live in the sibling
"<archive>.unpacked/" directory instead of the archive body.

Usage: asar_extract.py <app.asar> <output-dir>
"""
import json
import os
import struct
import sys


def main(asar_path, out_dir):
    unpacked_dir = asar_path + ".unpacked"
    with open(asar_path, "rb") as f:
        raw = f.read()
    _four, pickle_size, _json_pickle_size, json_len = struct.unpack_from("<IIII", raw, 0)
    header = json.loads(raw[16:16 + json_len])
    base = 8 + pickle_size

    def walk(node, rel):
        for name, entry in node.get("files", {}).items():
            path = os.path.join(rel, name) if rel else name
            if "files" in entry:
                walk(entry, path)
            elif "link" in entry:
                continue  # symlinks are not used by this app
            else:
                dest = os.path.join(out_dir, path)
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                if entry.get("unpacked"):
                    with open(os.path.join(unpacked_dir, path), "rb") as s, \
                            open(dest, "wb") as d:
                        d.write(s.read())
                else:
                    off = base + int(entry["offset"])
                    with open(dest, "wb") as d:
                        d.write(raw[off:off + entry["size"]])
                if entry.get("executable"):
                    os.chmod(dest, 0o755)

    walk(header, "")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
