"""python make_packs_test.py: the packs and the clips' table hold each entry where the console looks for it."""
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "cuphead360" / "tools"))
from stage_console import fnv64


def clip(channels, rate, frames, padding):
    """An Ogg page with a Vorbis identification header, then a last page at the clip's length."""
    head = b"\x01vorbis" + struct.pack("<IBI", 0, channels, rate)
    first = b"OggS\0\2" + bytes(20) + b"\1" + bytes([len(head)]) + head
    return first + bytes(padding) + b"OggS\0\4" + struct.pack("<q", frames) + bytes(13)


with tempfile.TemporaryDirectory() as folder:
    data, out = Path(folder, "GameData"), Path(folder, "pack")
    (data / "audio").mkdir(parents=True)
    (data / "ctex").mkdir()
    (data / "ctex" / "page.ctx").write_bytes(b"CTX1" + bytes(600000))
    clips = {"music": (2, 48000, 1234567), "hit": (1, 44100, 4096)}
    files = {key: clip(*info, 700) for key, info in clips.items()}
    for key, content in files.items():
        (data / "audio" / f"{key}.ogg").write_bytes(content)
    subprocess.run([sys.executable, "-B", HERE.parent / "make_packs.py", data, out], check=True)

    pack = (out / "AUDIO0.PAK").read_bytes()
    assert struct.unpack_from("<4sII", pack) == (b"CHPK", 1, len(clips))
    rows = [struct.unpack_from("<6I", pack, 16 + 24 * i) for i in range(len(clips))]
    assert rows == sorted(rows)
    entries = {hi << 32 | lo: pack[at:at + stored] for hi, lo, at, stored, _, _ in rows}
    assert entries == {fnv64(key): content for key, content in files.items()}

    texture = (out / "CTEX0.PAK").read_bytes()
    hi, lo, at, stored, size, _ = struct.unpack_from("<6I", texture, 16)
    assert (hi << 32 | lo, size) == (fnv64("page"), 600004)
    chunks = struct.unpack_from("<I", texture, at)[0]
    assert chunks == 3 and stored < size

    info = (out / "AUDIOINFO.BIN").read_bytes()
    assert struct.unpack_from("<4sI", info) == (b"CHAI", len(clips))
    table = {hi << 32 | lo: rest for hi, lo, *rest in struct.iter_unpack("<5I", info[8:])}
    assert table == {fnv64(key): list(value) for key, value in clips.items()}
print("make_packs_test: ok")
