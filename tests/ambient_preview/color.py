"""MC892: compare real scanout, creative ownership and pre-encode stills."""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
SCENE = Path(__file__).with_suffix(".h")


def need(ok, why):
    if not ok:
        raise ValueError(why)


def replay(suite, out):
    out.mkdir(parents=True, exist_ok=False)
    # The runner requires disjoint input and output directories, including
    # for a local worktree under out/. Only its ABI includes need staging.
    src, card = out/"source", out/"virtual"
    shutil.copytree(ROOT/"firmware/abi", src/"firmware/abi")
    shutil.copytree(ROOT/"out/sd_card", card)
    pack = card/"LUTISTA/FILM/REPLAY.S1F"
    pack.parent.mkdir()
    shutil.copyfile(suite/"film_sample.json", src/"film_sample.json")
    for sample in ("KODAK23.S1L", "VLOG709.CUB"):
        shutil.copyfile(card/"LUT"/sample, src/sample)
    subprocess.run([sys.executable, "-B", ROOT/"tools/pack_film.py",
                    src/"film_sample.json", "--out-s1f", pack], check=True)
    # Only observe addresses from the ELFs checked against this package.
    header = ""
    for stem, symbols in (
        ("S1_DK", {"AVIO_OWNER":"s_active_idx", "PHOTO_GEN":"s_cfg_gen"}),
        ("LUT", {"LUT_HANDLE":"s_avio_h"}),
        ("TOOLS", {"MON_HANDLE":"s_mon_avio_h", "AMBIENT_TAG":"s_amb_tag"}),
    ):
        nm = subprocess.check_output(["arm-none-eabi-nm", "-an", ROOT/f"build/{stem}.elf"], text=True)
        for macro, symbol in symbols.items():
            addr, = re.findall(r"^([0-9a-f]+) [bd] "+symbol+"$", nm, re.M)
            header += f"#define {macro} 0x{addr}u\n"
    scene = out/"color.h"
    scene.write_text(header+SCENE.read_text())
    names = re.findall(r'"((?:lut|film)-[a-z-]+|stock|ei-only|ambient-only|fc-alone|off)"', scene.read_text())
    subprocess.run([sys.executable, "-B", suite/"run.py", "--source", src, "--build", ROOT/"build",
                    "--package", card, "--out", out/"qemu", "--scene", scene, "--frames", ",".join(names),
                    "--lv-exposure", "--hotshoe", "cycle", "--require-zero-sync-kv"],
                   env=dict(os.environ, S1_NAND_ALLOW_WRITE="0"), check=True)


def verify(out, expect_flash):
    path = out/"qemu"
    report = json.loads((path/"report.json").read_text())
    frames, metrics = report["frames"], report["guest_metrics"]
    need(report["verdict"] == "PASS" and report["skin"] == "builtin" and
         ("FLASH.S1P" in report["enabled"]) == expect_flash and
         {"LUT.S1P", "TOOLS.S1P"}.issubset(report["enabled"]) and
         not any(report["synchronous_kv"].values()), "package")
    need(hashlib.sha256((out/"color.h").read_bytes()).hexdigest() == report["scene_sha256"], "wrong scene")
    shoe = json.loads((path/"shoe-receipt.json").read_text())
    need(shoe["simulated"] and shoe["tx_bytes"] and shoe["rx_bytes"] and
         metrics["shoe session"] == metrics["shoe status"] == [2, 0], "no digital ready/disconnect")
    events = json.loads((path/"native-lcd-trace.json").read_text())["events"]
    banks = {e["sequence"]:base64.b64decode(e["banks"], validate=True)
             for e in events if e["kind"] == "upload"}
    queued = re.findall(r"^EXPECT_PORT ([a-f0-9]{5832})$", (path/"guest.log").read_text(), re.M)
    need(list(banks.values()) == list(map(bytes.fromhex, queued)), "ARM table != native AVIO upload")

    live = [n for n, f in frames.items() if not f["mode"]]
    lut, = metrics["monitor LUT handle"]
    monitor, = metrics["monitor TOOLS handle"]
    obs = {n:{k:metrics["monitor "+k][i] for k in ("owner", "tag", "generation", "source")}
           for i, n in enumerate(live)}
    pixels = {}
    for n, f in frames.items():
        png = path/(n+".png")
        with Image.open(png) as im:
            need(im.size == (1024,682) and hashlib.sha256(png.read_bytes()).hexdigest() == f["png_sha256"], n)
        if n not in obs:
            continue
        c = f["lv"]
        need(c["input_sha256"] == report["reference_sha256"] and not c["changed_offsets"] and
             (c["av"],c["iso_code"]) == (1024,5), n+": stock input or controls changed")
        digest = f["plane_sha256"]
        data = (path/"planes"/(digest+".rgb")).read_bytes()
        need(hashlib.sha256(data).hexdigest() == digest, n+": scanout mismatch")
        pixels[n] = np.frombuffer(data, np.uint8).reshape(682*1024, 3)
        owner = (0xffffffff if n in ("stock","off","film-ei-zero") else
                 monitor if n in ("film-fc","film-ei-plus","ei-only","ambient-only","fc-alone") else lut)
        need(obs[n]["owner"] == owner and f["lut_used"] == (owner != 0xffffffff), n+": wrong owner")
        obs[n].update(plane=digest, mean=round(float(pixels[n].mean()), 3), bank=f["native_bank_sequence"])

    def same(a, *others):
        for b in others:
            need(np.array_equal(pixels[a], pixels[b]), f"{a} != {b}")

    same("stock", "film-ei-zero", "off")
    same("film-ei-plus", "ei-only")
    need(obs["ei-only"]["tag"] == 0 and obs["ambient-only"]["tag"] == 0x520c and
         obs["ei-only"]["plane"] != obs["ambient-only"]["plane"],
         "EI priority lost or ambient reused the EI shoulder")
    same("lut-plus", "lut-flash")
    same("film-plus", "film-resumed", "film-return", "film-no-flash", "film-stalled")
    for n in ("film-half", "film-full"):
        same(n, "film-plus" if obs[n]["tag"] else "film-original")
    same("film-fc", "fc-alone")
    need(obs["film-fc"]["plane"] != obs["ambient-only"]["plane"], "missing false color")
    need(frames["film-restored"]["submissions"] == frames["film-stalled"]["submissions"] + 1,
         "explicit OFF did not recover LCD alone")
    need([frames[n]["lv"]["flash"] for n in ("lut-plus","lut-flash","film-plus","film-no-flash")]
         == [4,6,6,4], "lost accessory comparison")
    for look, title in (("lut", "Mono HiContrast"), ("film", "Sample 17")):
        need(any(title in t for t in frames[look+"-picker"]["text"]), look+": missing picker")
        original, minus, zero, plus, off = [look+"-"+s for s in ("original","minus","zero","plus","restored")]
        same(original, zero, off)
        same(plus, look+"-stable")
        need(obs[original]["tag"] == obs[off]["tag"] == 0, look+": active after OFF")
        need(obs[plus]["bank"] == obs[look+"-stable"]["bank"], look+": stationary re-upload")
        need(obs[original]["bank"] == obs[zero]["bank"], look+": zero uploaded a table")
        need(obs[minus]["mean"] < obs[zero]["mean"] < obs[plus]["mean"], look+": incorrect exposure")
        for n, step in ((minus,-3), (zero,0), (plus,3)):
            tag = obs[n]["tag"]
            need(tag >> 8 in (0x51, 0x52) and (tag & 255)-9 == step == frames[n]["lv"]["native_thirds"],
                 n+": wrong input")
        for n in live:
            if n.startswith(look+"-"):
                need(obs[n]["source"] == obs[original]["source"] != 0 and
                     obs[n]["generation"] == obs[original]["generation"], n+": recipe changed")
        delta = int(np.any(pixels[plus] != pixels["ambient-only"], axis=1).sum())
        need(delta > 1000, look+": lost color transform")
        obs[plus]["different_from_ambient_only"] = delta
    same("film-original", "film-back-zero")
    need(np.all(pixels["lut-plus"] == pixels["lut-plus"][:, :1]), "monochrome lost")
    crc = metrics["monitor photo CRC"]
    need(metrics["monitor photo tag"] == [obs[n]["tag"] for n in
         ("lut-original","lut-plus","film-original","film-plus","ambient-only")], "wrong shot phase")
    need(metrics["monitor photo active"] == [1,1,1,1,0] and crc[0] == crc[1] and crc[2] == crc[3] and
         len(set(crc)) == 3 and metrics["monitor photo equal bytes"] == [1571520]*3, "CDU mismatch")
    result = dict(verdict="PASS", live=obs, photo_crc32=[f"{v:08x}" for v in crc],
                  guest_nv16_equal_bytes=metrics["monitor photo equal bytes"], hardware=report["hardware"])
    (out/"color.json").write_text(json.dumps(result, indent=2)+"\n")
    print(f"PASS {len(frames)} frames, creative owner, digital shoe, guarded NV16 -> {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite", type=Path, help="MC892 runner directory; omit to verify existing results")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--with-flash", action="store_true",
                        help="require the optional FLASH plugin as well as the digital shoe simulation")
    opts = parser.parse_args()
    if opts.suite:
        replay(opts.suite.resolve(), opts.out.resolve())
    verify(opts.out.resolve(), opts.with_flash)
