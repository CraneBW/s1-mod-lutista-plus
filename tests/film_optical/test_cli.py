"""Offline precache contract. Independent LE and IEEE CRC verification."""
from hashlib import sha256
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def inspect(root, edge, expected):
    folder = root / "LUT" / f"CACHE{edge}"
    package = (root / "LUT/FILM/STOCKS.F2P").read_bytes()
    files = sorted(folder.iterdir())
    assert len(files) == expected
    for p in files:
        b = p.read_bytes()
        assert p.suffix == f".L{edge}" and len(p.stem) == 8
        assert len(b) == 64 + 4*edge**3
        magic, version, minor, header, total, payload, nodes = struct.unpack_from("<4sBBHIII", b)
        assert magic == (b"S1L3" if edge == 33 else b"S1L6")
        assert (version, minor, header) == (edge // 10, 0, 64)
        assert (total, payload, nodes) == (len(b), len(b)-64, edge**3)
        assert b[20:24] == bytes([edge, 4, 1 if edge == 33 else 2, 0])
        assert b[28] < 7 and b[37] <= 1 and (edge != 65 or b[37])
        tag, key, data_crc, head_crc = struct.unpack_from("<IIII", b, 48)
        assert tag == struct.unpack_from("<I", package, 3584 + 1920*b[28]+96)[0]
        assert key == zlib.crc32(b[:52]) == int(p.stem, 16)
        assert b[39] == 0
        assert data_crc == zlib.crc32(b[64:]) and head_crc == zlib.crc32(b[:60])
        if edge == 33:
            assert not any(b[67::4])
        else:
            assert any(b[67::4])
    return files


def inspect_pack(root):
    pack = (root / "LUT/FILM/STOCKS.F2P").read_bytes()
    assert len(pack) == 17024
    # Exact default pack (see the module README).
    assert sha256(pack).hexdigest() == "a3333b33cfaeec6f1c3a1ae38e30e0d6ba374b26ac9a3a6dac03bc8a666235f7"
    assert struct.unpack_from("<4sHH7I", pack) == (b"S1F2", 1, 0, 64, len(pack), 2, 7, 3520, 1920, 0)
    assert struct.unpack_from("<I", pack, 36)[0] == zlib.crc32(pack[64:3584])
    assert struct.unpack_from("<II", pack, 56) == (zlib.crc32(pack[64:]), zlib.crc32(pack[:60]))
    for i in range(7):
        record = pack[3584+i*1920:3584+(i+1)*1920]
        assert record[:32].split(b"\0")[0].decode("utf8")
        refs = [s.rstrip(b"\0").decode("ascii") for s in struct.unpack_from("<16s16s16s16s", record, 32)]
        assert refs[0].endswith(".S1L") and refs[0][3] == "F"
        for leaf, edge in zip(refs[1:], (33, 33, 65)):
            assert (root / "LUT" / f"CACHE{edge}" / leaf).stat().st_size == 64 + edge**3*4
        tag = 0
        for field in (pack[64:64+1442], record[100:108], record[136:292], record[294:1808]):
            tag = zlib.crc32(field, tag)
        assert tag == struct.unpack_from("<I", record, 96)[0]
    return pack


def exercise(exe, consumer, root):
    def cli(*args, expected=0):
        done = subprocess.run([exe, root, *args], text=True, capture_output=True)
        assert done.returncode == expected, (args, done.returncode, done.stderr)
        return done.stdout

    assert cli().count("BUILT") == 21
    subprocess.run([consumer, root], check=True)
    pack = inspect_pack(root)
    edge33 = inspect(root, 33, 14)
    classic = [p for p in edge33 if p.read_bytes()[37] == 0]
    lab33 = [p for p in edge33 if p.read_bytes()[37] == 1]
    lab = inspect(root, 65, 7)
    assert sum(p.stat().st_size for p in classic) == 1006684
    assert sum(p.stat().st_size for p in lab) == 7689948
    for files, digest in [(classic, 0x7a55127d), (lab33, 0x4c724d4f), (lab, 0xcc01d6e2)]:
        by_stock = sorted((p.read_bytes() for p in files), key=lambda data: data[28])
        checks = struct.pack("<7I", *(zlib.crc32(b) for b in by_stock))
        assert zlib.crc32(checks) == digest  # Seven-file signature for the default profiles.
    old = {p: p.stat().st_mtime_ns for p in edge33 + lab}
    assert cli("--check").count("HIT") == 21
    assert cli().count("HIT") == 21
    assert all(p.stat().st_mtime_ns == mtime for p, mtime in old.items())
    for group in (classic, lab):
        p = group[2]
        original = p.read_bytes()
        edited = bytearray(original)
        edited[4000] ^= 1
        p.write_bytes(edited)
        cli("--check", expected=1)
        assert p.read_bytes() == edited
        assert cli().count("BUILT") == 1 and p.read_bytes() == original
    assert cli("--all", "--common").count("BUILT") == (6+7+7)*7 - 21
    assert cli("--all", "--common", "--check").count("HIT") == 140
    inspect(root, 33, 91)
    inspect(root, 65, 49)
    custom = ("--spectral65", "--recipe", "2,85,-5,1,0,1,0,2,0,4000,30000000,125")
    assert cli(*custom).count("BUILT") == 1
    assert cli(*custom).count("HIT") == 1
    cli("--classic33", "--recipe", "0,100,2,0,0,0,0,0,0,5500,16667,100", expected=2)
    assert {p.name for p in (root / "LUT").iterdir()} == {"FILM", "CACHE33", "CACHE65"}
    assert not list(root.rglob("*.part"))
    # A new display name and only one film: no built-in index or label needed.
    alt = bytearray(pack[:3584+1920])
    alt[3584:3616] = b"Custom 64".ljust(32, b"\0")
    struct.pack_into("<I", alt, 12, len(alt))
    struct.pack_into("<I", alt, 20, 1)
    struct.pack_into("<I", alt, 56, zlib.crc32(alt[64:]))
    struct.pack_into("<I", alt, 60, zlib.crc32(alt[:60]))
    new = root / "second"
    new.mkdir()
    source = root / "custom.F2P"
    source.write_bytes(alt)
    output = subprocess.check_output([exe, new, "--source", source], text=True)
    assert output.count("BUILT") == 3 and output.count("Custom 64") == 3
    assert (new / "LUT/FILM/STOCKS.F2P").read_bytes() == alt
    subprocess.run([consumer, new], check=True)
    cli("--source", source, expected=1)  # do not silently replace the active catalog
    assert (root / "LUT/FILM/STOCKS.F2P").read_bytes() == pack
    print("PASS CLI: F2 + 21 defaults, 140 common, custom catalog, CRC repair and idempotence")


def test_cli(tmp_path):
    source = Path(__file__).resolve().parents[2] / "features/film_optical"
    build = tmp_path / "build"
    subprocess.run(["make", "-C", source, "OUT=" + str(build), "cli", build/"test_sd"], check=True)
    exercise(build/"film-prebake", build/"test_sd", tmp_path)


if __name__ == "__main__":
    executable = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(dir=executable.parent) as tmp:
        exercise(executable, Path(sys.argv[2]).resolve(), Path(tmp))
