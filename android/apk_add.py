#!/usr/bin/env python3
"""Add files to an APK (a zip) that aapt2 does not package: the dex, the native
library, the assets.

    python android/apk_add.py <apk> [--stored] <name-in-archive>=<file> ... [--deflated] ...

Entries after --stored (the default) go in uncompressed: native libraries, which
zipalign then page-aligns so the platform maps them from the APK. Entries after
--deflated are compressed. Fixed timestamps: the same inputs give the same archive.
A name already in the archive is an error. Run zipalign afterwards, then apksigner.
"""

import sys
import zipfile

FIXED_TIME = (1981, 1, 1, 1, 1, 2)  # the timestamp aapt2 writes


def main(argv):
    if len(argv) < 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    apk = argv[1]
    mode = zipfile.ZIP_STORED
    with zipfile.ZipFile(apk, "a") as zf:
        present = set(zf.namelist())
        for a in argv[2:]:
            if a == "--stored":
                mode = zipfile.ZIP_STORED
                continue
            if a == "--deflated":
                mode = zipfile.ZIP_DEFLATED
                continue
            if "=" not in a:
                print(f"error: {a}: not <name>=<file>", file=sys.stderr)
                return 2
            name, path = a.split("=", 1)
            if name in present:
                print(f"error: {name} is already in {apk}", file=sys.stderr)
                return 1
            info = zipfile.ZipInfo(name, FIXED_TIME)
            info.compress_type = mode
            info.external_attr = 0o100644 << 16
            with open(path, "rb") as f:
                data = f.read()
            zf.writestr(info, data, compress_type=mode, compresslevel=9 if mode == zipfile.ZIP_DEFLATED else None)
            present.add(name)
            print(f"added {name} ({len(data)} bytes, {'deflated' if mode == zipfile.ZIP_DEFLATED else 'stored'})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
