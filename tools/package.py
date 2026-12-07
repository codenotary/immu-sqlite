#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Build the npm package and the Python wheels from release tarballs.

The tarballs are the ones `make dist` writes
(immu-sqlite-<version>-<os>-<arch>.tar.gz, one per platform). The packages
carry exactly those binaries, so what is published is what CI tested.

    python3 tools/package.py npm   --out build/pkg/npm   TARBALL...
    python3 tools/package.py wheel --out build/pkg/wheel TARBALL... [--plat KEY=TAG]

npm:   one package with prebuilds/<platform>-<arch>/immu.<ext> for every
       tarball, the loader, the monitor probe and immu-monitor. Publish with
       `npm publish build/pkg/npm`.
wheel: one wheel per tarball, py3-none-<platform tag>, with the binary next
       to immu_sqlite/__init__.py. Default tags: macOS 11 (arm64), 10.15
       (x86_64) and manylinux_2_28; --plat overrides one (KEY like linux-x64).

Every version must agree: src/immu.h, the tarball names,
bindings/node/package.json and bindings/python/pyproject.toml. Needs Python
3.11 or later (tomllib). Output is reproducible: fixed timestamps and order.
"""
import argparse
import base64
import hashlib
import io
import json
import os
import re
import shutil
import sys
import tarfile
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAME_RE = re.compile(r"immu-sqlite-(?P<ver>[0-9][^-]*(?:-[a-z]+[0-9.]*)?)-(?P<os>darwin|linux|windows)-(?P<arch>[a-z0-9_]+)\.tar\.gz$")
ARCH = {"x86_64": "x64", "amd64": "x64", "aarch64": "arm64", "arm64": "arm64"}
SOEXT = {"darwin": "dylib", "linux": "so", "windows": "dll"}
WHEEL_TAG = {
    "darwin-arm64": "macosx_11_0_arm64",
    "darwin-x64": "macosx_10_15_x86_64",
    "linux-x64": "manylinux_2_28_x86_64",
    "linux-arm64": "manylinux_2_28_aarch64",
}
ZIP_TIME = (2026, 1, 1, 0, 0, 0)  # fixed, for reproducible wheels


def die(msg):
    sys.exit("package.py: " + msg)


def source_version():
    with open(os.path.join(ROOT, "src", "immu.h")) as f:
        m = re.search(r'#define IMMU_VERSION "([^"]+)"', f.read())
    if not m:
        die("IMMU_VERSION not found in src/immu.h")
    return m.group(1)


def pyproject():
    try:
        import tomllib
    except ImportError:
        die("needs Python 3.11 or later (tomllib)")
    with open(os.path.join(ROOT, "bindings", "python", "pyproject.toml"), "rb") as f:
        return tomllib.load(f)["project"]


def tarballs(paths, version):
    """[(key, os, path)] for each tarball; checks names and versions."""
    out = []
    for p in paths:
        m = NAME_RE.search(os.path.basename(p))
        if not m:
            die(f"not a release tarball name: {p}")
        if m["ver"] != version:
            die(f"{p}: version {m['ver']}, source says {version}")
        arch = ARCH.get(m["arch"])
        if not arch:
            die(f"{p}: unknown architecture {m['arch']}")
        key = f"{m['os']}-{arch}"
        if any(k == key for k, _, _ in out):
            die(f"two tarballs for {key}")
        out.append((key, m["os"], p))
    if not out:
        die("no tarballs given")
    return sorted(out)


def binary(path, osname):
    """(file name, bytes) of the loadable library inside a tarball."""
    want = "immu." + SOEXT[osname]
    with tarfile.open(path) as t:
        for m in t.getmembers():
            if m.isfile() and os.path.basename(m.name) == want:
                return want, t.extractfile(m).read()
    die(f"{path}: no {want} inside")


def read(*parts):
    with open(os.path.join(ROOT, *parts), "rb") as f:
        return f.read()


# ---------------------------------------------------------------- npm

def build_npm(args, version):
    pkg = json.loads(read("bindings", "node", "package.json"))
    if pkg["version"] != version:
        die(f"bindings/node/package.json version {pkg['version']}, source says {version}")
    out = args.out
    if os.path.exists(out):
        shutil.rmtree(out)
    os.makedirs(out)

    def put(rel, data, mode=0o644):
        dst = os.path.join(out, rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "wb") as f:
            f.write(data)
        os.chmod(dst, mode)

    for rel in ("index.mjs", "monitor.mjs", "README.md", "package.json"):
        put(rel, read("bindings", "node", rel))
    put("LICENSE", read("LICENSE"))
    put("NOTICE", read("NOTICE"))
    put("monitor/immu-monitor.mjs", read("monitor", "immu-monitor.mjs"), 0o755)
    put("monitor/recorder.mjs", read("monitor", "recorder.mjs"))
    put("monitor/README.md", read("monitor", "README.md"))
    for name in sorted(os.listdir(os.path.join(ROOT, "monitor", "public"))):
        put("monitor/public/" + name, read("monitor", "public", name))
    for key, osname, path in tarballs(args.tarballs, version):
        fname, data = binary(path, osname)
        put(f"prebuilds/{key}/{fname}", data, 0o755)
        print(f"npm: prebuilds/{key}/{fname} ({len(data)} bytes)")
    print(f"npm: {out} (immu-sqlite {version}); publish with: npm publish {out}")


# ---------------------------------------------------------------- wheels

def b64hash(data):
    return "sha256=" + base64.urlsafe_b64encode(hashlib.sha256(data).digest()).rstrip(b"=").decode()


def metadata(proj, version):
    readme = read("bindings", "python", proj.get("readme", "README.md")).decode()
    lines = [
        "Metadata-Version: 2.4",
        f"Name: {proj['name']}",
        f"Version: {version}",
        f"Summary: {proj['description']}",
        f"License-Expression: {proj['license']}",
        "License-File: LICENSE",
        "License-File: NOTICE",
        f"Requires-Python: {proj['requires-python']}",
        f"Keywords: {','.join(proj.get('keywords', []))}",
    ]
    lines += [f"Classifier: {c}" for c in proj.get("classifiers", [])]
    lines += [f"Project-URL: {k}, {v}" for k, v in proj.get("urls", {}).items()]
    lines += ["Description-Content-Type: text/markdown", "", readme]
    return "\n".join(lines).encode()


def build_wheel(args, version):
    proj = pyproject()
    if proj["version"] != version:
        die(f"bindings/python/pyproject.toml version {proj['version']}, source says {version}")
    init = read("bindings", "python", "immu_sqlite", "__init__.py").decode()
    init, n = re.subn(r'__version__ = "[^"]*"', f'__version__ = "{version}"', init)
    if n != 1:
        die("__version__ not found in immu_sqlite/__init__.py")
    tags = dict(WHEEL_TAG)
    for kv in args.plat or []:
        k, _, v = kv.partition("=")
        tags[k] = v
    os.makedirs(args.out, exist_ok=True)
    dist = f"immu_sqlite-{version}.dist-info"
    for key, osname, path in tarballs(args.tarballs, version):
        if key not in tags:
            die(f"no wheel platform tag for {key} (pass --plat {key}=TAG)")
        tag = f"py3-none-{tags[key]}"
        fname, data = binary(path, osname)
        files = [
            ("immu_sqlite/__init__.py", init.encode(), 0o644),
            (f"immu_sqlite/{fname}", data, 0o755),
            (f"{dist}/licenses/LICENSE", read("LICENSE"), 0o644),
            (f"{dist}/licenses/NOTICE", read("NOTICE"), 0o644),
            (f"{dist}/METADATA", metadata(proj, version), 0o644),
            (f"{dist}/WHEEL", f"Wheel-Version: 1.0\nGenerator: immu-sqlite tools/package.py\nRoot-Is-Purelib: false\nTag: {tag}\n".encode(), 0o644),
        ]
        record = "".join(f"{n},{b64hash(d)},{len(d)}\n" for n, d, _ in files) + f"{dist}/RECORD,,\n"
        files.append((f"{dist}/RECORD", record.encode(), 0o644))
        whl = os.path.join(args.out, f"immu_sqlite-{version}-{tag}.whl")
        with zipfile.ZipFile(whl, "w", zipfile.ZIP_DEFLATED) as z:
            for n, d, mode in files:
                zi = zipfile.ZipInfo(n, ZIP_TIME)
                zi.external_attr = (0o100000 | mode) << 16
                zi.compress_type = zipfile.ZIP_DEFLATED
                z.writestr(zi, d)
        print(f"wheel: {whl}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("kind", choices=["npm", "wheel"])
    ap.add_argument("--out", required=True)
    ap.add_argument("--plat", action="append", help="KEY=TAG, e.g. linux-x64=manylinux_2_28_x86_64")
    ap.add_argument("tarballs", nargs="+")
    args = ap.parse_args()
    version = source_version()
    (build_npm if args.kind == "npm" else build_wheel)(args, version)


if __name__ == "__main__":
    main()
