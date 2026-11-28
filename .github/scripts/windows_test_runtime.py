"""Exact cache of Windows CTest runtime files, never objects, CTest definitions or results."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


REPOS = ("onedice-cpp-lib", "dicescript-c-lib", "CatOfficial", "vcpkg")
RUNTIME = Path("main/server/build/tests/Release")
BUNDLE = Path("windows-test-bundle")
REQUIRED = {"dice-next-tests.exe", "dice-next-lua-tests.exe", "dice-next-mcp-probe.exe",
            "lib/curl/curl.exe", "lib/curl/copyright"}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def cache_key(root, env):
    # A docs-only commit doesn't invalidate the binaries. server/ includes the
    # source build counter, CMake flags, manifests and vendored code.
    versions = {"main": subprocess.check_output(
        ["git", "-C", str(root / "main"), "ls-tree", "HEAD", "--", "server", "tools", ".github"],
        text=True).strip()}
    for repo in REPOS:
        versions[repo] = subprocess.check_output(
            ["git", "-C", str(root / repo), "rev-parse", "HEAD"], text=True).strip()
    # __FILE__ is used to locate test fixtures, so binaries are not portable
    # between different checkout paths even when their Git commits match.
    inputs = dict(workspace=str(root.resolve()), commits=versions)
    for key in ("ImageOS", "ImageVersion", "RUNNER_ARCH", "TEST_TRIPLET"):
        if not env.get(key):
            raise ValueError(f"Missing runner identity: {key}")
        inputs[key] = env[key]
    build = root / "main/server/build/CMakeFiles"
    for lang in ("C", "CXX"):
        compiler, = build.glob(f"*/CMake{lang}Compiler.cmake")
        inputs[compiler.name] = (compiler.parent.name, digest(compiler.read_bytes()))
    # Installed feature sets and ABIs, independent of vcpkg installation order.
    status = (root / "vcpkg/installed/vcpkg/status").read_text(encoding="utf-8").strip()
    if not status:
        raise ValueError("Missing installed vcpkg package inventory")
    inputs["packages"] = sorted(status.split("\n\n"))
    return "windows-test-runtime-v1-" + digest(json.dumps(inputs, sort_keys=True).encode())


def inventory(directory):
    files = {path.relative_to(directory).as_posix(): digest(path.read_bytes())
             for path in directory.rglob("*") if path.is_file()}
    if REQUIRED - files.keys() or not any(name.lower().endswith(".dll") for name in files):
        raise ValueError("Incomplete Windows test runtime (tests, probe, DLLs or curl missing)")
    return files


def pack(runtime, bundle):
    # Include app-local DLLs and resources placed by CMake POST_BUILD, but not
    # linker/debug intermediates. Never copy CMake's build tree into a cache.
    shutil.copytree(runtime, bundle / "runtime",
                    ignore=shutil.ignore_patterns("*.pdb", "*.ilk", "*.lib", "*.exp"))
    (bundle / "manifest.json").write_text(json.dumps(inventory(bundle / "runtime")), encoding="utf-8")


def install(bundle, runtime):
    staged = bundle / "runtime"
    if inventory(staged) != json.loads((bundle / "manifest.json").read_text(encoding="utf-8")):
        raise ValueError("Windows test runtime checksum mismatch; compiling from source")
    # Same workspace volume. No partially restored DLLs in the build on a miss.
    runtime.parent.mkdir(parents=True, exist_ok=True)
    if runtime.exists():
        runtime.rmdir()  # Only an empty, freshly configured output directory.
    staged.rename(runtime)


if __name__ == "__main__":
    mode, = sys.argv[1:]
    if mode == "key":
        print("key=" + cache_key(Path.cwd(), os.environ))
    elif mode == "pack":
        pack(RUNTIME, BUNDLE)
    elif mode == "install":
        install(BUNDLE, RUNTIME)
    else:
        raise SystemExit("Expected key, pack or install")
