"""make_pkg.py against the SDK's own tools: a small folder (nested directories, an empty one, an EBOOT.BIN)
packed by pkg.exe and package_finalize.exe must come out byte for byte the same.

    python tests/make_pkg_test.py
"""
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import make_pkg  # noqa: E402

SDK_BIN = HERE.parents[2] / "tools/ps3-sdk-v0.34.0-windows-x86_64/bin"
CONTENT_ID = "UP0001-TEST00000_00-0000000000000000"


def main():
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        stage = temp / "stage"
        (stage / "USRDIR/sub/deep").mkdir(parents=True)
        (stage / "USRDIR/empty").mkdir()
        (stage / "PARAM.SFO").write_bytes(b"A")
        (stage / "USRDIR/a.txt").write_bytes(b"hello world 1234567")
        (stage / "USRDIR/EBOOT.BIN").write_bytes(bytes(range(256)) * 3 + b"tail")
        (stage / "USRDIR/sub/deep/z.bin").write_bytes(bytes(40))
        reference = temp / "reference.pkg"
        subprocess.run([SDK_BIN / "pkg.exe", f"--contentid={CONTENT_ID}", stage, reference], check=True,
                       capture_output=True)
        subprocess.run([SDK_BIN / "package_finalize.exe", reference], check=True, capture_output=True)
        ours = temp / "ours.pkg"
        make_pkg.pack(CONTENT_ID, stage, ours)
        assert ours.read_bytes() == reference.read_bytes(), "make_pkg.py differs from pkg.exe + package_finalize.exe"
    print("make_pkg_test: OK")


if __name__ == "__main__":
    main()
