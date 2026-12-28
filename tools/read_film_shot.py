#!/usr/bin/env python3
"""只读解析 Lutista 的配置 A/B 冲印诊断。不把换面、地址变化或处理完成当作照片保存。"""
import argparse
import json
from pathlib import Path
import struct
import zlib

if __package__:
    from .read_monitor_snapshot import SLOTS, config, copied_file
else:
    from read_monitor_snapshot import SLOTS, config, copied_file

FIELDS = (
    "sequence", "result", "start_tick", "edge", "width", "height", "prepare_ms",
    "color_ms", "optics_ms", "grain_ms", "total_ms", "delay_calls", "delay_errors",
    "pb1_overlay_swaps", "producer_valid_samples", "producer_buffer_transitions",
    "consumer_valid_samples", "consumer_buffer_transitions", "worker_tiles", "worker_replayed_tiles",
)
PHASES = ("prepare", "color", "optics", "grain")
TAIL = (
    *(f"{p}_delay_calls" for p in PHASES),
    *(f"{p}_delay_elapsed_ticks" for p in PHASES),
    "delay_argument_ticks", "delay_max_ticks", "delay_min_success_nonzero_ticks",
    "delay_zero_success_calls", "refresh_requests", "ui_commits", "progress_sent",
    "progress_drawn", "descriptor_probes", "layout_flags", "worker_flags",
    "worker_posts", "worker_withdrawn", "worker_delay_calls", "worker_delay_elapsed_ticks",
    "worker_rows",
)
OPTICS_STEPS = ("capture", "filter", "compose", "other")
OPTICS_TAIL = (
    "ring_bytes", "optics_flags",
    *(f"optics_{p}_calls" for p in OPTICS_STEPS),
    *(f"optics_{p}_call_ticks" for p in OPTICS_STEPS),
    *(f"optics_{p}_delay_calls" for p in OPTICS_STEPS),
    *(f"optics_{p}_delay_ticks" for p in OPTICS_STEPS),
)
RESULTS = {1: "处理完成；JPEG 由相机保存，未确认",
           2: "拒绝：拍摄条件不符", 3: "拒绝：无有效准备画面",
           4: "拒绝：精确全帧工作区不足或不合格", 5: "光学内核异常"}


def locate(data):
    generation, item = config(data, field=("film_sim", "_film_shot"), typed=True)
    if item is not None and item[0] != 4:
        raise ValueError("冲印诊断不是 BLOB")
    return generation, None if item is None else item[1]


def _ordered(root):
    """Ascending generation order. Never promote an old receipt past a valid newer save."""
    valid, rejected = [], {}
    for slot in SLOTS:
        try:
            data = copied_file(root / slot)
            generation, item = config(data, field=("film_sim", "_film_shot"), typed=True)
            valid.append((slot, generation, item, data))
        except (OSError, ValueError) as exc:
            rejected[slot] = str(exc)
    if not valid:
        raise ValueError(f"没有可读配置槽：{rejected}")
    if len(valid) == 2:
        delta = (valid[1][1] - valid[0][1]) & 0xFFFFFFFF
        if delta == 0x80000000 or (not delta and valid[0][3] != valid[1][3]):
            raise ValueError("A/B 配置代冲突")
        if delta > 0x80000000:
            valid.reverse()
        elif not delta:
            valid.pop()
    return valid, rejected


def _progress(value):
    # S1OpticalV1 uses (phase << 8) | percent. Zero is never a RUN frame.
    if value is None:
        return None
    if not value:
        return {"phase": None, "percent": None}
    phase, percent = divmod(value, 256)
    if phase not in (1, 2, 3) or percent > 100:
        raise ValueError("FSD1 进度阶段或百分比无效")
    return {"phase": ("LUT", "光学扩散", "颗粒")[phase-1], "percent": percent}


# 24 bytes of frame and spatial parameters, then the same 28 bytes that
# selected the installed S1L3/S1L6 grid. F9 and older records have neither.
GRID = struct.Struct("<III12B2B5b5B4I")
GRID_ORIGIN = {3: "读取并验证卡上缓存", 4: "新建并回读验证", 5: "内存表，未确认卡上副本"}


def _grid(entry, blob):
    (ys, cs, seed, origin, y8, c8, compact, radius, threshold, halo, bloom, knee,
     strength, clump, chroma, preset, color, ev10, contrast, saturation, warmth, tint,
     roll, lift, spectral, direction, reserved, kelvin, exposure, color_crc, key) = GRID.unpack_from(blob, 256)
    edge = entry["edge"]
    major = 6 if edge == 65 else 3
    size = 4 * edge**3
    header = struct.pack("<4sHHIIIBBBxI", b"S1L6" if edge == 65 else b"S1L3", major, 64,
                         size + 64, size, edge**3, edge, 4, 2 if edge == 65 else 1, 2)
    if zlib.crc32(header + blob[280:304]) != key:
        raise ValueError("FSD1 配方与缓存键不符")
    if (origin not in GRID_ORIGIN or max(y8, c8) > 7 or min(ys, cs) < entry["width"]
            or not entry["layout_flags"] & 1 or compact > 1 or max(radius, knee) > 3
            or strength > 100 or max(clump, chroma, direction) > 200 or preset >= 32 or color > 100
            or abs(ev10) > 20 or ev10 % 5 or max(map(abs, (contrast, saturation, warmth, tint))) > 3
            or roll > 2 or lift > 3 or spectral != 1 or reserved or not 2500 <= kelvin <= 10000
            or not 1 <= exposure <= 240000000):
        raise ValueError("FSD1 图像布局或冲印参数无效")
    entry.update(
        y_stride=ys, uv_stride=cs, y_mod8=y8, uv_mod8=c8,
        grid=dict(key=f"{key:08X}", path=f"LUT/CACHE{edge}/{key:08X}.L{edge}",
                  origin=origin, description=GRID_ORIGIN[origin],
                  card_verified_at_install=origin in (3, 4)),
        recipe=dict(preset=preset, strength=color, ev10=ev10, contrast=contrast, saturation=saturation,
                    warmth=warmth, tint=tint, roll=roll, lift=lift, spectral=spectral, dir=direction,
                    kelvin=kelvin, shutter_us=exposure, color_crc=f"{color_crc:08X}"),
        optics=dict(compact=compact, radius=radius, threshold=threshold, halation=halo, bloom=bloom, knee=knee),
        grain=dict(seed=seed, strength=strength, clump=clump, chroma=chroma),
    )


def decode_blob(blob):
    return _decode((4, blob))


def _decode(item):
    if item is None:
        raise ValueError("最新配置无诊断。预约拍摄后打开菜单，再用系统保存配置。")
    kind, blob = item
    if kind != 4:
        raise ValueError("冲印诊断不是 BLOB")
    sizes = {8 + 4*len(fields): fields for fields in (FIELDS, FIELDS + TAIL, FIELDS + TAIL + OPTICS_TAIL)}
    extended = len(blob) == 256 + GRID.size
    fields = sizes[256] if extended else sizes.get(len(blob))
    if not fields or struct.unpack_from("<4sI", blob) != (b"FSD1", len(blob)):
        raise ValueError("FSD1 头或长度不符")
    entry = dict(zip(fields, struct.unpack_from(f"<{len(fields)}I", blob, 8), strict=True))
    if entry["edge"] not in (33, 65) or entry["result"] not in RESULTS or not entry["sequence"]:
        raise ValueError("FSD1 精度、结果或序号无效")
    if extended:
        _grid(entry, blob)
    if fields != FIELDS:
        waits = sum(entry[f"{p}_delay_elapsed_ticks"] for p in PHASES)
        if sum(entry[f"{p}_delay_calls"] for p in PHASES) != entry["delay_calls"] or waits > entry["total_ms"]:
            raise ValueError("FSD1 延时证据与总计不符")
        entry["delay_elapsed_ticks"] = waits
        entry["outside_delay_elapsed_ticks"] = entry["total_ms"] - waits
        entry["timing_note"] = "同一 RTOS tick 域；调用耗时含休眠、恢复及调度；调用外不等于 CPU 执行时间"
        bits = entry["layout_flags"]
        if bits & 1:
            entry["frame_format"] = "NV16" if bits & 2 else "NV12"
            for plane, cache_bit, bank_bit in (("y", 4, 16), ("uv", 8, 32)):
                entry[f"{plane}_cached"] = bool(bits & cache_bit)
                entry[f"{plane}_bank"] = 1 if bits & bank_bit else 0
        if not entry["layout_flags"] & 64:
            entry["progress_drawn"] = entry["ui_commits"] = None
        entry["progress"] = {
            "sent": _progress(entry["progress_sent"]),
            "drawn": _progress(entry["progress_drawn"]),
            "note": "仅表示最近阶段和百分比。阶段为空表示没有运行进度，整项为 null 表示未观测。刷新请求和 UI 提交不代表换面。",
        }
        entry["display_progress_missing"] = (
            None if entry["progress_drawn"] is None else
            bool(entry["progress_sent"] and not entry["progress_drawn"])
        )
    if "optics_flags" in entry:
        calls = sum(entry[f"optics_{p}_delay_calls"] for p in OPTICS_STEPS)
        blocked = sum(entry[f"optics_{p}_delay_ticks"] for p in OPTICS_STEPS)
        work = sum(entry[f"optics_{p}_call_ticks"] for p in OPTICS_STEPS)
        if (calls != entry["optics_delay_calls"] or blocked != entry["optics_delay_elapsed_ticks"]
                or work+blocked > entry["optics_ms"] or entry["optics_flags"] & 3 == 2):
            raise ValueError("FSD1 光学分段与阶段计时不符")
        entry["optics_table_space"] = bool(entry["optics_flags"] & 1)
        entry["optics_table_expanded"] = bool(entry["optics_flags"] & 2)
        entry["optics_unattributed_ticks"] = entry["optics_ms"] - work - blocked
        entry["optics_timing_note"] = "按实际移动的游标归类单次内核调用；混合/无移动记为 other，延时与内核时段不重叠"
        # Disjoint intervals only. The sibling's waits overlap the main lane.
        times = {key: entry[f"{key}_ms"] - entry[f"{key}_delay_elapsed_ticks"]
                 for key in ("prepare", "color", "grain")}
        times.update({key: entry[f"optics_{key}_call_ticks"] for key in OPTICS_STEPS})
        times["wait"] = entry["delay_elapsed_ticks"]
        times["remaining"] = entry["total_ms"] - sum(times.values())
        if min(times.values()) < 0 or times["remaining"] < entry["optics_unattributed_ticks"]:
            raise ValueError("FSD1 分段耗时超过对应阶段或总计")
        entry["breakdown_ticks"] = times
        entry["breakdown_note"] = "等待仅计算主处理任务的主动让出。其余分段包含抢占耗时，后台等待不会重复相加。"
    return dict(**entry,
                description=RESULTS[entry["result"]], jpeg_saved_verified=False,
                live_view_note="缓冲地址更换不等于真实像素改变或面板刷新；PB1 计数仅证实状态层换面")


def read_root(root):
    valid, rejected = _ordered(root)
    slot, gen, item, _ = valid[-1]
    return dict(slot=slot, generation=gen, rejected=rejected, **_decode(item))


def read_history(root):
    """Show the two *saves*, including a missing or repeated shot, without reassigning it."""
    valid, rejected = _ordered(root)
    snapshots = []
    for slot, gen, item, _ in valid:
        shot = None if item is None else _decode(item)
        snapshots.append(dict(slot=slot, generation=gen, shot=shot))
    return dict(latest_generation=valid[-1][1], rejected=rejected, snapshots=snapshots,
                note="按配置代排列。相邻保存可能记录同一次冲印，最新一代没有记录时不沿用旧值。")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("card_root", type=Path)
    parser.add_argument("--history", action="store_true", help="按配置代查看两槽，保留未记录的状态")
    args = parser.parse_args()
    try:
        reader = read_history if args.history else read_root
        print(json.dumps(reader(args.card_root), ensure_ascii=False, indent=2))
    except (OSError, ValueError) as exc:
        parser.exit(2, f"{exc}\n")


if __name__ == "__main__":
    main()
