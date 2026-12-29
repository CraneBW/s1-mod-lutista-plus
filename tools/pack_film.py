#!/usr/bin/env python3
"""Lutista+ Film Simulation Expansion Pack Builder (.S1F binary pack & .INI + .S1L).

Packs one or more .cube / .S1L LUTs together with structured optical parameters
(Glow / Halation + spektrafilm-style 9-point analog film grain luminance curve)
into BOTH:
  1. Single-file binary pack (*.S1F, magic "S1F1", CRC32-verified)
  2. Open human-editable text recipe (*.INI + sibling *.S1L LUTs)

Drop output files into <SD>:\\LUTISTA\\FILM\\ (prefer 8.3 filenames like SPEKTRA.S1F
for zero-config exFAT auto-discovery, or list long names in LUTISTA\\FILM\\LIST.TXT).
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import struct
import zlib

from bake_s1l import (
    S1L_MAGIC,
    S1L_VERSION,
    STYLE_TAGS,
    bake_s1l_bytes,
    parse_cube,
)

S1F_MAGIC = 0x31463153  # "S1F1"
S1F_VERSION = 1
BEEF9_BYTES = 1472 * 2  # 2944 B

STYLE_MAP = {**STYLE_TAGS, "CLASN": 15, "LCLASN": 15, "LIKE709": 12}
STYLE_NAME_BY_ID = {
    0: "NONE", 1: "STD", 2: "VIVD", 3: "NAT", 4: "FLAT", 5: "LAND", 6: "PORT",
    7: "MONO", 8: "LMONO", 9: "LMONOD", 10: "CNED", 11: "CNEV", 12: "709L",
    13: "VLOG", 14: "HLG", 15: "CLASN",
}

GLOW_MODES = {"off": 0, "mist": 1, "halation": 2, "both": 3}
GLOW_NAMES = {0: "off", 1: "mist", 2: "halation", 3: "both"}
RAD_MODES = {"small": 0, "med": 1, "medium": 1, "large": 2}
RAD_NAMES = {0: "small", 1: "med", 2: "large"}
GRAIN_MODES = {"off": 0, "fine": 1, "med": 2, "medium": 2, "coarse": 3}
GRAIN_NAMES = {0: "off", 1: "fine", 2: "med", 3: "coarse"}
GPROF_MODES = {"neg": 0, "negative": 0, "slide": 1, "push": 2, "bw": 2, "custom": 3}
GPROF_NAMES = {0: "neg", 1: "slide", 2: "push", 3: "custom"}

DEFAULT_CURVES = {
    0: [24, 118, 215, 255, 228, 168, 102, 48, 10],  # NEG
    1: [32, 185, 255, 210, 140,  76,  32, 10,  0],  # SLIDE
    2: [42, 160, 240, 255, 248, 205, 142, 76, 22],  # PUSH
}


def encode_optics(opt: dict) -> bytes:
    glow_mode = GLOW_MODES.get(str(opt.get("glow", "off")).lower(), int(opt.get("glow", 0)) if str(opt.get("glow", "")).isdigit() else 0)
    glow_str = max(0, min(100, int(opt.get("glow_str", 35))))
    glow_rad = RAD_MODES.get(str(opt.get("glow_rad", "med")).lower(), 1)
    glow_thr = max(0, min(100, int(opt.get("glow_thr", 60))))
    grain_mode = GRAIN_MODES.get(str(opt.get("grain", "off")).lower(), 0)
    grain_str = max(0, min(100, int(opt.get("grain_str", 30))))
    grain_chroma = 1 if opt.get("grain_chroma", False) else 0

    custom_luma = opt.get("grain_luma")
    if custom_luma and len(custom_luma) == 9:
        grain_prof = 3
        luma9 = [max(0, min(255, int(round(x)))) for x in custom_luma]
    else:
        grain_prof = GPROF_MODES.get(str(opt.get("grain_profile", "neg")).lower(), 0)
        luma9 = DEFAULT_CURVES.get(grain_prof, DEFAULT_CURVES[0])

    return struct.pack(
        "<8B9B3B",
        glow_mode, glow_str, glow_rad, glow_thr,
        grain_mode, grain_str, grain_prof, grain_chroma,
        *luma9,
        0, 0, 0,
    )


def load_lut_payload(spec: dict, base_dir: Path, default_grid: int) -> tuple[int, bytes, bytes, int]:
    """Return (grid, beef9_bytes, ycbcr_bytes, detected_style_id)."""
    lut_ref = spec.get("s1l") or spec.get("cube") or spec.get("lut")
    if not lut_ref:
        return 0, b"", b"", 0
    p = Path(lut_ref)
    if not p.is_absolute():
        p = base_dir / p
    if p.suffix.lower() == ".s1l":
        raw = p.read_bytes()
        magic, ver, flags, crc, _title, res = struct.unpack("<IIII24s24s", raw[:64])
        assert magic == S1L_MAGIC and ver == S1L_VERSION, f"Invalid .S1L: {p}"
        payload = raw[64:]
        assert (zlib.crc32(payload) & 0xFFFFFFFF) == crc, f"CRC mismatch: {p}"
        grid = 33 if (flags & 0x04) else 17
        beef9 = payload[:BEEF9_BYTES]
        ycbcr = payload[BEEF9_BYTES:]
        return grid, beef9, ycbcr, res[23]
    src_grid, vals, _t, style_id = parse_cube(p)
    grid = int(spec.get("grid", default_grid))
    s1l = bake_s1l_bytes(src_grid, vals, spec.get("title", p.stem), style_id, out_grid=grid)
    payload = s1l[64:]
    return grid, payload[:BEEF9_BYTES], payload[BEEF9_BYTES:], style_id


def pack_film_manifest(manifest_path: Path, out_s1f: Path | None, out_ini_dir: Path | None,
                       default_grid: int = 17, ini_name: str = "FILMS.INI") -> None:
    cfg = json.loads(manifest_path.read_text(encoding="utf-8"))
    pack_title = str(cfg.get("pack_title", manifest_path.stem))[:23]
    stocks = cfg["films"]
    assert 1 <= len(stocks) <= 64, f"Pack must contain 1..64 films, got {len(stocks)}"
    base_dir = manifest_path.parent

    hdr_size = 64
    rec_size = 96
    data_off = hdr_size + len(stocks) * rec_size
    recs_bytes = bytearray()
    data_blob = bytearray()
    ini_lines = [f"# Lutista+ Film Simulation Pack: {pack_title}", ""]

    if out_ini_dir:
        out_ini_dir.mkdir(parents=True, exist_ok=True)

    for idx, st in enumerate(stocks):
        title = str(st["title"])[:23]
        grid, beef9, ycbcr, det_style = load_lut_payload(st, base_dir, default_grid)
        style_raw = st.get("style", "")
        style_id = STYLE_MAP.get(str(style_raw).upper(), det_style) if style_raw else det_style
        strength = max(0, min(100, int(st.get("strength", 100))))
        opt = st.get("optics", st)
        opt_bytes = encode_optics(opt)

        flags = 0x02  # has optics
        beef_off = 0
        ycbcr_off = 0
        ycbcr_bytes = 0
        data_crc = 0
        if grid in (17, 33):
            flags |= 0x01
            beef_off = data_off + len(data_blob)
            data_blob.extend(beef9)
            ycbcr_off = data_off + len(data_blob)
            data_blob.extend(ycbcr)
            ycbcr_bytes = len(ycbcr)
            data_crc = zlib.crc32(beef9 + ycbcr) & 0xFFFFFFFF

        title_b = title.encode("utf-8")[:23].ljust(24, b"\x00")
        rec = struct.pack(
            "<24s4B20s4I32s",
            title_b, style_id & 0xFF, strength, grid, flags,
            opt_bytes,
            beef_off, ycbcr_off, ycbcr_bytes, data_crc,
            b"\x00" * 32,
        )
        assert len(rec) == rec_size
        recs_bytes.extend(rec)

        if out_ini_dir:
            s1l_fname = ""
            if grid in (17, 33):
                stem = str(st.get("short_id", f"F{idx + 1:02d}")).upper()[:8]
                s1l_fname = f"{stem}.S1L"
                s1l_flags = 0x01 | (0x04 if grid == 33 else 0x02)
                s1l_res = bytearray(24)
                s1l_res[23] = style_id & 0xFF
                s1l_hdr = struct.pack("<IIII24s24s", S1L_MAGIC, S1L_VERSION, s1l_flags, data_crc,
                                      title_b, bytes(s1l_res))
                (out_ini_dir / s1l_fname).write_bytes(s1l_hdr + beef9 + ycbcr)

            gm, gs, gr, gt, grm, grs, grp, grc = struct.unpack("<8B", opt_bytes[:8])
            luma9 = list(opt_bytes[8:17])
            ini_lines.append(f"[{title}]")
            if s1l_fname:
                ini_lines.append(f"lut={s1l_fname}")
            if style_id:
                ini_lines.append(f"style={STYLE_NAME_BY_ID.get(style_id, 'STD')}")
            ini_lines.append(f"strength={strength}")
            ini_lines.append(f"glow={GLOW_NAMES.get(gm, 'off')}")
            ini_lines.append(f"glow_str={gs}")
            ini_lines.append(f"glow_rad={RAD_NAMES.get(gr, 'med')}")
            ini_lines.append(f"glow_thr={gt}")
            ini_lines.append(f"grain={GRAIN_NAMES.get(grm, 'off')}")
            ini_lines.append(f"grain_str={grs}")
            if grp == 3:
                ini_lines.append("grain_luma=" + ",".join(str(x) for x in luma9))
            else:
                ini_lines.append(f"grain_profile={GPROF_NAMES.get(grp, 'neg')}")
            ini_lines.append(f"grain_chroma={grc}")
            ini_lines.append("")

    if out_s1f:
        out_s1f.parent.mkdir(parents=True, exist_ok=True)
        rec_crc = zlib.crc32(recs_bytes) & 0xFFFFFFFF
        pt_b = pack_title.encode("utf-8")[:23].ljust(24, b"\x00")
        hdr = struct.pack("<IHHII24s24s", S1F_MAGIC, S1F_VERSION, len(stocks), 0, rec_crc, pt_b, b"\x00" * 24)
        assert len(hdr) == hdr_size
        out_s1f.write_bytes(hdr + recs_bytes + data_blob)
        print(f"[OK] Packed .S1F -> {out_s1f} ({len(stocks)} films, {out_s1f.stat().st_size:,} B)")

    if out_ini_dir:
        ini_path = out_ini_dir / ini_name
        ini_path.write_text("\n".join(ini_lines), encoding="utf-8")
        print(f"[OK] Exported .INI+.S1L -> {ini_path} ({len(stocks)} films)")


def main() -> None:
    ap = argparse.ArgumentParser(description="Build Lutista+ .S1F & .INI+.S1L Film Simulation packs")
    ap.add_argument("manifest", type=Path, help="JSON film pack manifest")
    ap.add_argument("--out-s1f", type=Path, help="Output binary .S1F pack path")
    ap.add_argument("--out-ini-dir", type=Path, help="Output directory for .INI + .S1L editable pack")
    ap.add_argument("--ini-name", default="FILMS.INI", help="Output .INI filename (8.3 recommended)")
    ap.add_argument("--grid", type=int, choices=(17, 33), default=17, help="Default LUT grid (17 or 33)")
    args = ap.parse_args()
    if not args.out_s1f and not args.out_ini_dir:
        ap.error("Specify --out-s1f and/or --out-ini-dir")
    pack_film_manifest(args.manifest, args.out_s1f, args.out_ini_dir, args.grid, args.ini_name)


if __name__ == "__main__":
    main()
