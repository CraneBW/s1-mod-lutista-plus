"""Make the test-only fixture from an actual CLI export. No data in libfilm_optical."""
from pathlib import Path
import subprocess
import sys
import tempfile

exe, dest = map(Path, sys.argv[1:])
with tempfile.TemporaryDirectory(dir=dest.parent) as root:
    subprocess.run([exe.resolve(), root, "--pack-only"], check=True)
    data = (Path(root) / "LUT/FILM/STOCKS.F2P").read_bytes()
lines = ["#include <stdint.h>", "const uint8_t test_image[] __attribute__((aligned(64))) = {"]
for i in range(0, len(data), 32):
    lines.append(",".join(map(str, data[i:i+32])) + ",")
lines.append("};")
dest.write_text("\n".join(lines)+"\n")
