#!/usr/bin/env python3
"""Read-only MENUBG.S1B inspection and optional byte-for-byte readback."""
import argparse
import hashlib
from pathlib import Path
import struct
import zlib


def check_strips(data):
    """Independently bound all 128 strips before announcing a usable v4."""
    if not 128 * 832 <= len(data) <= 128 * 3136:
        raise ValueError("高清背景总长超出范围，请从原图重新导出")
    sizes = (3, 10, 12, 16)
    counts = tuple(sum(sizes[(tag >> i) & 3] for i in (0, 2, 4, 6))
                   for tag in range(256))
    pos = 0
    for row in range(128):
        tags = data[pos:pos+64]
        length = 64 + sum(counts[t] for t in tags)
        if len(tags) != 64 or length > 3136 or pos + length > len(data):
            raise ValueError(f"第 {row+1} 组压缩数据无效，请重新导出")
        pos += length
    if pos != len(data):
        raise ValueError("高清背景末尾有多余数据，请重新导出")


def inspect(path):
    if path.name.upper() != "MENUBG.S1B" or path.is_symlink() or not path.is_file():
        raise ValueError("请选择实际的 MENUBG.S1B 文件，去掉浏览器添加的编号")
    with path.open("rb") as stream:
        data = stream.read(698385)
    if not 16 <= len(data) <= 698384 or data[:4] != b"S1MB":
        raise ValueError("格式或长度不符，请重新导出完整的 S1MB 文件")
    payload = memoryview(data)[16:]
    version = data[4]
    if version == 1:
        w, h, flags, checksum, reserved = struct.unpack_from("<3BII", data, 5)
        if (w, h, flags, reserved, len(payload)) != (12, 8, 0, 0, 288) or max(payload) > 32:
            raise ValueError("旧版色块尺寸、参数或亮度无效")
        label = "旧版色块"
    elif version in (2, 3):
        fmt, w, h, reserved, checksum = struct.unpack_from("<BHHHI", data, 5)
        if (w, h, fmt, reserved, len(payload)) != (512, 341, 1, 0, 698368):
            raise ValueError("请使用 512×341 的相机背景格式")
        if min(payload[::4]) != 255 or (version == 2 and any(max(payload[i::4]) > 88 for i in (1, 2, 3))):
            raise ValueError("像素透明度或暗版亮度无效")
        label = "亮版" if version == 3 else "暗版"
    elif version == 4:
        fmt, w, h, reserved, checksum = struct.unpack_from("<BHHHI", data, 5)
        if (fmt, w, h, reserved) != (2, 1024, 512, 0):
            raise ValueError("精细版格式或尺寸不符，请选择 1024×512 的 v4")
        check_strips(payload)
        ram = ((len(payload) + 63) // 64) * 64 + 33344
        label = f"精细压缩（机内缓存 {ram} B，铺满 1024×682 背屏）"
    else:
        raise ValueError("不支持该背景版本，请使用配套工具")
    if zlib.crc32(payload) != checksum:
        raise ValueError("CRC32 不符，检查传输是否完成并从源文件重新复制")
    return data, f"S1MB v{version} {label} {w}×{h}  {len(data)} B  CRC32 {checksum:08x}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file", type=Path)
    parser.add_argument("--compare", type=Path, help="compare against the local source S1B")
    args = parser.parse_args()
    try:
        data, info = inspect(args.file)
        if args.compare and data != inspect(args.compare)[0]:
            raise ValueError("两份背景都可读取，但内容不同，请核对所选版本和启动卡")
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{exc}\n")
    print(info)
    print("SHA256", hashlib.sha256(data).hexdigest())
    if args.compare:
        print("两份文件逐字节一致")


if __name__ == "__main__":
    main()
