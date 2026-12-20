#!/usr/bin/env python3
"""Build a self-contained Windows x64 folder for a Yac/YUI app.

The Yac executable is a single PE image, but app/native/libyui_*.so are PE
DLLs in disguise (named .so for the Linux dlopen path). They import SDL2 /
SDL2_ttf / SDL2_image and their MinGW runtime dependencies, so those DLLs must
sit next to the exe on a clean Windows machine. This script collects the PE
import closure recursively, copies the game/yui assets, and writes a runnable
folder (and zip by default).

Usage (from the repo root):
  python3 tools/package_win64.py \
      --exe build/test_tmp/main_tetris_new134.exe \
      --out build/dist/yac-tetris-win64 \
      --mingw-bin E:/soft/msys2/mingw64/bin
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import zipfile


def find_mingw_bin(explicit):
    cands = []
    if explicit:
        cands.append(explicit)
    env = os.environ.get("MINGW_BIN")
    if env:
        cands.append(env)
    for tool in ("objdump", "gcc"):
        p = shutil.which(tool)
        if p:
            cands.append(os.path.dirname(p))
    cands += [
        r"E:\soft\msys2\mingw64\bin",
        r"C:\msys64\mingw64\bin",
        r"C:\msys2\mingw64\bin",
    ]
    for c in cands:
        if not c or not os.path.isdir(c):
            continue
        if (os.path.exists(os.path.join(c, "objdump.exe")) or
                os.path.exists(os.path.join(c, "objdump"))) and \
           os.path.exists(os.path.join(c, "SDL2.dll")):
            return os.path.abspath(c)
    raise SystemExit("cannot locate MinGW bin dir with objdump.exe and SDL2.dll; pass --mingw-bin")


def pe_deps(objdump, path):
    out = subprocess.check_output([objdump, "-p", path], text=True,
                                  encoding="utf-8", errors="replace")
    return re.findall(r"DLL Name: (.+)", out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True, help="compiled app exe")
    ap.add_argument("--out", required=True, help="output folder")
    ap.add_argument("--exe-name", default="tetris.exe")
    ap.add_argument("--mingw-bin", default=None)
    ap.add_argument("--yui-assets", default=None)
    ap.add_argument("--no-zip", action="store_true")
    args = ap.parse_args()

    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    mingw = find_mingw_bin(args.mingw_bin)
    objdump = os.path.join(mingw, "objdump.exe")
    if not os.path.exists(objdump):
        objdump = os.path.join(mingw, "objdump")

    exe = os.path.abspath(args.exe)
    out = os.path.abspath(args.out)
    if not os.path.isfile(exe):
        raise SystemExit("missing exe: " + exe)
    native = os.path.join(repo, "app", "native")
    libs = ["libyui_yac.so", "libyui_canvas.so"]
    for lib in libs:
        if not os.path.isfile(os.path.join(native, lib)):
            raise SystemExit("missing native library: " + os.path.join(native, lib))

    yui_assets = args.yui_assets or os.environ.get("YUI_ASSETS")
    if not yui_assets:
        cand = os.path.join(os.path.dirname(repo), "yui", "app", "assets")
        if os.path.isdir(cand):
            yui_assets = cand
    if not yui_assets or not os.path.isdir(yui_assets):
        raise SystemExit("cannot locate yui app/assets; pass --yui-assets")
    game_assets = os.path.join(repo, "app", "js", "assets")
    app_json = os.path.join(repo, "app", "js", "yac-app.json")
    for p in (game_assets, app_json):
        if not os.path.exists(p):
            raise SystemExit("missing app asset: " + p)

    if os.path.isdir(out):
        shutil.rmtree(out)
    os.makedirs(out)

    shutil.copy2(exe, os.path.join(out, args.exe_name))
    for lib in libs:
        shutil.copy2(os.path.join(native, lib), os.path.join(out, lib))

    # Recursive PE import closure from the MinGW bin directory. Names absent
    # from that directory are Windows system DLLs (kernel32, user32, ...).
    entries = {name.lower(): name for name in os.listdir(mingw)}
    queue = []
    seen = set()
    for lib in libs:
        for d in pe_deps(objdump, os.path.join(native, lib)):
            queue.append(d)
    bundled = []
    total_bytes = 0
    while queue:
        name = queue.pop(0)
        key = name.lower()
        if key in seen:
            continue
        seen.add(key)
        actual = entries.get(key)
        if not actual:
            continue
        src = os.path.join(mingw, actual)
        if not os.path.isfile(src):
            continue
        shutil.copy2(src, os.path.join(out, actual))
        sz = os.path.getsize(src)
        bundled.append((actual, sz))
        total_bytes += sz
        for d in pe_deps(objdump, src):
            if d.lower() not in seen:
                queue.append(d)

    # App layout matches the in-tree spellings the browser stub probes from
    # the executable directory: app/js/yac-app.json, app/js/assets/, assets/.
    os.makedirs(os.path.join(out, "app", "js"))
    shutil.copytree(game_assets, os.path.join(out, "app", "js", "assets"))
    shutil.copy2(app_json, os.path.join(out, "app", "js", "yac-app.json"))
    shutil.copytree(yui_assets, os.path.join(out, "assets"))

    readme = (
        "Yac Tetris (Windows x86_64 portable)\r\n"
        "\r\n"
        "Run tetris.exe (double-click). Keep this whole folder together:\r\n"
        "  tetris.exe\r\n"
        "  libyui_yac.so / libyui_canvas.so  (PE DLLs, kept .so for Yac)\r\n"
        "  *.dll                             (SDL2 + MinGW runtime deps)\r\n"
        "  app/js/yac-app.json, app/js/assets/\r\n"
        "  assets/                           (fonts/themes for YUI)\r\n"
        "\r\n"
        "Paths are resolved relative to the exe, so a shortcut/other cwd is OK.\r\n"
        "Optional environment overrides:\r\n"
        "  YAC_YUI_LIB=<path to libyui_yac.so>\r\n"
        "  YAC_YUI_CANVAS_LIB=<path to libyui_canvas.so>\r\n"
        "  YAC_ASSETS=<dir containing assets/...>\r\n"
        "  YUI_ASSETS=<yui asset dir with Roboto-Regular.ttf>\r\n"
        "  YAC_APP_JSON=<yac-app.json path>\r\n"
    )
    with open(os.path.join(out, "README.txt"), "w", encoding="utf-8", newline="") as f:
        f.write(readme)

    total = sum(os.path.getsize(os.path.join(dp, fn))
                for dp, _, fns in os.walk(out) for fn in fns)
    print("out:", out)
    print("dlls:", len(bundled), "bytes:", total_bytes)
    for n, sz in bundled:
        print("  %-36s %9d" % (n, sz))
    print("total bytes:", total)

    if not args.no_zip:
        zip_path = out + ".zip"
        if os.path.exists(zip_path):
            os.remove(zip_path)
        root_name = os.path.basename(out)
        files = []
        for dp, _, fns in os.walk(out):
            for fn in fns:
                full = os.path.join(dp, fn)
                rel = os.path.relpath(full, out)
                files.append((full, os.path.join(root_name, rel)))
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED,
                             compresslevel=1) as zf:
            for full, arc in files:
                zf.write(full, arc)
        print("zip:", zip_path, "bytes:", os.path.getsize(zip_path))


if __name__ == "__main__":
    main()
