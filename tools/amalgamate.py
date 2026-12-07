# SPDX-License-Identifier: AGPL-3.0-only
"""Generate the immu-sqlite distribution sources from src/ (decisions phase5.md §1, §7).

    python3 -I tools/amalgamate.py amalgamate --src src --out build/dist --version 0.1.0
    python3 -I tools/amalgamate.py sbom --src src --out build/dist/sbom.spdx.json \
        --version 0.1.0 FILE...

amalgamate writes, into --out:
  immu.c          extension + verifier + micro-ecc in one file
  immu.h          src/immu.h (defines IMMU_VERSION, which must equal --version)
  immu_verify.c   standalone verifier + micro-ecc (no SQLite)
  immu_verify.h   src/immu_verify.h
  NOTICE          micro-ecc v1.2 BSD-2-Clause notice and upstream identity

Rules: every quoted #include that resolves to a file next to the including
file is inlined, once per output file; immu.h, sqlite3.h and sqlite3ext.h stay
includes; an include whose target does not exist (micro-ecc's disabled asm and
nRF branches) stays as it is. Vendored files are copied byte for byte and their
SHA-256 must match src/vendor/micro-ecc/README.md. No timestamps: the same
inputs and git commit give the same bytes.

sbom writes an SPDX 2.3 JSON document for the given files. Its creation time
is the commit time of HEAD (not the wall clock), so it is deterministic too.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys

KEEP = {"immu.h", "sqlite3.h", "sqlite3ext.h"}
INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"')
MICRO_ECC = {
    "name": "micro-ecc",
    "version": "1.2",
    "commit": "541b3a78026420a3e369c4c9281c396b5e531113",
    "url": "https://github.com/kmackay/micro-ecc",
    "tarball": "https://github.com/kmackay/micro-ecc/archive/refs/tags/v1.2.tar.gz",
    "tarball_sha256": "52b694f3320a5f8354c09cc3e1aea0af977bc98f343f128ca184160bb5e2f21e",
}


def die(msg):
    sys.stderr.write("amalgamate: " + msg + "\n")
    sys.exit(1)


def sha256_file(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def read_text(path):
    with open(path, "rb") as f:
        data = f.read()
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        die(path + " is not UTF-8")


def git(*args):
    try:
        out = subprocess.run(["git"] + list(args), capture_output=True, text=True, check=True, env=dict(os.environ, TZ="UTC"))
        return out.stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def git_commit(src):
    head = git("rev-parse", "HEAD")
    if not head:
        return "unknown"
    dirty = git("status", "--porcelain", "--", src)
    return head + (" (with uncommitted changes in " + src + ")" if dirty else "")


def check_vendor(src):
    """Vendored files must equal the hashed upstream files (README list)."""
    vdir = os.path.join(src, "vendor", "micro-ecc")
    readme = read_text(os.path.join(vdir, "README.md"))
    pinned = dict((name, h) for h, name in re.findall(r"^([0-9a-f]{64})  (\S+)$", readme, re.M))
    if not pinned:
        die("no file hashes found in " + vdir + "/README.md")
    for name, want in sorted(pinned.items()):
        got = sha256_file(os.path.join(vdir, name))
        if got != want:
            die("%s/%s: SHA-256 %s, README pins %s" % (vdir, name, got, want))
    return pinned


class Emitter:
    def __init__(self, src):
        self.src = os.path.normpath(src)
        self.seen = set()
        self.inputs = []  # (relative path, sha256), in first-use order
        self.parts = []

    def rel(self, path):
        return os.path.relpath(path, os.path.dirname(self.src)).replace(os.sep, "/")

    def emit(self, path):
        path = os.path.normpath(path)
        if path in self.seen:
            return
        self.seen.add(path)
        self.inputs.append((self.rel(path), sha256_file(path)))
        self.parts.append("/************** begin %s **************/\n" % self.rel(path))
        text = read_text(path)
        if not text.endswith("\n"):
            text += "\n"
        for line in text.splitlines(True):
            m = INCLUDE.match(line)
            if m and m.group(1) not in KEEP:
                cand = os.path.normpath(os.path.join(os.path.dirname(path), m.group(1)))
                if os.path.isfile(cand):
                    if cand in self.seen:
                        self.parts.append('/* #include "%s": already inlined above */\n' % m.group(1))
                    else:
                        self.emit(cand)
                    continue
            self.parts.append(line)
        self.parts.append("/************** end %s **************/\n" % self.rel(path))

    def text(self):
        return "".join(self.parts)


STATIC_DEF = re.compile(r"^static\s+(?:inline\s+)?(?:const\s+)?[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*(?:\(|\[|=|;)", re.M)


def statics(text):
    """Names of file-scope static functions and variables (definitions at column 0)."""
    return set(STATIC_DEF.findall(text))


def comment_block(lines):
    out = ["/*\n"]
    for l in "\n".join(lines).split("\n"):
        out.append((" * " + l).rstrip() + "\n")
    out.append(" */\n")
    return "".join(out)


def banner(spdx, title, version, commit, inputs, bsd_notice=None):
    head = "/* SPDX-License-Identifier: %s */\n" % spdx
    lines = [
        title,
        "",
        "GENERATED FILE, do not edit. Source: src/ of immu-sqlite; generator:",
        "tools/amalgamate.py. Edit src/ and regenerate (make amalgamation).",
        "",
        "IMMU_VERSION " + version,
        "git commit   " + commit,
        "",
        "Inputs (SHA-256):",
    ]
    lines += ["  %s  %s" % (h, p) for p, h in inputs]
    if bsd_notice is not None:
        lines += [
            "",
            "This file contains micro-ecc v%s (%s, commit %s), which is"
            % (MICRO_ECC["version"], MICRO_ECC["url"], MICRO_ECC["commit"]),
            "licensed BSD-2-Clause, not AGPL-3.0-only. Its notice follows and must be kept",
            "with any source or binary distribution of this file:",
            "",
        ]
        lines += ["  " + l if l else "" for l in bsd_notice.splitlines()]
    return head + comment_block(lines)


def header_version(h):
    m = re.search(r'^#define IMMU_VERSION "([^"]+)"[ \t]*$', h, re.M)
    if not m:
        die("src/immu.h does not define IMMU_VERSION")
    return m.group(1)


def write(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def amalgamate(args):
    src = os.path.normpath(args.src)
    os.makedirs(args.out, exist_ok=True)
    check_vendor(src)
    commit = git_commit(src)
    bsd = read_text(os.path.join(src, "vendor", "micro-ecc", "LICENSE.txt"))
    if not re.fullmatch(r"\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?", args.version):
        die("version must be semver, got " + args.version)

    # immu.h: verbatim. IMMU_VERSION is defined there and must match --version.
    h = read_text(os.path.join(src, "immu.h"))
    if header_version(h) != args.version:
        die("--version %s differs from IMMU_VERSION %s in src/immu.h" % (args.version, header_version(h)))
    hin = [("src/immu.h", sha256_file(os.path.join(src, "immu.h")))]
    write(os.path.join(args.out, "immu.h"),
          banner("AGPL-3.0-only", "immu-sqlite public header (amalgamation).", args.version, commit, hin) + h)

    vh = read_text(os.path.join(src, "immu_verify.h"))
    vin = [("src/immu_verify.h", sha256_file(os.path.join(src, "immu_verify.h")))]
    write(os.path.join(args.out, "immu_verify.h"),
          banner("AGPL-3.0-only", "immu-sqlite verifier header (amalgamation).", args.version, commit, vin) + vh)

    # immu.c: verifier (with micro-ecc) first, then the extension. src/ builds
    # them as two translation units, so a file-scope static defined in both
    # would be a redefinition here. src/ keeps the names distinct; a clash is
    # an error to fix in src/, never renamed here.
    e = Emitter(src)
    e.emit(os.path.join(src, "immu_verify.h"))
    e.emit(os.path.join(src, "immu_verify.c"))
    split = len(e.parts)
    e.emit(os.path.join(src, "immu.c"))
    verifier, extension = "".join(e.parts[:split]), "".join(e.parts[split:])
    clashes = sorted(statics(verifier) & statics(extension))
    if clashes:
        die("static names defined in both src/immu_verify.c and src/immu.c (rename one side in src/): "
            + ", ".join(clashes))
    body = "#define IMMU_AMALGAMATION 1\n" + verifier + extension
    write(os.path.join(args.out, "immu.c"),
          banner("AGPL-3.0-only AND BSD-2-Clause",
                 "immu-sqlite amalgamation: the SQLite extension, the verifier and micro-ecc in one file.\n"
                 "Build static with -DSQLITE_CORE and call immu_register(db), or as a loadable\n"
                 "extension named immu.so / immu.dylib / immu.dll (entry sqlite3_immu_init).",
                 args.version, commit, e.inputs, bsd) + body)

    v = Emitter(src)
    v.emit(os.path.join(src, "immu_verify.h"))
    v.emit(os.path.join(src, "immu_verify.c"))
    write(os.path.join(args.out, "immu_verify.c"),
          banner("AGPL-3.0-only AND BSD-2-Clause",
                 "immu-sqlite standalone verifier (amalgamation): no SQLite needed.",
                 args.version, commit, v.inputs, bsd) + "#define IMMU_AMALGAMATION 1\n" + v.text())

    notice = (
        "immu-sqlite %s\n"
        "Licensed under the GNU Affero General Public License, version 3 only (see LICENSE), except as noted below.\n\n"
        "This product includes micro-ecc, licensed under the BSD 2-Clause License:\n"
        "  upstream  %s\n  version   v%s, commit %s\n  tarball   %s\n  sha256    %s\n\n"
        % (args.version, MICRO_ECC["url"], MICRO_ECC["version"], MICRO_ECC["commit"],
           MICRO_ECC["tarball"], MICRO_ECC["tarball_sha256"])
        + bsd
    )
    write(os.path.join(args.out, "NOTICE"), notice)


def sbom(args):
    src = os.path.normpath(args.src)
    pinned = check_vendor(src)
    when = git("log", "-1", "--format=%cd", "--date=format-local:%Y-%m-%dT%H:%M:%SZ")
    if not when:
        die("sbom needs git for a deterministic creation time")
    commit = git("rev-parse", "HEAD") or "unknown"
    files = []
    digest = hashlib.sha256()
    for path in sorted(args.files, key=os.path.basename):
        h = sha256_file(path)
        digest.update(h.encode())
        name = os.path.basename(path)
        if name in ("immu.c", "immu_verify.c") or name.endswith((".dylib", ".so", ".dll")):
            lic = "AGPL-3.0-only AND BSD-2-Clause"  # contains micro-ecc
        elif name in ("LICENSE", "NOTICE"):
            lic = "NOASSERTION"  # licence texts
        else:
            lic = "AGPL-3.0-only"
        files.append({
            "SPDXID": "SPDXRef-File-" + re.sub(r"[^A-Za-z0-9.-]", "-", name),
            "fileName": "./" + name,
            "checksums": [{"algorithm": "SHA256", "checksumValue": h}],
            "licenseConcluded": lic,
            "copyrightText": "NOASSERTION",
        })
    doc = {
        "spdxVersion": "SPDX-2.3",
        "dataLicense": "CC0-1.0",
        "SPDXID": "SPDXRef-DOCUMENT",
        "name": "immu-sqlite-%s" % args.version,
        "documentNamespace": "https://immu-sqlite.invalid/spdx/%s-%s" % (args.version, digest.hexdigest()[:32]),
        "creationInfo": {"created": when, "creators": ["Tool: tools/amalgamate.py"]},
        "packages": [
            {
                "SPDXID": "SPDXRef-Package-immu-sqlite",
                "name": "immu-sqlite",
                "versionInfo": args.version,
                "downloadLocation": "NOASSERTION",
                "sourceInfo": "git commit " + commit,
                "filesAnalyzed": True,
                "packageVerificationCode": {"packageVerificationCodeValue": hashlib.sha1(
                    "".join(sorted(hashlib.sha1(open(p, "rb").read()).hexdigest() for p in args.files)).encode()
                ).hexdigest()},
                "licenseConcluded": "AGPL-3.0-only AND BSD-2-Clause",
                "licenseDeclared": "AGPL-3.0-only",
                "copyrightText": "NOASSERTION",
                "hasFiles": [f["SPDXID"] for f in files],
            },
            {
                "SPDXID": "SPDXRef-Package-micro-ecc",
                "name": "micro-ecc",
                "versionInfo": MICRO_ECC["version"],
                "downloadLocation": MICRO_ECC["tarball"],
                "sourceInfo": "git commit %s; vendored files unmodified: %s" % (
                    MICRO_ECC["commit"], ", ".join("%s %s" % (n, h) for n, h in sorted(pinned.items()))),
                "checksums": [{"algorithm": "SHA256", "checksumValue": MICRO_ECC["tarball_sha256"]}],
                "filesAnalyzed": False,
                "licenseConcluded": "BSD-2-Clause",
                "licenseDeclared": "BSD-2-Clause",
                "copyrightText": "Copyright (c) 2014, Kenneth MacKay",
            },
            {
                "SPDXID": "SPDXRef-Package-sqlite-headers",
                "name": "SQLite (build-time headers only, not shipped)",
                "versionInfo": args.sqlite_version or "NOASSERTION",
                "downloadLocation": "https://www.sqlite.org/",
                "filesAnalyzed": False,
                "licenseConcluded": "LicenseRef-SQLite-Public-Domain",
                "licenseDeclared": "LicenseRef-SQLite-Public-Domain",
                "copyrightText": "NONE",
            },
        ],
        "files": files,
        "hasExtractedLicensingInfos": [{
            "licenseId": "LicenseRef-SQLite-Public-Domain",
            "name": "SQLite public domain dedication",
            "extractedText": "The author disclaims copyright to this source code (SQLite is in the public domain).",
        }],
        "relationships": [
            {"spdxElementId": "SPDXRef-DOCUMENT", "relationshipType": "DESCRIBES",
             "relatedSpdxElement": "SPDXRef-Package-immu-sqlite"},
            {"spdxElementId": "SPDXRef-Package-immu-sqlite", "relationshipType": "CONTAINS",
             "relatedSpdxElement": "SPDXRef-Package-micro-ecc"},
            {"spdxElementId": "SPDXRef-Package-sqlite-headers", "relationshipType": "BUILD_DEPENDENCY_OF",
             "relatedSpdxElement": "SPDXRef-Package-immu-sqlite"},
        ],
    }
    with open(args.out, "w", encoding="utf-8", newline="\n") as f:
        json.dump(doc, f, indent=2, sort_keys=True)
        f.write("\n")


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("amalgamate")
    a.add_argument("--src", default="src")
    a.add_argument("--out", required=True)
    a.add_argument("--version", required=True)
    s = sub.add_parser("sbom")
    s.add_argument("--src", default="src")
    s.add_argument("--out", required=True)
    s.add_argument("--version", required=True)
    s.add_argument("--sqlite-version", default=None)
    s.add_argument("files", nargs="+")
    args = p.parse_args()
    (amalgamate if args.cmd == "amalgamate" else sbom)(args)


if __name__ == "__main__":
    main()
