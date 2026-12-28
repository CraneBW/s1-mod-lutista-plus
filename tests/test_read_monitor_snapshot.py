import struct
import zlib

import pytest

from tools.read_monitor_snapshot import read_root

A, B = "S1_UD_A.BIN", "S1_UD_B.BIN"


def config(gen, snap=True):
    value = struct.pack("<4sII36I", b"MS1\0", 156, 3, 13, 2, 46, 0x4f,
                        0x00030101, 1, 0x1001, 0, 12, 0, 0xfb00009b, 0x10000,
                        0, 0, 0, 0, 0x00200003, 0,
                        26, 3, 39, 0, 0, 1, 0x1001, 0, 0, 0, *([0]*6),
                        0x03200000, 1<<24)
    key = b"_mon_snap"
    payload = (b"\x08__core__\x01\x01\x00" + bytes([len(key)]) + key +
               struct.pack("<BH", 4, len(value)) + value) if snap else b""
    pre = struct.pack("<4sHHIII", b"S1KV", 1, int(snap), gen, len(payload), zlib.crc32(payload))
    return pre + struct.pack("<I", zlib.crc32(pre)) + payload


def test_ab_rollover_and_crc(tmp_path):
    (tmp_path/A).write_bytes(config(0xffffffff))
    (tmp_path/B).write_bytes(config(0))
    result = read_root(tmp_path)
    assert result["slot"] == B and result["failure"]["plane"] == dict(
        internal=0x9b, hdmi=0, other=0, cap1=0xfb)
    assert result["failure"]["request"]["hdmi"] == 1
    assert result["failure"]["settings"]["ei_thirds"] == 3
    assert result["committed"]["format"] == "0x03200000"
    before = (tmp_path/B).read_bytes()[:-1]
    (tmp_path/B).write_bytes(before)
    result = read_root(tmp_path)
    assert result["slot"] == A and B in result["rejected"]
    assert (tmp_path/B).read_bytes() == before


def test_not_use_stale_blob(tmp_path):
    (tmp_path/A).write_bytes(config(12))
    (tmp_path/B).write_bytes(config(13, snap=False))
    with pytest.raises(ValueError, match="最新有效配置没有"):
        read_root(tmp_path)


def test_reject_conflicting_generations(tmp_path):
    (tmp_path/A).write_bytes(config(1))
    (tmp_path/B).write_bytes(config(1, snap=False))
    with pytest.raises(ValueError, match="A/B 配置代冲突"):
        read_root(tmp_path)
