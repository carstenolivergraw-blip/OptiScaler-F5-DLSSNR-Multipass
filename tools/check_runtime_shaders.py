"""Compiles the shaders OptiScaler builds at runtime (FinishedFx, RCAS) with the bundled fxc, as the game would.

A mistake in them shows nowhere else: the game would only log "the shaders could not be made" and quietly drop the
effects. Usage: python tools/check_runtime_shaders.py  (Windows, from the repository root)
"""
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FXC = os.path.join(ROOT, "OptiScaler", "shaders", "shader_tools", "fxc.exe")


def raw_strings(path):
    text = open(path, encoding="utf-8").read()
    return {m.group(1): m.group(2) for m in re.finditer(r'const char\* (k\w+) = R"\((.*?)\)";', text, re.S)}


def compile_one(name, source, entry="CSMain"):
    with tempfile.NamedTemporaryFile("w", suffix=".hlsl", delete=False) as f:
        f.write(source)
        path = f.name
    out = path + ".cso"
    r = subprocess.run([FXC, "/nologo", "/T", "cs_5_0", "/E", entry, "/O3", "/Fo", out, path],
                       capture_output=True, text=True)
    for p in (path, out):
        try:
            os.remove(p)
        except OSError:
            pass
    ok = r.returncode == 0
    print(("ok    " if ok else "FAIL  ") + name + (" (" + entry + ")" if entry != "CSMain" else ""))
    if not ok:
        print(r.stdout + r.stderr)
    return ok


def main():
    ok = True
    fx = raw_strings(os.path.join(ROOT, "OptiScaler", "shaders", "finishedfx", "FinishedFx_Dx12.cpp"))
    head = fx["kCommon"] + fx["kHudWeight"]
    for name in ("kHudLearn", "kHudRestore", "kHudRestoreInPlace", "kRealism", "kSunFind", "kDeband", "kStable",
                 "kEyeMeasure", "kFinish", "kSharpAdapt"):
        ok &= compile_one("FinishedFx " + name, head + fx[name])
    for name in ("kLight", "kLightHalf"):
        ok &= compile_one("FinishedFx " + name, head + fx["kLightParts"] + fx[name])

    rc = raw_strings(os.path.join(ROOT, "OptiScaler", "shaders", "rcas", "RCAS_Dx12.cpp"))
    for name in ("kColourCode", "kSkinMixCode", "kSkinMixInPlaceCode"):
        ok &= compile_one("RCAS " + name, rc["kColourCommon"] + rc[name])
    ok &= compile_one("RCAS kGrainCode", rc["kGrainCode"])
    ok &= compile_one("RCAS kCloudCode", rc["kCloudCode"])
    ok &= compile_one("RCAS kDofCode", rc["kDofCode"], "CSFocus")
    ok &= compile_one("RCAS kDofCode", rc["kDofCode"], "CSMain")
    print("All runtime shaders compile." if ok else "Some runtime shaders do not compile.")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
