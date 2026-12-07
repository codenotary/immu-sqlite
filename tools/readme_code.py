#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Print the first fenced code block of a language from a Markdown file.

    python3 tools/readme_code.py js bindings/node/README.md > quickstart.mjs

The release workflow runs the packages' README quick starts exactly as
written, so the README cannot drift from what works.
"""
import re
import sys

if len(sys.argv) != 3:
    sys.exit("usage: readme_code.py LANG FILE")
lang, path = sys.argv[1], sys.argv[2]
with open(path) as f:
    blocks = re.findall(r"^```" + re.escape(lang) + r"\n(.*?)^```", f.read(), re.S | re.M)
if not blocks:
    sys.exit(f"readme_code.py: no ```{lang} block in {path}")
sys.stdout.write(blocks[0])
