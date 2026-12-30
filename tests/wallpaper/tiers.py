"""Run or inspect one focused background replay. No card or camera access."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).parent


def series(key, n=12):
    return [f"{key}-{i:02d}" for i in range(n)]


SHOT = (["cold"] + series("a") + ["before", "back", "full", "held"] +
        series("b") + ["after", "closed", "second", "progress", "third"] +
        series("c") + ["park", "reclaimed", "fourth"] + series("d") + ["retired"])
PRESSURE = series("a", 13) + series("b", 13) + ["closed", "reopen", "record"]
SCENES = {
    "shot": ("shutter.h", SHOT, []),
    "early": ("detail_pressure.h", PRESSURE, ["--image-pool-kib", "58"]),
    "late": ("detail_pressure.h", PRESSURE, ["--image-draw-pool-kib", "1536"]),
    "invalid": ("detail_invalid.h", ["cold", "invalid", "stable", "exit"], []),
}


def require(ok, why):
    if not ok:
        raise ValueError(why)


def check(out, case):
    src, names, _ = SCENES[case]
    report = json.loads((out/"report.json").read_text())
    frames = report["frames"]
    require(report["verdict"] == "PASS" and report["skin"] == "stock", "incomplete run")
    require(report["scene_sha256"] == hashlib.sha256((HERE/src).read_bytes()).hexdigest(),
            "scene differs from the captured run")
    require(list(frames) == names and not any(report["synchronous_kv"].values()),
            "unexpected labels or synchronous writes")
    for name, frame in frames.items():
        path = out/(name+".png")
        with Image.open(path) as im:
            require(im.size == (1024,682) and im.format == "PNG" and
                    hashlib.sha256(path.read_bytes()).hexdigest() == frame["png_sha256"], name)
    ops = {k: v["images"] for k, v in frames.items()}
    sizes = [(a["width"], a["height"], a["error"]) for frame in frames.values()
             for a in frame.get("image_allocations", [])]
    errors = [name for name, op in ops.items() if op["rejected"]]
    if case == "invalid":
        require(not sizes and not any(any(o.values()) for o in ops.values()), "used invalid image")
        require(frames["invalid"]["png_sha256"] == frames["stable"]["png_sha256"],
                "unstable fallback")
    elif case == "shot":
        require(not errors and len(sizes) == 5, "unexpected allocation or retry")
        dims = sizes[0]
        require(dims in ((1024,512,0), (512,341,0)) and all(i == dims for i in sizes),
                "unexpected size or downgrade")
        budget = (32,1048576) if dims[0] == 1024 else (22,698368)
        for group in "abcd":
            actual = tuple(sum(ops[k][key] for k in series(group)) for key in ("upload","bytes"))
            require(actual == budget, f"upload {group} {actual}")
        for name in ("full", "second", "third", "fourth", "retired"):
            require(ops[name]["destroy"] == 1 and not ops[name]["upload"], "not released "+name)
        require(not any(ops["held"].values()), "still processing during capture")
        for name in ("before", "after", "c-11", "reclaimed", "d-11"):
            require(ops[name]["draw"] == 1 and not ops[name]["upload"] and
                    frames[name]["png_sha256"] == frames["before"]["png_sha256"], "restore "+name)
    else:
        oom = 0x1002
        if case == "late":
            require(sizes == [(1024,512,0),(32,512,0)] and errors == ["b-00"],
                    "expected one draw-time allocation failure")
        else:
            require(sizes == [(1024,512,oom),(32,512,0)] and errors == ["a-00"],
                    "unexpected pressure steps")
        for key in ("b-12","reopen"):
            require(ops[key]["draw"] == ops[key]["upload"] == 32 and
                    ops[key]["bytes"] == 1048576 and not ops[key]["create"],
                    "missing columns "+key)
        require(frames["b-12"]["png_sha256"] == frames["reopen"]["png_sha256"] and
                ops["record"]["destroy"] == 1, "pressure recovery")
    print("PASS", case, len(names), "frames")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case", choices=SCENES)
    parser.add_argument("out", type=Path)
    parser.add_argument("--runner", type=Path, help="mc892_lutista/run.py, omit to inspect a previous run")
    parser.add_argument("--package", type=Path, help="local virtual package with UI_STOCK and test file")
    args = parser.parse_args()
    scene, names, options = SCENES[args.case]
    if args.runner:
        if not args.package:
            parser.error("--runner requires --package")
        subprocess.run([sys.executable, "-B", str(args.runner), "--source", str(ROOT),
                        "--build", str(ROOT/"build"), "--package", str(args.package),
                        "--image-wire", "--require-zero-sync-kv", "--scene", str(HERE/scene),
                        "--frames", ",".join(names), "--out", str(args.out), *options], check=True)
    check(args.out, args.case)


if __name__ == "__main__":
    main()
