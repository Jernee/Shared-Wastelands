#!/usr/bin/env python3
"""fetch_reports.py - unpack Shared Wastelands bug-report zips.

A bug report is a zip of the server's files around one map square.  This
script unpacks every .zip in a folder (or the zip paths given) into
<folder>/unpacked, keeping the archive's own directory names.  The area
snapshot files are the ones under area/; after unpacking they are under
unpacked/area/ and the server copies them into its own area folder.

usage: fetch_reports.py [folder]
"""

import os
import sys
import zipfile


def main(argv):
    folder = argv[1] if len(argv) > 1 else "."
    if not os.path.isdir(folder):
        sys.stderr.write("fetch_reports: not a folder: %s\n" % folder)
        return 2
    zips = [n for n in sorted(os.listdir(folder)) if n.lower().endswith(".zip")]
    if not zips:
        sys.stderr.write("fetch_reports: no .zip files in %s\n" % folder)
        return 1
    for name in zips:
        path = os.path.join(folder, name)
        try:
            with zipfile.ZipFile(path) as z:
                z.extractall(os.path.join(folder, "unpacked"))
        except (OSError, zipfile.BadZipFile) as e:
            sys.stderr.write("fetch_reports: %s: %s\n" % (name, e))
            return 1
        print("unpacked %s" % name)
    print("area files are under unpacked/area/")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
