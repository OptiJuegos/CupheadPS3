# Cuphead PS3

PS3 port of Cuphead, built on the cuphead360 engine (the game's C# run without Unity).
It runs on real hardware with HEN/CFW and in RPCS3.

The repository holds no game files. The converted game data comes from your own copy of the game.

## Layout

| Path | Contents |
|------|----------|
| `build.bat` | Compiles, links and packs the WASM (w2c2) route: the verified one. |
| `build_native.bat` | Compiles, links and packs the native (csharpc) route. |
| `pack.bat` | Packs an already linked ELF as a PKG, without compiling. |
| `src/ps3/` | PS3 host: RSX renderer, audio, pad, saves, memory, build and link scripts. |
| `src/ps3/shaders/` | RSX vertex and fragment programs (`.vcg`, `.fcg`). |
| `src/ps3/native-roots/` | Reflection roots manifests and their generators, for the native route. |
| `src/cuphead360/` | The engine: managed Unity replacement, console host, asset converters. |
| `src/spire360/` | The w2c2 runtime and w2c2 itself (the subset of Spire360 the build uses). |
| `src/csharpc/` | C# IL to PPC64 compiler, for the native route. |
| `docs/native/` | Native route tracking notes. |

## Requirements

- `tools/ps3-sdk-v0.34.0-windows-x86_64`, `tools/w2c2`, `tools/wasi-sdk-29.0-x86_64-windows`, `tools/llvm-18.1.8`.
- Python 3 with `cryptography` and `lz4` (`pip install cryptography lz4`).
- Converted game data in `work/ps3-probe/ps3-test64/GameData` and the translated player in `work/managed/c`
  (see `src/cuphead360/docs/BUILDING.md`).

## Your Cuphead folder

The tools read the game from `src\cuphead360\game`. Link your own installation there (nothing is copied,
and the tools never write to it). Use the folder that holds `Cuphead.exe` and `Cuphead_Data`:

```bat
cd /d "E:\PS2 PORTS\CUPHEAD PS3\src\cuphead360"
rem Steam
mklink /J game "C:\Program Files (x86)\Steam\steamapps\common\Cuphead"
rem GOG
mklink /J game "C:\GOG Games\Cuphead"
```

`mklink` is a `cmd` command: from PowerShell run `cmd /c mklink /J game "<your folder>"`.

Check: `dir game\Cuphead_Data\Managed\Assembly-CSharp.dll` lists the file.

The data converter also takes the folder directly, or opens a folder dialog without it:

```bat
python -I tools\convert360.py --game "C:\Program Files (x86)\Steam\steamapps\common\Cuphead"
```

## Build

```bat
build.bat          rem work\pkg\Cuphead-PS3-full.pkg, GameData inside
build.bat lite     rem work\pkg\Cuphead-PS3-lite.pkg, EBOOT only
pack.bat lite      rem repack the last ELF without compiling
```

The lite package installs over a full one. Its GameData goes over FTP to
`/dev_hdd0/game/CUPH00001/USRDIR/GameData`.

## Language

The game picks its language from Options > Language and keeps it in its settings.
Spanish (Spain and Latin America) is one of its languages.
