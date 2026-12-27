#!/usr/bin/env python3
"""Deterministically pack client/ into dist/BeamMP.zip matching official BeamMP.zip layout."""

import argparse
import os
import sys
import zipfile

EXCLUDE_DIRS = {".git", ".github", "__pycache__"}
EXCLUDE_DIRS_LOWER = {d.lower() for d in EXCLUDE_DIRS}
EXCLUDE_FILES = {".gitignore", ".gitattributes", ".ds_store", "thumbs.db", "desktop.ini"}
EXCLUDE_SUFFIXES_LOWER = (".pyc", ".tmp", ".bak")
INCLUDE_ROOT_FILES = {"CODE_OF_CONDUCT.md", "CONTRIBUTING.md", "NOTICES.md", "README.md", "LICENSE"}
INCLUDE_ROOT_DIRS = {"3rd_party_licenses", "icons", "locales", "lua", "scripts", "settings", "ui", "vehicles"}


def main() -> int:
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    parser = argparse.ArgumentParser(description="Pack client/ into BeamMP.zip")
    parser.add_argument("--src", default=os.path.join(repo_root, "client"), help="Client source dir")
    parser.add_argument("--out", default=os.path.join(repo_root, "dist", "BeamMP.zip"), help="Output zip path")
    args = parser.parse_args()

    if not os.path.isdir(args.src):
        print(f"ERROR: Missing client directory: {args.src}", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    tmp_out = args.out + ".tmp"
    count = 0
    try:
        with zipfile.ZipFile(tmp_out, "w", compression=zipfile.ZIP_DEFLATED) as z:
            for item in sorted(os.listdir(args.src)):
                full = os.path.join(args.src, item)
                if os.path.isfile(full):
                    if item in INCLUDE_ROOT_FILES:
                        zi = zipfile.ZipInfo(item, date_time=(2026, 1, 1, 0, 0, 0))
                        zi.compress_type = zipfile.ZIP_DEFLATED
                        zi.external_attr = 0o644 << 16
                        with open(full, "rb") as rf:
                            z.writestr(zi, rf.read(), compress_type=zipfile.ZIP_DEFLATED)
                        count += 1
                elif os.path.isdir(full) and item in INCLUDE_ROOT_DIRS:
                    for root, dirs, files in os.walk(full):
                        dirs[:] = sorted(d for d in dirs if d.lower() not in EXCLUDE_DIRS_LOWER)
                        for fn in sorted(files):
                            fn_lower = fn.lower()
                            if fn_lower in EXCLUDE_FILES or fn_lower.endswith(EXCLUDE_SUFFIXES_LOWER):
                                continue
                            fp = os.path.join(root, fn)
                            arc = os.path.relpath(fp, args.src).replace("\\", "/")
                            zi = zipfile.ZipInfo(arc, date_time=(2026, 1, 1, 0, 0, 0))
                            zi.compress_type = zipfile.ZIP_DEFLATED
                            zi.external_attr = 0o644 << 16
                            with open(fp, "rb") as rf:
                                z.writestr(zi, rf.read(), compress_type=zipfile.ZIP_DEFLATED)
                            count += 1
        if count == 0:
            raise RuntimeError("Refusing to write empty BeamMP.zip")
        os.replace(tmp_out, args.out)
    except Exception:
        if os.path.exists(tmp_out):
            os.remove(tmp_out)
        raise

    print(f"Packed {args.out}: {count} entries, {os.path.getsize(args.out)} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
