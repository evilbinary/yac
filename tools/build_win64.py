#!/usr/bin/env python3
"""One-shot Windows x64 build + portable package.

Pipeline:
  1. rebuild app/js/js.exe from src-self,pkg,app
  2. translate the untouched main.js -> build/test_tmp/main_opt26.yac
  3. compile the app with build/yc_tmp/yc_a.exe
  4. call tools/package_win64.py, which recursively collects every imported
     MinGW/SDL DLL plus app/yui assets and writes build/dist/*.zip

Usage (from repo root):
  python3 tools/build_win64.py
  make dist-win64
"""
import argparse
import os
import shutil
import subprocess
import sys


def run(cmd, cwd, env=None):
    print("+", " ".join(cmd), flush=True)
    subprocess.check_call(cmd, cwd=cwd, env=env)


def pick_compiler(repo, explicit):
    cands = []
    if explicit:
        cands.append(explicit)
    exe = ".exe" if os.name == "nt" else ""
    cands += [
        os.path.join(repo, "build", "yc_tmp", "yc_a" + exe),
        os.path.join(repo, "build", "yc_tmp", "yc_a"),
        os.path.join(repo, "yc_a" + exe),
        os.path.join(repo, "yc_a"),
        os.path.join(repo, "yc" + exe),
        os.path.join(repo, "yc"),
    ]
    for c in cands:
        if c and os.path.isfile(c):
            return os.path.abspath(c)
    raise SystemExit("cannot find yc_a compiler; run `make yc_a` first")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--main-js", default="main.js")
    ap.add_argument("--out", default="build/dist/yac-tetris-win64")
    ap.add_argument("--exe-name", default="tetris.exe")
    ap.add_argument("--exe-out", default="build/test_tmp/main_tetris_win64.exe")
    ap.add_argument("--yac-out", default="build/test_tmp/main_opt26.yac")
    ap.add_argument("--yac", default=None, help="compiler path (default: build/yc_tmp/yc_a.exe)")
    ap.add_argument("--mingw-bin", default=None)
    ap.add_argument("--yui-assets", default=None)
    ap.add_argument("--skip-js", action="store_true", help="reuse existing app/js/js.exe")
    ap.add_argument("--skip-translate", action="store_true", help="reuse existing --yac-out")
    ap.add_argument("--no-zip", action="store_true")
    args = ap.parse_args()

    repo = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    exe_ext = ".exe" if os.name == "nt" else ""
    yc = pick_compiler(repo, args.yac)
    main_js = os.path.join(repo, args.main_js)
    if not os.path.isfile(main_js):
        raise SystemExit("missing main.js: " + main_js)
    for rel in ("build/test_tmp", "build/dist"):
        os.makedirs(os.path.join(repo, rel), exist_ok=True)

    js_exe = os.path.join(repo, "app", "js", "js" + exe_ext)
    if not args.skip_js or not os.path.isfile(js_exe):
        run([yc, "--pkg", "src-self,pkg,app", "--link", "yc.compiler=embed",
             "app/js/main.yac", "-o", "app/js/js" + exe_ext], repo)
        try:
            os.chmod(js_exe, 0o755)
        except OSError:
            pass

    yac_out = os.path.join(repo, args.yac_out)
    if not args.skip_translate:
        os.makedirs(os.path.dirname(yac_out), exist_ok=True)
        run([js_exe, "--dump-yac", main_js, "--pkg", "app",
             "--alias", "js.browser=js.browser", "--out", yac_out], repo)

    exe_out = os.path.join(repo, args.exe_out)
    os.makedirs(os.path.dirname(exe_out), exist_ok=True)
    env = os.environ.copy()
    env["YAC_NO_PROF_HOOKS"] = "1"
    run([yc, "-g", "--pkg", "app", yac_out, "-o", exe_out], repo, env=env)

    out = os.path.join(repo, args.out)
    pkg = [sys.executable, os.path.join(repo, "tools", "package_win64.py"),
           "--exe", exe_out, "--out", out, "--exe-name", args.exe_name]
    if args.mingw_bin:
        pkg += ["--mingw-bin", args.mingw_bin]
    if args.yui_assets:
        pkg += ["--yui-assets", args.yui_assets]
    if args.no_zip:
        pkg += ["--no-zip"]
    run(pkg, repo)

    print("portable:", out)
    if not args.no_zip:
        print("archive: ", out + ".zip")


if __name__ == "__main__":
    main()
