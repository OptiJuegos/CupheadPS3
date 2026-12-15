#!/usr/bin/env python3
"""build_360convert: the 360convert folder players run, official signed runtimes beside the converter's sources.

    py -3.13 converter\\build_360convert.py [--out out\\release]     (or converter\\build_360convert.cmd)

    <out>/360convert/
      360convert.cmd     what players run: double-click it, or drop SlayTheSpire2.pck (or the game's folder) on it;
                         the spire360 folder is made beside it
      python/            the Python that runs this script, laid out as python.org's embeddable package: python.exe,
                         python3XY.dll, python3.dll, the C runtime, its extension modules (DLLs), the standard library
                         compiled into python3XY.zip, python3XY._pth (its paths: no installed Python, PYTHONPATH or
                         user folder is looked at) and Python's LICENSE.txt
      app/               convert360.py, convert.py, spire_convert/, Godot's export scripts, the release
                         spire360.ini, site-packages/ (the converter's packages, pinned, from PyPI's wheels) and fmod/
                         (tools/fmod_metadata built as a .NET library, FmodMetadata.dll, with its NuGet libraries)
      dotnet/            the .NET runtime installed on this PC (dotnet.exe, hostfxr, Microsoft.NETCore.App), which runs
                         FmodMetadata.dll
      360convert-licenses.txt

Antivirus engines and browsers flag new unsigned programs: isaac360's PyInstaller 360convert.exe was flagged
whatever its bootloader. This folder holds no program of ours: python.exe and dotnet.exe and their DLLs carry the
Python Software Foundation's and Microsoft's signatures; the rest are Python sources, PyPI's wheels and .NET
assemblies run by dotnet.exe. Godot is not in it: 360convert downloads the official build on its first run.

Needs the 64-bit Python 3.13 from python.org (py -3.13) and the .NET 10 SDK (its runtime is the one copied).
"""
import argparse
import glob
import os
import py_compile
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
TAG = "python%d%d" % sys.version_info[:2]
# Pinned: the versions the packs played on the console were converted with (Pillow 13's resizing gave 120 of the
# textures other pixels, 2026-11-26)
PACKAGES = ["numpy==2.5.3", "Pillow==12.3.0", "texture2ddecoder==1.0.6", "etcpak==0.9.15", "zstandard==0.25.0",
            "soundfile==0.14.0", "archspec==0.2.6", "cffi==2.1.1", "pycparser==3.12"]
CORE = ["python.exe", TAG + ".dll", "python3.dll", "vcruntime140.dll", "vcruntime140_1.dll", "LICENSE.txt"]
# Python's DLLs folder but the test modules, Tk and SQLite (no converter run uses them)
SKIP_DLLS = ("_test", "_ctypes_test", "_tkinter", "tcl", "tk", "sqlite", "_sqlite", "winsound", "xxlimited")
# standard library folders no converter run uses (the embeddable package leaves out the same, and the tests)
SKIP_DIRS = {"site-packages", "test", "tests", "idle_test", "idlelib", "tkinter", "turtledemo", "ensurepip", "venv",
             "__pycache__", "pydoc_data", "__phello__", "sqlite3"}
APP_FILES = [("converter/convert360.py", ""), ("converter/convert.py", ""),
             ("tools/godot/font_export.gd", "tools/godot"), ("tools/godot/procedural_export.gd", "tools/godot"),
             # the audio cache's key reads these
             ("tools/fmod_metadata/Program.cs", "tools/fmod_metadata"),
             ("tools/fmod_metadata/FmodMetadata.csproj", "tools/fmod_metadata"),
             ("tools/install/spire360.ini", "tools/install")]
DOTNET_NOTICES = """\
==== FmodMetadata.dll (tools/fmod_metadata) and the libraries beside it in app/fmod ====
FModBankParser 1.2.0: Apache License 2.0. https://github.com/Masusder/FModBankParser
Fmod5Sharp 3.0.1: MIT License. https://github.com/SamboyCoding/Fmod5Sharp
NAudio.Core: MIT License. https://github.com/naudio/NAudio
NVorbis: MIT License. https://github.com/NVorbis/NVorbis
OggVorbisEncoder: MIT License. https://github.com/SteveLillis/.NET-Ogg-Vorbis-Encoder
The .NET runtime in dotnet/: MIT License, (c) .NET Foundation and Contributors (dotnet/LICENSE.txt,
dotnet/ThirdPartyNotices.txt).

==== libsndfile (app/site-packages/_soundfile_data) ====
libsndfile is LGPL-2.1, as is the MP3 decoder it carries (mpg123): https://github.com/libsndfile/libsndfile,
https://www.mpg123.de. It is a separate library loaded at run time and can be replaced in place.

==== Godot 4.5.1 ====
Not included: downloaded on the first run from the official release (https://github.com/godotengine/godot, MIT).
"""


def run(cmd, **kw):
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def stdlib_zip(lib, dst):
    """The standard library's modules compiled (sourceless .pyc, as in the embeddable package) into dst."""
    count = 0
    tmp = tempfile.mkdtemp()
    try:
        with zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED) as z:
            for dirpath, dirnames, filenames in os.walk(lib):
                dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
                for name in sorted(filenames):
                    if not name.endswith(".py"):
                        continue
                    src = os.path.join(dirpath, name)
                    rel = os.path.relpath(src, lib).replace(os.sep, "/")
                    pyc = os.path.join(tmp, "m.pyc")
                    try:
                        py_compile.compile(src, cfile=pyc, dfile=rel, doraise=True,
                                           invalidation_mode=py_compile.PycInvalidationMode.UNCHECKED_HASH)
                    except py_compile.PyCompileError:
                        continue
                    z.write(pyc, rel[:-3] + ".pyc")
                    count += 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return count


def dotnet_root():
    out = subprocess.run(["dotnet", "--list-runtimes"], check=True, capture_output=True, text=True).stdout
    best = None
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0] == "Microsoft.NETCore.App" and parts[1].startswith("10."):
            ver = tuple(int(x) for x in parts[1].split(".") if x.isdigit())
            path = line[line.index("[") + 1:line.rindex("]")]
            if best is None or ver > best[0]:
                best = (ver, parts[1], path)
    if not best:
        raise SystemExit("build_360convert: no .NET 10 runtime (Microsoft.NETCore.App 10.x) installed")
    shared = best[2]                                   # ...\dotnet\shared\Microsoft.NETCore.App
    return os.path.dirname(os.path.dirname(shared)), best[1]


def copy_dotnet(dst):
    """The installed .NET runtime's files a framework-dependent app needs, in the layout dotnet.exe expects."""
    src, version = dotnet_root()
    os.makedirs(dst)
    shutil.copy2(os.path.join(src, "dotnet.exe"), dst)
    for name, out in (("LICENSE.txt", "LICENSE.txt"), ("ThirdPartyNotices.txt", "ThirdPartyNotices.txt")):
        if os.path.isfile(os.path.join(src, name)):
            shutil.copy2(os.path.join(src, name), os.path.join(dst, out))
    fxr = sorted(glob.glob(os.path.join(src, "host", "fxr", "10.*")))
    if not fxr:
        raise SystemExit("build_360convert: no host\\fxr\\10.x in " + src)
    shutil.copytree(fxr[-1], os.path.join(dst, "host", "fxr", os.path.basename(fxr[-1])))
    shutil.copytree(os.path.join(src, "shared", "Microsoft.NETCore.App", version),
                    os.path.join(dst, "shared", "Microsoft.NETCore.App", version))
    return version


def licenses(site, out_path, base):
    """Python's, every bundled distribution's licence files, then the .NET pieces'."""
    import importlib.metadata as md
    parts = []
    for d in sorted(md.distributions(path=[site]), key=lambda d: d.metadata["Name"].lower()):
        files = [f for f in (d.files or []) if any(k in str(f).lower() for k in ("license", "copying", "notice"))
                 and not str(f).endswith((".py", ".pyc"))]
        parts.append("==== %s %s (%s) ====" % (d.metadata["Name"], d.version, d.metadata.get("License-Expression")
                                               or (d.metadata.get("License") or "").split("\n")[0]))
        for f in files:
            try:
                parts.append("---- " + str(f) + "\n" + f.locate().read_text(encoding="utf-8", errors="replace").strip())
            except OSError:
                pass
        parts.append("")
    with open(os.path.join(base, "LICENSE.txt"), encoding="utf-8", errors="replace") as f:
        parts.append("==== Python %s (python/LICENSE.txt) ====\n%s" % (sys.version.split()[0], f.read().strip()))
    with open(out_path, "w", encoding="utf-8", newline="\r\n") as f:
        f.write("The 360convert folder carries the following, under their licences.\n\n")
        f.write(DOTNET_NOTICES + "\n")
        f.write("\n".join(parts) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join(ROOT, "out", "release"))
    a = ap.parse_args()
    base = sys.base_prefix
    if os.name != "nt" or sys.maxsize <= 2 ** 32 or sys.version_info[:2] != (3, 13):
        raise SystemExit("build_360convert: the 64-bit Python 3.13 from python.org runs this (py -3.13)")
    out = os.path.join(a.out, "360convert")
    if os.path.isdir(out):
        shutil.rmtree(out)
    py, app = os.path.join(out, "python"), os.path.join(out, "app")
    os.makedirs(py)
    os.makedirs(app)

    for name in CORE:
        shutil.copy2(os.path.join(base, name), py)
    for name in sorted(os.listdir(os.path.join(base, "DLLs"))):
        if name.endswith((".pyd", ".dll")) and not name.lower().startswith(SKIP_DLLS):
            shutil.copy2(os.path.join(base, "DLLs", name), py)
    modules = stdlib_zip(os.path.join(base, "Lib"), os.path.join(py, TAG + ".zip"))
    with open(os.path.join(py, TAG + "._pth"), "w", newline="\r\n") as f:
        f.write("%s.zip\n.\n..\\app\n..\\app\\site-packages\n" % TAG)

    site = os.path.join(app, "site-packages")
    run([sys.executable, "-m", "pip", "install", "-q", "--disable-pip-version-check", "--no-compile",
         "--only-binary=:all:", "--target", site] + PACKAGES)
    for junk in glob.glob(os.path.join(site, "bin")) + glob.glob(os.path.join(site, "*", "tests")):
        shutil.rmtree(junk, ignore_errors=True)
    for src, dst in APP_FILES:
        os.makedirs(os.path.join(app, dst), exist_ok=True)
        shutil.copy2(os.path.join(ROOT, src), os.path.join(app, dst))
    shutil.copytree(os.path.join(ROOT, "converter", "spire_convert"), os.path.join(app, "spire_convert"),
                    ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))

    fmod = os.path.join(app, "fmod")
    run(["dotnet", "publish", os.path.join(ROOT, "tools", "fmod_metadata", "FmodMetadata.csproj"), "-c", "Release",
         "-p:UseAppHost=false", "-p:DebugType=none", "-p:GenerateDocumentationFile=false", "-o", fmod, "--nologo"])
    version = copy_dotnet(os.path.join(out, "dotnet"))

    with open(os.path.join(out, "360convert.cmd"), "w", newline="\r\n") as f:
        f.write("@echo off\n"
                "rem 360convert: converts your copy of Slay the Spire 2's art, sound and text for the Spire360 Xbox\n"
                "rem 360 port. It runs app\\convert360.py on the official Python in python\\ (signed by the Python\n"
                "rem Software Foundation), and makes the spire360 folder beside this file. Double-click it, or drop\n"
                "rem SlayTheSpire2.pck (or the game's folder) on it.\n"
                "cd /d \"%~dp0\"\n"
                "\"%~dp0python\\python.exe\" \"%~dp0app\\convert360.py\" %*\n")
    licenses(site, os.path.join(out, "360convert-licenses.txt"), base)

    # the folder's Python looks only inside the folder and finds everything the converter imports; its .NET runs
    # the FMOD library
    probe = ("import sys, os;"
             "root = os.path.abspath(sys.argv[1]).lower();"
             "assert all(os.path.abspath(p).lower().startswith(root) for p in sys.path if p), sys.path;"
             "import ctypes, hashlib, json, ssl, urllib.request, zipfile, multiprocessing, concurrent.futures, winreg;"
             "import numpy, PIL.Image, texture2ddecoder, etcpak, zstandard, soundfile, archspec.cpu;"
             "import convert, convert360;"
             "from spire_convert import audio, fonts, procedural, paths;"
             "ssl.create_default_context();"
             "assert soundfile.__libsndfile_version__, 'libsndfile';"
             "print('probe ok', sys.version.split()[0], 'numpy', numpy.__version__, 'Pillow', PIL.__version__,"
             " 'libsndfile', soundfile.__libsndfile_version__,"
             " [m for m in sys.modules if m.startswith('etcpak._')])")
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith(("PYTHON", "DOTNET"))}
    env["PATH"] = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "System32")
    r = subprocess.run([os.path.join(py, "python.exe"), "-c", probe, out], cwd=app, env=env,
                       capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("build_360convert: the folder's Python failed its probe:\n%s%s" % (r.stdout, r.stderr))
    print(r.stdout.strip())
    r = subprocess.run([os.path.join(out, "dotnet", "dotnet.exe"), "--list-runtimes"], env=env,
                       capture_output=True, text=True)
    if r.returncode or out.lower() not in r.stdout.lower():
        raise SystemExit("build_360convert: the folder's .NET failed its probe:\n%s%s" % (r.stdout, r.stderr))
    print("dotnet ok:", r.stdout.strip())

    size = sum(os.path.getsize(os.path.join(d, n)) for d, _, ns in os.walk(out) for n in ns)
    print("%d standard library modules, .NET %s, %.1f MB in all" % (modules, version, size / 1048576.0))
    archive = os.path.join(a.out, "360convert.zip")
    if os.path.exists(archive):
        os.remove(archive)
    shutil.make_archive(archive[:-4], "zip", a.out, "360convert")
    print("built %s (ship that folder whole; players run 360convert.cmd) and %s (%.1f MB)"
          % (out, archive, os.path.getsize(archive) / 1048576.0))


if __name__ == "__main__":
    main()
