#!/usr/bin/env python3
"""Convert one selected photo to a bounded Lutista+ UI_STOCK background."""
import argparse
import io
from pathlib import Path
import struct
import warnings
import zlib

from PIL import Image, ImageCms, ImageOps

GRID = (12, 8)
LCD = (1024, 682)
MAX_CHANNEL = 32
PHOTO = (512, 341)
PHOTO_MAX = 88
MAX_BYTES = 32 * 1024 * 1024
MAX_PIXELS = 24_000_000


def decode(source):
    if not source.is_file() or source.is_symlink():
        raise ValueError("source must be an explicit regular image file")
    with source.open("rb") as f:
        raw = f.read(MAX_BYTES + 1)
    if len(raw) > MAX_BYTES:
        raise ValueError("source exceeds 32 MiB")
    with warnings.catch_warnings():
        warnings.simplefilter("error", Image.DecompressionBombWarning)
        with Image.open(io.BytesIO(raw), formats=["PNG", "JPEG", "WEBP"]) as original:
            if original.width * original.height > MAX_PIXELS or getattr(original, "n_frames", 1) != 1:
                raise ValueError("source must be one image up to 24 million pixels")
            oriented = ImageOps.exif_transpose(original)
            icc = oriented.info.get("icc_profile")
            rgba = oriented.convert("RGBA")
            if icc:
                color = oriented if oriented.mode in ("CMYK", "L", "RGB") else (
                    oriented.getchannel("L") if oriented.mode == "LA" else rgba.convert("RGB"))
                srgb = ImageCms.profileToProfile(color, ImageCms.ImageCmsProfile(io.BytesIO(icc)),
                                                ImageCms.createProfile("sRGB"), outputMode="RGB")
                srgb.putalpha(rgba.getchannel("A"))
                rgba = srgb
            return Image.alpha_composite(Image.new("RGBA", rgba.size, (0, 0, 0, 255)), rgba).convert("RGB")


def pack_legacy(im):
    # Crop to the LCD aspect first, then take bounded, area-averaged cells.
    lcd = ImageOps.fit(im, LCD, method=Image.Resampling.LANCZOS)
    scaled = lcd.resize(GRID, resample=Image.Resampling.BOX).tobytes()
    payload = bytes(1 + (x * (MAX_CHANNEL - 1) + 127) // 255 for x in scaled)
    return struct.pack("<4s4BII", b"S1MB", 1, *GRID, 0, zlib.crc32(payload), 0) + payload


def pack(im, legacy=False, bright=False):
    if legacy and bright:
        raise ValueError("bright requires a photo")
    if legacy:
        return pack_legacy(im)
    photo = ImageOps.fit(im, PHOTO, method=Image.Resampling.LANCZOS)
    # V3 keeps the full colour range. The renderer can see which rows
    # contain labels and protects those rows, leaving unused space clear.
    if not bright:
        tone = [4 + round((PHOTO_MAX - 4) * (x / 255) ** 0.9) for x in range(256)]
        photo = photo.point(tone * 3)
    r, g, b = ImageOps.flip(photo).split()
    a = Image.new("L", PHOTO, 255)
    # VG_sRGBA_8888 is 0xRRGGBBAA as an integer, not RGBA byte order.
    pixels = Image.merge("RGBA", (a, b, g, r)).tobytes()
    return struct.pack("<4sBBHHHI", b"S1MB", 3 if bright else 2, 1, *PHOTO, 0, zlib.crc32(pixels)) + pixels


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("image", type=Path)
    p.add_argument("output", type=Path, help="a new local file named MENUBG.S1B")
    style = p.add_mutually_exclusive_group()
    style.add_argument("--bright", action="store_true", help="daylight photo with local menu shading (S1MB v3)")
    style.add_argument("--detail", action="store_true", help="1024x512 texture for the 1024x682 panel (requires S1MB v4 core and skin)")
    style.add_argument("--legacy", action="store_true", help="explicitly use the old 12x8 mosaic format")
    args = p.parse_args()
    if args.output.name != "MENUBG.S1B":
        p.error("output must be named MENUBG.S1B")
    try:
        image = decode(args.image)
        if args.detail:
            if __package__:
                from .detail import pack_detail
            else:
                from detail import pack_detail
            blob = pack_detail(image)
        else:
            blob = pack(image, legacy=args.legacy, bright=args.bright)
        with args.output.open("xb") as f:
            f.write(blob)
    except (OSError, ValueError, ImageCms.PyCMSError, Image.DecompressionBombError, Image.DecompressionBombWarning) as err:
        p.exit(1, f"pack: {err}\n")
    print(f"{len(blob)} bytes: {args.output}")


if __name__ == "__main__":
    main()
