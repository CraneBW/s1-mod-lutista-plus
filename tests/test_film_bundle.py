"""The offline verifier accepts legacy bundles and checks every Film asset."""
from contextlib import redirect_stdout
import hashlib
import io
from pathlib import Path
import runpy
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
VERIFY = runpy.run_path(str(ROOT / ".agents/skills/deploy-lutista-plus/scripts/verify_sd_card.py"))


class FilmBundle(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.paths = list(VERIFY["EXPECTED_FILES"])
        for name in self.paths:
            (self.root / name).write_bytes(b"LUT.S1P\n")
        self.film = ["FILM_SIM.S1P", "LUT/FILM/STOCKS.F2P"]
        for edge, count in ((33, 14), (65, 7)):
            self.film.extend(f"LUT/CACHE{edge}/{i:08X}.L{edge}" for i in range(count))

    def manifest(self):
        def line(name):
            digest = hashlib.sha256((self.root / name).read_bytes()).hexdigest()
            return f"{digest}  {name}\n"

        (self.root / "SHA256SUMS.txt").write_text("".join(map(line, self.paths)), encoding="ascii")

    def check(self, rc):
        output = io.StringIO()
        with redirect_stdout(output):
            result = VERIFY["verify_dir"](self.root, None, strict_expected=True)
        self.assertEqual(result, rc, output.getvalue())
        if not rc:
            self.assertIn("0 warning(s)", output.getvalue())

    def test_legacy_then_film(self):
        (self.root / "S1_PLUG.LST").write_text(
            "\n".join(name for name in self.paths if name.endswith(".S1P")), encoding="ascii")
        self.manifest()
        self.check(0)
        with (self.root / "S1_PLUG.LST").open("a", encoding="ascii") as stream:
            stream.write("\nFILM_SIM.S1P\n")
        self.manifest()
        self.check(1)
        for name in self.film:
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(name.encode("ascii"))
        self.paths.extend(self.film)
        self.manifest()
        self.check(0)
        for name in (self.film[0], self.film[1], self.film[2], self.film[-1]):
            with self.subTest(name=name):
                path = self.root / name
                original = path.read_bytes()
                path.write_bytes(b"damaged")
                self.check(1)
                path.unlink()
                self.check(1)
                self.paths.remove(name)
                self.manifest()
                self.check(1)
                self.paths.append(name)
                path.write_bytes(original)
                self.manifest()
                self.check(0)

    def test_manifest_paths(self):
        for name in ("../sample", "/tmp/sample", "C:/file", "C:sample", "LUT/../sample"):
            with self.subTest(name=name):
                sums = self.root / "SHA256SUMS.txt"
                sums.write_text("0" * 64 + "  " + name, encoding="ascii")
                with self.assertRaises(ValueError):
                    VERIFY["parse_sums"](sums)


if __name__ == "__main__":
    unittest.main()
