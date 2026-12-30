"""Offline browser smoke test; compare downloaded v3 and v4 images with the CLI."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import sys
import zlib

from PIL import Image
from playwright.sync_api import sync_playwright

TOOL = Path(__file__).resolve().parents[2] / "tools/stock_menu"
NAME = "MENUBG.S1B"


def fixtures(out):
    # Asymmetric gradient, one transparent patch, exact 64 px crop on both sides.
    # No resampling: the browser and Pillow must agree on every output byte.
    im = Image.new("RGBA", (640, 341))
    im.putdata([(42 + x // 3, 232 - y // 2, 255 - (x + y) // 4, 255)
                for y in range(im.height) for x in range(im.width)])
    im.paste((255, 0, 0, 0), (84, 280, 108, 304))
    im.save(out / "wide.png")
    rotated = im.transpose(Image.Transpose.ROTATE_90)
    exif = Image.Exif()
    exif[274] = 6
    rotated.save(out / "portrait.webp", lossless=True, exif=exif)
    rotated.convert("RGB").save(out / "portrait.jpg", exif=exif)
    im.save(out / "motion.png", save_all=True, append_images=[im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)])
    # A 1:1 frame includes soft skies, coloured edges and high entropy
    # blocks. Both offline encoders must agree without resampling.
    fine = Image.new("RGB",(1024,682))
    fine.putdata([((x*19+y*3)%256,(x//4+y//3)%256,(y*29+x//5)%256)
                  if y>326 else (x//8,y//3,177) for y in range(682) for x in range(1024)])
    fine.save(out / "detail.png")
    (out / "compressed").mkdir()
    subprocess.run([sys.executable, "-B", TOOL / "pack.py", "--detail", out / "detail.png",
                    out / "compressed" / NAME], check=True)
    (out / "cli").mkdir()
    subprocess.run([sys.executable, "-B", TOOL / "pack.py", "--bright", out / "wide.png",
                    out / "cli" / NAME], check=True)


def check(browser, out):
    page = browser.new_page(offline=True, viewport={"width": 1280, "height": 900})
    page.set_default_timeout(4000)
    errors = []
    page.on("pageerror", lambda e: errors.append(str(e)))
    page.on("request", lambda r: errors.append(r.url) if not r.url.startswith(("file:", "blob:")) else None)
    page.goto((TOOL / "index.html").as_uri())
    assert page.is_disabled("#save")
    page.screenshot(path=out / "desktop.png", full_page=True)

    def select(name):
        page.set_input_files("#file", out / name)
        page.wait_for_selector("#save:enabled")
        assert "640 × 341" in page.inner_text("#status")

    def download():
        with page.expect_download() as event:
            page.click("#save")
        assert event.value.suggested_filename == NAME
        return event.value

    assert page.input_value("#format")=="4"
    page.set_input_files("#file", out / "detail.png")
    page.wait_for_selector("#save:enabled")
    high=download().path().read_bytes()
    assert high== (out / "compressed" / NAME).read_bytes()
    assert 106512<=len(high)<=401424 and high[:16]==struct.pack("<4sBBHHHI",b"S1MB",4,2,1024,512,0,zlib.crc32(high[16:]))
    page.select_option("#format","3")
    select("wide.png")
    download().save_as(out / NAME)
    data = (out / NAME).read_bytes()
    crc = zlib.crc32(data[16:])
    assert len(data) == 698384 and data[:16] == struct.pack("<4sBBHHHI", b"S1MB", 3, 1, 512, 341, 0, crc)
    assert data == (out / "cli" / NAME).read_bytes()
    page.click("#plus")
    zoomed = download().path().read_bytes()
    assert zoomed != data
    box = page.locator("#crop").bounding_box()
    page.mouse.move(box["x"] + 100, box["y"] + 100)
    page.mouse.down()
    page.mouse.move(box["x"] + 200, box["y"] + 150)
    page.mouse.up()
    assert download().path().read_bytes() != zoomed
    page.select_option("#format","4")
    assert download().path().read_bytes()[:6]==b"S1MB\x04\x02"
    page.select_option("#format","3")
    page.click("#reset")
    assert download().path().read_bytes() == data
    select("portrait.jpg")
    select("portrait.webp")
    assert download().path().read_bytes() == data
    page.set_input_files("#file", out / "motion.png")
    page.wait_for_selector("#status.error")
    assert page.is_disabled("#save") and page.is_hidden("#crop")
    page.set_viewport_size({"width": 360, "height": 800})
    page.reload()
    assert page.evaluate("document.documentElement.scrollWidth <= innerWidth")
    page.screenshot(path=out / "mobile.png", full_page=True)
    assert not errors, errors
    print(f"PASS Chromium {browser.version}, CRC32 {crc:08x}, SHA256 {hashlib.sha256(data).hexdigest()}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path, help="new local evidence directory")
    parser.add_argument("--chromium",help="use an existing local Chromium executable")
    args = parser.parse_args()
    directory = args.out
    directory.mkdir(parents=True)
    fixtures(directory)
    with sync_playwright() as pw, pw.chromium.launch(executable_path=args.chromium) as chromium:
        check(chromium, directory)
