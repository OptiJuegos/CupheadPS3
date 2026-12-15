#!/usr/bin/env python3
"""360convert: the game's files in Spire360's format, staged for the console.

    360convert.cmd [path to SlayTheSpire2.pck or the game's folder] [--no-pause]

The 360convert folder (converter/build_360convert.py) runs this on the
official Python beside it and makes the spire360 folder beside its
360convert.cmd; from a source checkout it is made in the current folder. It asks for the game's SlayTheSpire2.pck (in the Slay the Spire 2
folder Steam installed), converts its art, sound and text, and puts them in
spire360\\spire (pack.s3p, data). default.xex and logic.dat come from your
own build (the README's guide). The saves the console keeps in
spire360\\spire\\data\\user are left alone, as is a spire360.ini there
already (one is written when there is none).

Godot 4.5.1 renders the game's fonts: it is downloaded once (about 60 MB,
the official build from github.com/godotengine) into
%LOCALAPPDATA%\\Spire360\\360convert, where the work goes while it runs.

From a source checkout: python converter/convert360.py, with the
converter's requirements, .NET 10 and Godot (convert.py fetch-godot).
The folder: converter/build_360convert.cmd.
"""
import ctypes
import multiprocessing
import os
import shutil
import sys
import time
import urllib.request
import zipfile

# The languages whose characters the fonts keep: tools/install/build_all.sh's
# list (every language the game has but Chinese, Japanese and Korean, whose
# glyphs would take 100-220 MB each of the console's memory)
LANGUAGES = "eng,deu,esp,fra,ind,ita,pol,ptb,rus,spa,tha,tur"
FOLDER = "spire360"
FATX_NAME = 42


HERE = os.path.dirname(os.path.abspath(__file__))
FOLDER_ROOT = os.path.dirname(HERE)


def packaged():
    """Run from the 360convert folder (app/ beside python/, dotnet/ and
    360convert.cmd), not from a source checkout."""
    return os.path.isfile(os.path.join(FOLDER_ROOT, "360convert.cmd"))


def setup_environment():
    """In the 360convert folder: the converter's files are app/'s, its caches
    and work go to %LOCALAPPDATA%\\Spire360\\360convert, and FmodMetadata.dll
    runs on the folder's .NET. From a source checkout: the repository's."""
    if not packaged():
        return os.path.join(HERE, ".cache")
    local = os.environ.get("LOCALAPPDATA") or os.path.expanduser("~")
    cache = os.path.join(local, "Spire360", "360convert")
    dotnet = os.path.join(FOLDER_ROOT, "dotnet")
    os.environ["SPIRE_ROOT"] = HERE
    os.environ["SPIRE_CACHE"] = cache
    os.environ["SPIRE_FMOD_METADATA"] = os.path.join(HERE, "fmod", "FmodMetadata.dll")
    os.environ["SPIRE_DOTNET"] = os.path.join(dotnet, "dotnet.exe")
    # the folder's runtime only, never one installed on the PC
    os.environ["DOTNET_ROOT"] = dotnet
    os.environ["DOTNET_CLI_TELEMETRY_OPTOUT"] = "1"
    os.environ["DOTNET_NOLOGO"] = "1"
    return cache


def steam_game_folder():
    """The Slay the Spire 2 folder in a Steam library, for the dialog's start."""
    libraries = []
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as k:
            libraries.append(winreg.QueryValueEx(k, "SteamPath")[0])
    except OSError:
        pass
    libraries.append(r"C:\Program Files (x86)\Steam")
    found = []
    for steam in libraries:
        vdf = os.path.join(steam, "steamapps", "libraryfolders.vdf")
        found.append(steam)
        try:
            with open(vdf, encoding="utf-8", errors="replace") as f:
                for line in f:
                    parts = line.strip().split('"')
                    if len(parts) >= 4 and parts[1] == "path":
                        found.append(parts[3].replace("\\\\", "\\"))
        except OSError:
            pass
    for lib in found:
        game = os.path.join(lib, "steamapps", "common", "Slay the Spire 2")
        if os.path.isfile(os.path.join(game, "SlayTheSpire2.pck")):
            return game
    return None


class OPENFILENAMEW(ctypes.Structure):
    _fields_ = [("lStructSize", ctypes.c_uint32), ("hwndOwner", ctypes.c_void_p), ("hInstance", ctypes.c_void_p),
                ("lpstrFilter", ctypes.c_wchar_p), ("lpstrCustomFilter", ctypes.c_wchar_p),
                ("nMaxCustFilter", ctypes.c_uint32), ("nFilterIndex", ctypes.c_uint32),
                ("lpstrFile", ctypes.c_void_p), ("nMaxFile", ctypes.c_uint32), ("lpstrFileTitle", ctypes.c_wchar_p),
                ("nMaxFileTitle", ctypes.c_uint32), ("lpstrInitialDir", ctypes.c_wchar_p),
                ("lpstrTitle", ctypes.c_wchar_p), ("Flags", ctypes.c_uint32), ("nFileOffset", ctypes.c_uint16),
                ("nFileExtension", ctypes.c_uint16), ("lpstrDefExt", ctypes.c_wchar_p), ("lCustData", ctypes.c_void_p),
                ("lpfnHook", ctypes.c_void_p), ("lpTemplateName", ctypes.c_wchar_p), ("pvReserved", ctypes.c_void_p),
                ("dwReserved", ctypes.c_uint32), ("FlagsEx", ctypes.c_uint32)]


def choose_pck():
    """Windows' file open dialog for SlayTheSpire2.pck; None if cancelled."""
    buf = ctypes.create_unicode_buffer(1024)
    ofn = OPENFILENAMEW()
    ofn.lStructSize = ctypes.sizeof(OPENFILENAMEW)
    ofn.hwndOwner = ctypes.windll.kernel32.GetConsoleWindow()
    ofn.lpstrFilter = "Slay the Spire 2 (SlayTheSpire2.pck)\0SlayTheSpire2.pck\0All files (*.*)\0*.*\0\0"
    ofn.nFilterIndex = 1
    ofn.lpstrFile = ctypes.cast(buf, ctypes.c_void_p)
    ofn.nMaxFile = len(buf)
    ofn.lpstrInitialDir = steam_game_folder()
    ofn.lpstrTitle = "360convert: choose SlayTheSpire2.pck in your Slay the Spire 2 folder"
    OFN_FILEMUSTEXIST, OFN_PATHMUSTEXIST, OFN_NOCHANGEDIR, OFN_EXPLORER = 0x1000, 0x800, 0x8, 0x80000
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER
    if not ctypes.windll.comdlg32.GetOpenFileNameW(ctypes.byref(ofn)):
        return None
    return buf.value


def the_pck(path):
    """The pack itself, also when the game's folder or another of its files
    was chosen."""
    if os.path.isdir(path):
        path = os.path.join(path, "SlayTheSpire2.pck")
    elif not path.lower().endswith(".pck"):
        path = os.path.join(os.path.dirname(path), "SlayTheSpire2.pck")
    return path if os.path.isfile(path) else None


def game_version(pck):
    import json
    try:
        with open(os.path.join(os.path.dirname(pck), "release_info.json"), encoding="utf-8") as f:
            return json.load(f).get("version")
    except (OSError, ValueError):
        return None


def ensure_godot():
    """Godot 4.5.1 for the fonts: the one downloaded before, else downloaded
    now (the official build, MIT)."""
    from spire_convert import fonts
    godot = fonts.find_godot()
    if godot:
        return godot
    url = fonts.GODOT_URLS["win32" if sys.platform == "win32" else "linux"]
    os.makedirs(fonts.CACHE_DIR, exist_ok=True)
    zpath = os.path.join(fonts.CACHE_DIR, os.path.basename(url) + ".part")
    print(f"Downloading Godot {fonts.GODOT_VERSION}, which renders the game's fonts (once, about 60 MB):")
    print(f"  {url}")
    shown = [-1]

    def progress(blocks, block_size, total):
        if total > 0:
            pct = min(100, blocks * block_size * 100 // total)
            if pct // 10 != shown[0]:
                shown[0] = pct // 10
                print(f"  {pct}%", flush=True)

    urllib.request.urlretrieve(url, zpath, progress)
    with zipfile.ZipFile(zpath) as z:
        z.extractall(fonts.CACHE_DIR)
    os.remove(zpath)
    godot = fonts.find_godot()
    if not godot:
        raise RuntimeError("Godot's download held no Godot")
    return godot


def copy_into(src, dst):
    """A file copied beside its place and then put there: an interrupted
    copy never leaves half a file."""
    tmp = dst + ".part"
    shutil.copyfile(src, tmp)
    os.replace(tmp, dst)


def stage(work, target, release_ini):
    spire = os.path.join(target, "spire")
    data = os.path.join(spire, "data")
    os.makedirs(data, exist_ok=True)
    print("Copying pack.s3p into " + spire)
    copy_into(os.path.join(work, "pack.s3p"), os.path.join(spire, "pack.s3p"))
    src_data = os.path.join(work, "data")
    for name in os.listdir(src_data):
        if name in ("user", "session_start"):  # the console's saves: never touched
            continue
        s, d = os.path.join(src_data, name), os.path.join(data, name)
        if os.path.isdir(s):
            if os.path.isdir(d):
                shutil.rmtree(d)
            shutil.copytree(s, d)
        else:
            copy_into(s, d)
    ini = os.path.join(target, "spire360.ini")
    if not os.path.exists(ini) and release_ini and os.path.isfile(release_ini):
        shutil.copyfile(release_ini, ini)
        print("Wrote spire360.ini (Spire360's options)")
    long_names = []
    for d, dirs, files in os.walk(spire):
        long_names += [os.path.join(d, n) for n in dirs + files if len(n) > FATX_NAME]
    if long_names:
        print(f"Warning: {len(long_names)} names longer than the console's {FATX_NAME} characters, such as "
              + long_names[0])


def pause(wanted):
    """Its window stays open until Enter, so its last lines can be read
    (--no-pause: not, for scripts)."""
    if not wanted:
        return
    try:
        input("\nPress Enter to close.")
    except (EOFError, OSError):
        pass


def run():
    cache = setup_environment()
    cwd = os.getcwd()
    print("360convert: the game's art, sound and text for Spire360\n")
    target = os.path.join(cwd, FOLDER)
    if os.path.isdir(target):
        print("Found " + target)
    else:
        os.makedirs(target)
        print("Made " + target)

    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    if args:
        pck = the_pck(args[0])
    else:
        print("\nChoose SlayTheSpire2.pck in your Slay the Spire 2 folder (Steam: right-click the game, "
              "Manage, Browse local files).")
        chosen = choose_pck()
        if not chosen:
            print("Nothing chosen: nothing converted.")
            return 1
        pck = the_pck(chosen)
    if not pck:
        print("No SlayTheSpire2.pck there: choose the one in your Slay the Spire 2 folder.")
        return 1
    version = game_version(pck)
    print(f"\nThe game: {pck}" + (f" (version {version})" if version else ""))

    godot = ensure_godot()
    work = os.path.join(cache, "work")
    if os.path.isdir(work):
        shutil.rmtree(work)
    os.makedirs(work)
    print("\nConverting (from a few minutes to half an hour, as the PC allows)...\n", flush=True)
    t0 = time.time()
    import convert
    sys.argv = ["convert.py", "build", pck, os.path.join(work, "pack"), "--languages", LANGUAGES, "--godot", godot]
    try:
        convert.main()
    except SystemExit as e:
        if e.code:
            print("\nThe conversion stopped (the lines above say why).")
            return 1
    import json
    with open(os.path.join(work, "pack", "pack_report.json"), encoding="utf-8") as f:
        errors = json.load(f).get("errors", {})
    if errors:
        print(f"\nWarning: {len(errors)} of the game's files could not be converted (above); the rest are staged.")

    release_ini = os.path.join(os.environ.get("SPIRE_ROOT") or os.path.dirname(HERE), "tools", "install",
                               "spire360.ini")
    print()
    stage(os.path.join(work, "pack"), target, release_ini)
    shutil.rmtree(work, ignore_errors=True)
    if packaged():
        # the converted sounds' cache (about 1 GB) is only for runs again
        shutil.rmtree(os.path.join(cache, "audio"), ignore_errors=True)
    print(f"\nDone in {(time.time() - t0) / 60:.0f} min: {os.path.join(target, 'spire')} holds the game's files.")
    missing = [n for n in ("default.xex", "logic.dat") if not os.path.isfile(os.path.join(target, n))]
    if missing:
        print("The folder still needs " + " and ".join(missing) + " from your own build (the README's guide).")
    print("Then copy the spire360 folder to the console (such as to Hdd1:\\Games or a USB drive's Games folder).")
    return 0


def main():
    wanted = "--no-pause" not in sys.argv[1:]  # read now: run() hands sys.argv to the converter
    try:
        rc = run()
    except KeyboardInterrupt:
        print("\nStopped.")
        rc = 1
    except Exception as e:  # noqa: BLE001
        import traceback
        traceback.print_exc()
        print(f"\n360convert stopped: {e}")
        rc = 1
    pause(wanted)
    return rc


if __name__ == "__main__":
    # (the conversion's worker processes run python.exe on this script again)
    multiprocessing.freeze_support()
    sys.exit(main())
