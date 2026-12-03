#!/usr/bin/env python3
"""Fill the per-file SHA-256 pins in rpcs3/Emu/RSX/Streamline/sl_pins.h from a Streamline release archive.

Run it on a machine that can download the release, after checking the archive yourself:

    python3 -I scripts/nvidia/pin_streamline.py path/to/streamline-sdk-v2.14.16.zip

The archive's SHA-256 must match the pinned archive hash. The script only reads the ZIP; nothing from the archive
is executed or written to disk. With per-file pins present, RPCS3 refuses any extracted or installed file whose
hash differs (DESIGN.md D11).
"""

import hashlib
import pathlib
import re
import sys
import zipfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PINS = ROOT / "rpcs3" / "Emu" / "RSX" / "Streamline" / "sl_pins.h"

BEGIN = "// BEGIN FILE PINS"
END = "// END FILE PINS"


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)

    archive = pathlib.Path(sys.argv[1])
    data = archive.read_bytes()
    digest = hashlib.sha256(data).hexdigest()

    header = PINS.read_text(encoding="utf-8")
    pinned = re.search(r'archive_sha256 = "([0-9a-f]{64})"', header).group(1)
    if digest != pinned:
        raise SystemExit(f"archive SHA-256 {digest} does not match the pinned {pinned}")

    start = header.index(BEGIN)
    end = header.index(END)
    block = header[start:end]

    entry_re = re.compile(r'\{ "([^"]+)", (file_group::\w+), "([0-9a-f]*)" \},')
    entries = entry_re.findall(block)
    if not entries:
        raise SystemExit("no file pins found in sl_pins.h")

    with zipfile.ZipFile(archive) as z:
        names = z.namelist()

        def find(name):
            want = "bin/x64/" + name.lower()
            hits = []
            for n in names:
                p = n.replace("\\", "/").lower()
                if p == want or (p.find("/") > 0 and p[p.find("/") + 1:] == want):
                    hits.append(n)
            if len(hits) != 1:
                raise SystemExit(f"{name}: expected exactly one match in the archive, found {len(hits)}")
            return hits[0]

        new_block = block
        for name, group, _old in entries:
            member = find(name)
            h = hashlib.sha256(z.read(member)).hexdigest()
            print(f"{name}: {h}")
            new_block = re.sub(r'\{ "' + re.escape(name) + r'", ' + re.escape(group) + r', "[0-9a-f]*" \},',
                               f'{{ "{name}", {group}, "{h}" }},', new_block)

    PINS.write_text(header[:start] + new_block + header[end:], encoding="utf-8", newline="\n")
    print(f"updated {PINS.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
