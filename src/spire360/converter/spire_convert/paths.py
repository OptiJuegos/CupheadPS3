"""Where the converter finds its own files and keeps its caches.

From a source checkout: the repository (tools/godot's scripts,
tools/fmod_metadata) and converter/.cache. 360convert.exe sets SPIRE_ROOT
(the files bundled in it) and SPIRE_CACHE (a cache folder of its own)
before the converter is imported.
"""
import os
from pathlib import Path

ROOT = Path(os.environ.get("SPIRE_ROOT") or Path(__file__).resolve().parents[2])
CACHE = Path(os.environ.get("SPIRE_CACHE") or ROOT / "converter" / ".cache")
