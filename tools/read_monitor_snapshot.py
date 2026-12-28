#!/usr/bin/env python3
"""Read the monitor snapshot from copied S1_UD_A/B.BIN, without writing the card."""
import argparse
import json
import os
import stat
from pathlib import Path
import struct
import zlib

MAX_BYTES = 24576
SLOTS = ("S1_UD_A.BIN", "S1_UD_B.BIN")
FIELDS = ("tick generation status gate grade route selector modal gui style masks request "
          "types slots flags receiver format commit").split()
STATES = ("WAIT_AVIO PUSH_OK HDMI HLG PLAYBACK SUPPRESS STYLE NO_MEM CAP2 NO_APPLY "
          "SURF_SKIP DISPLAY NO_HOOK NO_TIMER NO_SDK NO_TICK NO_STYLE_CB STYLE_RACE "
          "NO_INTERNAL NO_PUSH PUSH_ERR TABLE_MISS NO_PB1 NOT_LIVE HDMI_RAW HDMI_REQ "
          "HDMI_CACHE GUI_OUT BUSY NO_OWNER LAST_PUSH NO_STYLE_HK NO_APPLY_HK NO_PUSH_HK "
          "NO_PB_HK NO_PLANE LAYER_MISS QUEUED UPLOADING LUT_TAKEN STOCK_OFF TABLE_REPLACED "
          "TAKE_UNKNOWN FORMAT_UNKNOWN WAIT_PLANE WAIT_LCD LCD_ROUTE").split()


def copied_file(path):
    """Read a bounded regular config file and never wait on a pipe."""
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError("配置副本必须是普通文件")
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    with os.fdopen(os.open(path, flags), "rb") as src:
        if not stat.S_ISREG(os.fstat(src.fileno()).st_mode):
            raise ValueError("配置副本必须是普通文件")
        return src.read(MAX_BYTES + 1)


def config(data, *, field=("__core__", "_mon_snap"), typed=False):
    if not 24 <= len(data) <= MAX_BYTES:
        raise ValueError("S1KV 长度不符")
    magic, ver, modules, gen, length, crc, header = struct.unpack_from("<4sHHIIII", data)
    if (magic != b"S1KV" or ver != 1 or modules > 20 or length != len(data) - 24 or
            zlib.crc32(data[:20]) != header or zlib.crc32(data[24:]) != crc):
        raise ValueError("S1KV 头、长度或 CRC 不符")
    pos = 24
    seen_modules = set()
    snapshot = None

    def take(n):
        nonlocal pos
        if pos + n > len(data):
            raise ValueError("S1KV 表截断")
        chunk = data[pos:pos+n]
        pos += n
        return chunk

    def name():
        n = take(1)[0]
        if not 1 <= n <= 23:
            raise ValueError("S1KV 名称长度不符")
        return take(n).decode("ascii")

    entries_total = 0
    for _ in range(modules):
        module = name()
        if module in seen_modules:
            raise ValueError("S1KV 模块重复")
        seen_modules.add(module)
        _, count = struct.unpack("<BH", take(3))
        entries_total += count
        if entries_total > 192:
            raise ValueError("S1KV 条目超限")
        keys = set()
        for _ in range(count):
            key = name()
            if key in keys:
                raise ValueError("S1KV 键重复")
            keys.add(key)
            kind, n = struct.unpack("<BH", take(3))
            value = take(n)
            if (module, key) == field:
                if not typed and kind != 4:
                    raise ValueError("监看快照不是 BLOB")
                snapshot = (kind, value) if typed else value
    if pos != len(data):
        raise ValueError("S1KV 表尾多余字节")
    return gen, snapshot


def octets(x, names):
    return {name: (x >> (i * 8)) & 255 for i, name in enumerate(names.split())}


def snapshot(data):
    size = 12 + 8 * len(FIELDS)
    if data is None:
        raise ValueError("最新有效配置没有监看快照；请在相机上显式保存后重试")
    if len(data) != size:
        raise ValueError("监看快照长度不符")
    magic, n, present = struct.unpack_from("<4sII", data)
    if magic != b"MS1\0" or n != size or not 1 <= present <= 3:
        raise ValueError("监看快照头不符")
    result = {}
    for i, label in enumerate(("failure", "committed")):
        if not present & (1 << i):
            continue
        offset = 12 + 4 * len(FIELDS) * i
        entry = dict(zip(FIELDS, struct.unpack_from(f"<{len(FIELDS)}I", data, offset)))
        code = entry["status"]
        if code >= len(STATES) or ((STATES[code] == "LUT_TAKEN") != bool(i)):
            raise ValueError("监看状态与记录类型不符")
        entry["status_name"] = STATES[code]
        entry["gui"] = None if entry["gui"] == 0xFFFFFFFF else entry["gui"]
        entry["plane"] = octets(entry.pop("masks"), "internal hdmi other cap1")
        entry["request"] = octets(entry["request"], "slot lcd hdmi hdmi_raw")
        combo = "lcd hdmi lcd_cache hdmi_cache"
        entry["types"] = octets(entry["types"], combo)
        entry["slots"] = octets(entry["slots"], combo)
        entry["settings"] = octets(entry.pop("grade"), "false_color ei_base ei_thirds")
        thirds = entry["settings"]["ei_thirds"]
        entry["settings"]["ei_thirds"] = thirds - 256 if thirds >= 128 else thirds
        flags = entry.pop("flags")
        entry.update(external_callback_mask=flags & 255, internal_latch=bool(flags & 256),
                     lcd_only=bool(flags & 512), bound=bool(flags & 1024),
                     pushed=bool(flags & 2048), other_cached_type=(flags>>16)&255,
                     display_mode=flags>>24)
        entry["receiver"] = octets(entry["receiver"], "layer type")
        entry["commit"] = octets(entry["commit"], "upload_dirty format_due consumer_phase taken")
        entry["format"] = f"0x{entry['format']:08x}"
        result[label] = entry
    return result


def read_root(root):
    candidates, rejected = [], {}
    for name in SLOTS:
        try:
            gen, blob = config(copied_file(root / name))
            candidates.append((name, gen, blob))
        except (OSError, ValueError) as e:
            rejected[name] = str(e)
    if not candidates:
        raise ValueError(f"没有可读配置槽：{rejected}")
    chosen = candidates[0]
    if len(candidates) == 2:
        b = candidates[1]
        diff = (b[1] - chosen[1]) & 0xFFFFFFFF
        if diff == 0x80000000 or (diff == 0 and b[2] != chosen[2]):
            raise ValueError("A/B 配置代冲突，无法可靠选出最新诊断")
        if 0 < diff < 0x80000000:
            chosen = b
    return dict(slot=chosen[0], generation=chosen[1], rejected=rejected, **snapshot(chosen[2]))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("card_root", type=Path, help="含两个配置文件的只读目录")
    args = p.parse_args()
    try:
        print(json.dumps(read_root(args.card_root), ensure_ascii=False, indent=2))
    except (OSError, ValueError) as e:
        p.exit(2, str(e) + "\n")


if __name__ == "__main__":
    main()
