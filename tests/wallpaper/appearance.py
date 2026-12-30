#!/usr/bin/env python3
"""Check two UI layouts against the same real guest-generated virtual settings."""
import argparse
import hashlib
import json
import os
import runpy
from pathlib import Path
import shutil
import subprocess
import sys

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
SETUP = "a-1,a-2,a-3,a-4,a-5,a-6,a-7,a-8,a-9,stock-config,next-open,b-1,b-2,b-3,b-4,b-5,b-6,b-7,b-8,b-9,cine-config,cine-picker,cine-clear,cine-plain,c-1,c-2,c-3,c-4,c-5,c-6,c-7,c-8,c-9,cine-background,d-1,d-2,d-3,d-4,d-5,d-6,d-7,d-8,d-9,restored,stock-picker,stock-shade,leave"
RESTORE = "a-1,a-2,a-3,a-4,a-5,a-6,a-7,a-8,a-9,kept-stock,b-1,b-2,b-3,b-4,b-5,b-6,b-7,b-8,b-9,kept-cine"


def need(ok, detail):
    if not ok:
        raise ValueError(detail)


def launch(suite, out, photo):
    need(photo.name == "MENUBG.S1B" and 106512 <= photo.stat().st_size <= 698384 and
         photo.read_bytes()[:6] in (b"S1MB\x03\x01", b"S1MB\x04\x02"),
         "use pack.py --bright or --detail")
    out.mkdir(parents=True, exist_ok=False)
    package = out / "virtual"
    shutil.copytree(ROOT / "out/sd_card", package)
    plug = package / "LUTISTA"
    order = plug / "S1_PLUG.LST"
    raw = order.read_bytes()
    need(raw.count(b"#UI_STOCK.S1P") == 1, "need a fresh, default build")
    order.write_bytes(raw.replace(b"#UI_STOCK.S1P", b"UI_STOCK.S1P"))
    shutil.copyfile(photo, plug / photo.name)
    digest = plug / "SHA256SUMS.txt"
    names = [line[66:] for line in digest.read_text().splitlines()] + ["LUTISTA/MENUBG.S1B"]
    need(all((package / name).resolve().is_relative_to(package) for name in names), "input path")
    digest.write_text("".join(hashlib.sha256((package / name).read_bytes()).hexdigest()
                              + "  " + name + "\n" for name in names))
    args = [sys.executable, "-B", str(suite / "run.py"), "--source", str(ROOT),
            "--build", str(ROOT / "build"), "--package", str(package), "--image-wire",
            "--scene", str(Path(__file__).with_name("appearance.h"))]
    env = dict(os.environ, S1_NAND_ALLOW_WRITE="0")
    subprocess.run(args + ["--frames", SETUP, "--out", str(out/"save"), "--export-test-kv"],
                   check=True, env=env)
    subprocess.run(args + ["--frames", RESTORE, "--out", str(out/"restore"),
                           "--require-zero-sync-kv", "--replay-test-kv", str(out/"save")],
                   check=True, env=env)


def check(out, suite):
    a, b = [json.loads((out / phase / "report.json").read_text()) for phase in ("save", "restore")]
    need(a["verdict"] == b["verdict"] == "PASS" and a["skin"] == b["skin"] == "stock",
         "incomplete ARM run")
    need(a["exported_test_kv"] and a["exported_test_kv"] == b["replayed_test_kv"], "wrong settings")
    need(a["package_sha256"] == b["package_sha256"], "changed package")
    raw = (out / "virtual/LUTISTA/MENUBG.S1B").read_bytes()
    need(hashlib.sha256(raw).hexdigest() == a["package_sha256"]["LUTISTA/MENUBG.S1B"],
         "wallpaper mismatch")
    # Arithmetic reference for the OpenVG bilinear edge convention. Actual
    # images must still come from the captured LCD and match their receipts.
    x, y = np.arange(1024), np.arange(682)
    if raw[4] == 4:
        # Decode independently and reproduce quantization to the native VG image.
        w, h, data = runpy.run_path(str(suite/"system_lcd/wallpaper.py"))["read_background"](raw)
        pixels = np.frombuffer(data, dtype=np.uint8).reshape(h,w,4)[::-1,:,3:0:-1].astype(int)
        limits = np.array([31,63,31])
        native = ((pixels*limits+127)//255*255+limits//2)//limits
        v = np.clip((y+.5)*h/682-.5,0,h-1)
        lo = v.astype(int)
        t = (v-lo)[:,None,None]
        source = np.rint(native[lo]*(1-t)+native[np.minimum(lo+1,h-1)]*t)
    else:
        pixels = np.frombuffer(raw,dtype=np.uint8,offset=16).reshape(341,512,4)[::-1,:,3:0:-1].astype(int)
        h = 3*pixels[:,x//2] + pixels[:,np.clip(x//2 + x%2*2-1, 0, 511)]
        source = (3*h[y//2] + h[np.clip(y//2 + y%2*2-1, 0, 340)] + 8)//16
    results = {}
    for phase, report, labels in [
        ("save", a, {"stock-config":True, "cine-config":False, "cine-clear":True,
                     "stock-shade":False, "restored":True}),
        ("restore", b, {"kept-stock":False, "kept-cine":True})]:
        f = report["frames"]
        for name, clear in labels.items():
            rec = f[name]
            need(rec["images"]["draw"] == 1 and rec["images"]["upload"] == 0,
                 "missing or uncached image " + name)
            path = out / phase / (name + ".png")
            need(hashlib.sha256(path.read_bytes()).hexdigest() == rec["png_sha256"], "changed screenshot")
            with Image.open(path) as src:
                need(src.size == (1024,682) and src.mode == "RGB", name)
                actual = np.asarray(src)
            match = np.all(np.abs(actual-source) <= 1, axis=2)
            if clear:
                need(match.mean() > .76 and min(match[-2:].mean(), match[:, :110].mean(),
                     match[:52].mean(), match[:,-56:].mean()) > .66, "opaque edge " + name)
            else:
                # Check the actual 0x06132790 source-over colour. Whole-frame
                # means also count the white labels and the focus bar, which
                # can outweigh the tint on a dark photo.
                tint = np.array([6, 19, 39])
                expected = np.rint((source * 111 + tint * 144) / 255)
                shaded = np.all(np.abs(actual - expected) <= 2, axis=2)
                need(match.mean() < .25 and shaded.mean() > .76, "missing tint " + name)
            results[name] = round(float(match.mean()), 5)
    need(a["frames"]["cine-plain"]["images"]["draw"] == 0, "background survived Off")
    need(a["frames"]["stock-config"]["rgba_sha256"] == a["frames"]["restored"]["rgba_sha256"],
         "did not restore stock selection")
    print(json.dumps(dict(settings=a["exported_test_kv"], photo_match=results), indent=2))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--suite", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--photo", type=Path, required=True)
    ns = ap.parse_args()
    launch(ns.suite.resolve(), ns.out.resolve(), ns.photo)
    check(ns.out.resolve(), ns.suite.resolve())
