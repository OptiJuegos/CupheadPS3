#!/usr/bin/env python3
"""Build the 360convert folder: the official, signed Python from python.org running the conversion tools' sources.

    py -3.13 tools/build_convert360.py [--out dist]

    dist/360convert/
      360convert.cmd    what players run: double-click it, or drop Cuphead.exe (or the Cuphead folder) on it; the
                        cuphead360 folder is made beside it
      python/           the Python that runs this script, laid out as python.org's embeddable package: python.exe,
                        python3XY.dll, python3.dll, the C runtime, the extension modules (.pyd) and their DLLs, the
                        standard library compiled into python3XY.zip, python3XY._pth (its paths: no installed Python,
                        PYTHONPATH or user folder is looked at), Python's LICENSE.txt, and site-packages/ with the
                        conversion's packages (UnityPy, numpy, Pillow, texture2ddecoder, lz4, soundfile and what they
                        require) copied as pip installed them, without their launcher programs
      app/              tools/ (tools/convert360.py and the tools it runs), console/ (artscale.txt, readahead.txt,
                        learned/: the read-ahead lists, work/console/learned's, the PC bot's, where there are any, then
                        console/learned's, the console's plays, over them) and THIRD_PARTY_NOTICES.txt
      THIRD_PARTY_NOTICES.txt   the same notices, written here from the bundled packages' own license files
    dist/360convert.zip the folder, zipped (what a release carries)

Antivirus engines and browsers flagged the PyInstaller builds of isaac360's 360convert.exe, whatever their bootloader
(VirusTotal: DeepInstinct 1 of 61): a new, unsigned program. Cuphead360's 360convert.exe was one too. Now no program
of ours is in the folder: python.exe, its DLLs and modules carry the Python Software Foundation's signature and the C
runtime Microsoft's; the packages are the wheels pip installs. The file dialog is Windows' own (comdlg32 through
ctypes), so Tcl/Tk isn't carried. Needs the 64-bit Python 3.13 from python.org with the conversion's packages
(docs/BUILDING.md: UnityPy==1.25.4 numpy Pillow texture2ddecoder lz4 soundfile). Ends with the folder's probe (its
Python looks only inside the folder) and convert360.py's --selftest run through it (the packages load; no game needed).
"""
import argparse
import importlib.metadata as md
import os
import py_compile
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TAG = "python%d%d" % sys.version_info[:2]
# convert360.py and the tools it runs (and the tools they import)
TOOLS = ("convert360", "convert_objects", "convert_textures", "convert_console", "cluster_console", "simplify_meshes",
         "scale_pages", "convert_audio", "stage_console", "chob", "bundle_names")
TOP = ("UnityPy", "numpy", "Pillow", "texture2ddecoder", "lz4", "soundfile")
# Python's own files: the program, its DLLs and license
CORE = ["python.exe", TAG + ".dll", "python3.dll", "vcruntime140.dll", "vcruntime140_1.dll", "LICENSE.txt"]
# extension modules not carried: Tk (the dialog is Windows' own) and CPython's test modules
SKIP_DLLS = re.compile(r"^(_tkinter\.pyd|tcl\d+t\.dll|tk\d+t\.dll|_test\w*\.pyd|_ctypes_test\.pyd)$", re.I)
# standard library folders no conversion uses (the embeddable package leaves out the same, and the tests)
SKIP_DIRS = {"site-packages", "test", "tests", "idle_test", "idlelib", "tkinter", "turtledemo", "ensurepip", "venv",
             "__pycache__", "pydoc_data", "__phello__"}

NOTES = """The 360convert folder holds Cuphead360's conversion tools (https://github.com/dougieprishpreed/cuphead360) as
Python sources, the Python runtime from python.org (PSF License: python/LICENSE.txt, which also lists the licenses of
the libraries Python itself carries) and the packages below, each under its own license (texts follow).

FMOD: UnityPy decodes the game's sound banks with the FMOD Engine library (fmod.dll, from the fmod_toolkit package):
FMOD Engine, copyright Firelight Technologies Pty Ltd. (https://www.fmod.com).
libsndfile (LGPL-2.1, https://libsndfile.github.io/libsndfile/), with libvorbis and libogg (BSD), encodes the sounds:
it is the separate DLL that the soundfile package carries.
"""


def deps(names):
    """The distributions named and everything they require (their extras left out)."""
    seen, todo = {}, list(names)
    while todo:
        n = todo.pop()
        key = re.sub(r"[-_.]+", "-", n).lower()
        if key in seen:
            continue
        try:
            d = md.distribution(n)
        except md.PackageNotFoundError:
            continue
        seen[key] = d
        for r in d.requires or []:
            if "extra ==" in r:
                continue
            todo.append(re.split(r"[ ;<>=!~\[(]", r, maxsplit=1)[0])
    return seen


def notices(path):
    out = [NOTES]
    for key, d in sorted(deps(TOP).items()):
        texts = []
        for f in d.files or []:
            base = os.path.basename(str(f)).upper()
            if base.startswith(("LICENSE", "LICENCE", "COPYING", "NOTICE", "AUTHORS")):
                try:
                    texts.append(open(f.locate(), encoding="utf-8", errors="replace").read().strip())
                except (OSError, UnicodeDecodeError):
                    pass
        lic = d.metadata.get("License-Expression") or d.metadata.get("License") or ""
        out.append("=" * 78 + "\n%s %s%s\n%s" % (d.metadata["Name"], d.version, (" (" + lic.splitlines()[0] + ")") if lic else "",
                                                d.metadata.get("Home-page") or ""))
        out.extend(texts or ["(no license file in the package; see its project page)"])
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n\n".join(out) + "\n")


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
                        continue                    # a file meant not to compile (none outside the tests)
                    z.write(pyc, rel[:-3] + ".pyc")
                    count += 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    return count


def site_packages(dst):
    """The conversion's packages, each distribution's files as pip installed them (its RECORD), into dst: none from
    outside its site-packages (launchers in Scripts), no programs, no stale bytecode, no test folders (numpy's 10 MB)."""
    count, size = 0, 0
    for key, d in sorted(deps(TOP).items()):
        base = os.path.abspath(str(d.locate_file("")))
        for f in d.files or []:
            src = os.path.abspath(str(f.locate()))
            rel = os.path.relpath(src, base)
            parts = rel.split(os.sep)
            if rel.startswith("..") or "__pycache__" in parts or "tests" in parts[:-1] or rel.lower().endswith((".exe", ".pyc")):
                continue
            if not os.path.isfile(src):
                continue
            out = os.path.join(dst, rel)
            os.makedirs(os.path.dirname(out), exist_ok=True)
            shutil.copy2(src, out)
            count += 1
            size += os.path.getsize(out)
    return count, size


CMD = """@echo off
rem 360convert: turns your own copy of Cuphead (Steam) into the game data Cuphead360's Xbox 360 build reads. It runs
rem app\\tools\\convert360.py on the official Python in python\\ (signed by the Python Software Foundation), and makes
rem the cuphead360 folder beside this file. Double-click it, or drop Cuphead.exe (or your Cuphead folder) on it.
rem Options: app\\tools\\convert360.py --help (--game, --workers, --work, --keep-work, --no-pause, --licenses, --selftest).
cd /d "%~dp0"
"%~dp0python\\python.exe" "%~dp0app\\tools\\convert360.py" %*
"""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "dist"))
    a = ap.parse_args()
    base = sys.base_prefix
    if os.name != "nt" or sys.maxsize <= 2 ** 32:
        raise SystemExit("build_convert360: a 64-bit Windows Python from python.org runs this")
    missing = [n for n in TOP if n.lower() not in {re.sub(r"[-_.]+", "-", k) for k in deps(TOP)}]
    if missing:
        raise SystemExit("build_convert360: the conversion's packages aren't installed: %s" % ", ".join(missing))
    out = os.path.join(os.path.abspath(a.out), "360convert")
    if os.path.isdir(out):
        shutil.rmtree(out)
    for old in ("360convert.exe", "360convert-THIRD_PARTY_NOTICES.txt", "360convert.zip"):   # the PyInstaller build's
        p = os.path.join(os.path.dirname(out), old)
        if os.path.isfile(p):
            os.remove(p)
    py = os.path.join(out, "python")
    app = os.path.join(out, "app")
    os.makedirs(py)
    os.makedirs(os.path.join(app, "tools"))
    os.makedirs(os.path.join(app, "console", "learned"))
    for name in CORE:
        shutil.copy2(os.path.join(base, name), py)
    dlls = 0
    for name in sorted(os.listdir(os.path.join(base, "DLLs"))):
        if name.lower().endswith((".pyd", ".dll")) and not SKIP_DLLS.match(name):
            shutil.copy2(os.path.join(base, "DLLs", name), py)
            dlls += 1
    modules = stdlib_zip(os.path.join(base, "Lib"), os.path.join(py, TAG + ".zip"))
    packages, pkg_size = site_packages(os.path.join(py, "site-packages"))
    with open(os.path.join(py, TAG + "._pth"), "w", newline="\r\n") as f:
        f.write("%s.zip\n.\nsite-packages\n..\\app\\tools\n" % TAG)

    for t in TOOLS:
        shutil.copy2(os.path.join(ROOT, "tools", t + ".py"), os.path.join(app, "tools"))
    for name in ("artscale.txt", "readahead.txt"):
        shutil.copy2(os.path.join(ROOT, "console", name), os.path.join(app, "console"))
    lists = {}
    for src in (os.path.join(ROOT, "work", "console", "learned"), os.path.join(ROOT, "console", "learned")):
        if os.path.isdir(src):
            for f in os.listdir(src):
                if f.endswith(".txt"):
                    shutil.copy2(os.path.join(src, f), os.path.join(app, "console", "learned", f))
                    lists[f] = src
    print("read-ahead lists: %d scenes" % len(lists))
    notices(os.path.join(app, "THIRD_PARTY_NOTICES.txt"))
    shutil.copy2(os.path.join(app, "THIRD_PARTY_NOTICES.txt"), out)
    with open(os.path.join(out, "360convert.cmd"), "w", newline="\r\n") as f:
        f.write(CMD)

    # The folder's Python looks only inside the folder and finds what the conversion imports; then the converter's own
    # selftest through it (every tool and UnityPy module, FMOD, the texture codecs, a Vorbis encode, the dialog's DLL).
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PYTHON")}
    probe = ("import sys, os;"
             "assert all(os.path.abspath(p).lower().startswith(sys.argv[1].lower()) for p in sys.path), sys.path;"
             "import multiprocessing, concurrent.futures, ctypes, numpy, PIL, UnityPy, soundfile, lz4.block;"
             "print('probe ok: Python', sys.version.split()[0], 'numpy', numpy.__version__, 'UnityPy', UnityPy.__version__)")
    r = subprocess.run([os.path.join(py, "python.exe"), "-c", probe, out], cwd=out, env=env, capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("build_convert360: the folder's Python failed its probe:\n%s%s" % (r.stdout, r.stderr))
    print(r.stdout.strip())
    r = subprocess.run([os.path.join(py, "python.exe"), os.path.join(app, "tools", "convert360.py"), "--selftest", "--no-pause"],
                       cwd=out, env=env, capture_output=True, text=True, timeout=600,
                       creationflags=0x08000000 if os.name == "nt" else 0)
    print(r.stdout + r.stderr)
    if r.returncode:
        return r.returncode
    # bytecode the probe and selftest wrote stays out of what ships
    for d, dirs, _ in os.walk(out):
        for n in list(dirs):
            if n == "__pycache__":
                shutil.rmtree(os.path.join(d, n))
                dirs.remove(n)
    size = sum(os.path.getsize(os.path.join(d, n)) for d, _, ns in os.walk(out) for n in ns)
    zpath = os.path.join(os.path.dirname(out), "360convert.zip")
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
        for d, dirs, names in os.walk(out):
            dirs.sort()
            for n in sorted(names):
                p = os.path.join(d, n)
                z.write(p, os.path.relpath(p, os.path.dirname(out)))
    print("%d extension modules and DLLs, %d standard library modules, %d package files (%.0f MB); %.0f MB in all"
          % (dlls, modules, packages, pkg_size / 2**20, size / 2**20))
    print("built %s (ship that folder whole; players run 360convert.cmd) and %s (%.0f MB)"
          % (out, zpath, os.path.getsize(zpath) / 2**20))
    return 0


if __name__ == "__main__":
    sys.exit(main())
