"""Focused MC892 test. Only virtual light, lens limits and dial inputs differ."""
from hashlib import sha256
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

import numpy as np
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
DIALS = dict(zero=(1792,428,13,1538), shutter=(1536,428,13,1538),
             aperture=(1792,684,13,1538), iso=(1792,428,16,1538),
             light=(1792,428,13,1794), dark=(1792,428,13,1026))


def scene():
    # This virtual lens opens to the aperture in the field observation.
    base = Path(__file__).with_name("scene.h").read_text().split("static void run_scene")[0]
    base = base.replace(",512,2048);", ",428,2048);")

    def sweep(prefix):
        return "".join(f'    shot({tv},{av},{iso},{light}); scene_frame("{prefix}-{n}",main_swap,0);\n'
                       for n,(tv,av,iso,light) in DIALS.items()) + "    shot(1792,428,13,1538);\n"

    return base + """
static void shot(int tv, int av, int iso, int light) {
    if ((int16_t)H(LV_TV)!=tv) V1(0x4e2e0a,tv);
    if (H(LV_AV)!=av) V1(0x4e2ccc,av);
    if (B(S1_RAM_ISO_CODE)!=iso) V1(S1_FW_SET_ISO,iso);
    lv_light(light,1);
    lv_turn(18);
    REQUIRE(B(LV_RX+25)==iso && H(LV_RX+572)==av && H(LV_RX+574)==tv);
}
static void run_scene(void) {
    cp_setup(); cp_camera(1792,428,13,0,0,0);
""" + sweep("body") + """
    scene_open(); lv_turn(4);
    cp_key(CP_RIGHT); cp_key(CP_RIGHT); cp_key(CP_SET); cp_key(CP_SET);
    cp_key(CP_DOWN); cp_key(CP_DOWN); cp_key(CP_SET);
    cp_switch(0); cp_key(CP_DOWN);
    const S1UiItem *items[12];
    REQUIRE(host->items(items,12)>=7);
    const S1UiItem *trim=items[host->cursor()];
    REQUIRE(trim->type==S1_UI_INT && trim->persist_id==30);
    scene_frame("initial",main_swap,0);
    cp_key(CP_DOWN); cp_key(CP_SET); cp_key(CP_UP);
    REQUIRE(!*trim->u.num.val);
    scene_frame("reset",main_swap,0);
    cp_key(CP_HALF); lv_turn(10);
""" + sweep("neutral") + """
    scene_open(); lv_turn(5);
    scene_key(1,2); scene_key(1,2);
    REQUIRE(*trim->u.num.val==333); scene_frame("trim",main_swap,0);
    scene_key(1,8); REQUIRE(*trim->u.num.val==354); scene_frame("fine",main_swap,0);
    cp_key(CP_HALF); lv_turn(12); shot(1792,428,13,1538);
    scene_frame("fine-above",main_swap,0);
    scene_open(); lv_turn(5);
    scene_key(1,4); scene_key(1,4); REQUIRE(*trim->u.num.val==313);
    cp_key(CP_HALF); lv_turn(12); shot(1792,428,13,1538);
    scene_frame("fine-below",main_swap,0);
    scene_open(); lv_turn(5);
    scene_key(1,8); REQUIRE(*trim->u.num.val==333);
    scene_key(1,2); REQUIRE(*trim->u.num.val==500); scene_frame("coarse",main_swap,0);
    scene_key(1,1); REQUIRE(*trim->u.num.val==333);
    cp_key(CP_HALF); lv_turn(12);
""" + sweep("smooth") + """
    B(0x026d1e1cu)=1; lv_flash_mode(4,2); lv_turn(10);
""" + sweep("flash") + """
    REQUIRE(!kv_writes && !kv_creates);
}
"""


def check(folder):
    report = json.loads((folder/"report.json").read_text())
    assert report["verdict"] == "PASS" and not any(report["synchronous_kv"].values())
    assert report["scene_sha256"] == sha256(scene().encode()).hexdigest()
    frames = report["frames"]
    for key,expected in (("trim","+0.333 EV"),("fine","+0.354 EV"),("coarse","+0.500 EV")):
        assert expected in frames[key]["text"], key

    def pixels(name):
        f = frames[name]
        path = folder/(name+".png")
        assert sha256(path.read_bytes()).hexdigest() == f["png_sha256"]
        with Image.open(path) as im:
            assert im.size == (1024,682) and im.mode == "RGB"
        data = (folder/"planes"/(f["plane_sha256"]+".rgb")).read_bytes()
        assert sha256(data).hexdigest() == f["plane_sha256"]
        return np.frombuffer(data, np.uint8).astype(np.int16)

    stats = {}
    for n,(tv,av,iso,light) in DIALS.items():
        keys = [prefix+"-"+n for prefix in ("body","neutral","smooth","flash")]
        for k,cp,cmd in zip(keys,(1,0,0,0),(4,4,4,6)):
            lv = frames[k]["lv"]
            assert (lv["tv"],lv["av"],lv["iso_code"],lv["ev100_q8"]) == (tv,av,iso,light)
            assert lv["cp_received"] == lv["cp_sent"] == lv["cp_saved"] == cp
            assert not lv["changed_offsets"] and lv["flash"] == lv["flash_ae"] == cmd
            assert lv["reference"]["auto_gain_q8"] == -85 and lv["reference"]["simulated"] == bool(cp)
        body,neutral,smooth,flash = map(pixels,keys)
        assert np.array_equal(smooth,flash)
        a,b = (float(np.abs(im-body).mean()) for im in (neutral,smooth))
        assert b < a and b < 2, n
        stats[n] = dict(neutral=a,trim=b)
    # Use the underlying scene planes. The numeric labels alone do not
    # establish that a one-detent change reached the display pipeline.
    steps = ("fine-below","smooth-zero","fine-above")
    for key in steps:
        lv = frames[key]["lv"]
        assert (lv["tv"],lv["av"],lv["iso_code"],lv["ev100_q8"]) == DIALS["zero"]
        assert not lv["changed_offsets"] and not lv["reference"]["simulated"]
    means = [float(pixels(k).mean()) for k in steps]
    assert means[0] < means[1] < means[2], means
    (folder/"fine-adjustment.json").write_text(json.dumps(dict(zip(steps,means)),indent=2)+"\n")
    (folder/"calibration.json").write_text(json.dumps(stats,indent=2)+"\n")
    print("PASS virtual -85/256 EV auto gain only, physical ISP unknown")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--suite",type=Path)
    parser.add_argument("--package",type=Path,help="virtual package with UI_STOCK enabled")
    parser.add_argument("--out",type=Path,required=True)
    opt = parser.parse_args()
    if opt.suite:
        if not opt.package:
            parser.error("--suite requires --package")
        opt.out.mkdir(parents=True,exist_ok=False)
        path = opt.out/"calibration.h"
        path.write_text(scene())
        labels = re.findall(r'scene_frame\("([a-z-]+)"',scene())
        subprocess.run([sys.executable,"-B",opt.suite/"run.py","--source",ROOT,
                        "--package",opt.package,"--build",ROOT/"build","--scene",path,
                        "--frames",",".join(labels),"--out",opt.out/"qemu","--image-wire",
                        "--lv-exposure","--lv-reference","--lv-open-gain-q8=-85","--require-zero-sync-kv"],
                       check=True)
    check(opt.out/"qemu")
