"""Pack the converted textures and clips for the PS3: CTEX0.PAK..., AUDIO0.PAK... and AUDIOINFO.BIN.

    python make_packs.py <GameData> <output folder>

The console's drive gave a loose 4 MB page in ~350 ms, in the frame that first drew it; in the pack it is LZ4, a
quarter of the bytes. Loose clips were opened on the game's thread at each play; from the pack the long ones are read
on a thread of their own and a scene's short ones during its load. Packed again only when the data changes.
"""
import os
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "cuphead360" / "tools"))
import stage_console


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    data, out = map(os.path.abspath, sys.argv[1:])
    pages = stage_console.entries_of(os.path.join(data, "ctex"), ".ctx", True)
    clips = stage_console.entries_of(os.path.join(data, "audio"), ".ogg", False)
    if not pages or not clips:
        sys.exit(f"no converted textures or clips in {data}")
    stage_console.PACKS = out
    stage_console.write_packs("CTEX", pages, os.cpu_count())
    stage_console.write_packs("AUDIO", clips, 1)
    stage_console.write_audio_info(clips)


if __name__ == "__main__":
    main()
