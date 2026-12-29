#!/usr/bin/env python3
"""Generate a BeamMP private-fork mods.json manifest with external (0-MB on VPS) entries.

Usage:
    python tools/gen_manifest.py <mods_folder> [--out mods.json] [--auto-download mod1.zip ...]

Place the generated mods.json into <server>/Resources/Client/mods.json.
Friends place the actual .zip files into their launcher's Resources/ folder.
"""

import argparse
import hashlib
import json
import os
import sys


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def configure_stdio() -> None:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            try:
                stream.reconfigure(encoding="utf-8", errors="replace")
            except (AttributeError, OSError, ValueError):
                pass


def main() -> int:
    configure_stdio()
    parser = argparse.ArgumentParser(description="Generate mods.json manifest for BeamMP private fork")
    parser.add_argument("mods_dir", help="Folder containing client .zip mods")
    parser.add_argument("--out", default="mods.json", help="Output mods.json path (default: mods.json)")
    parser.add_argument(
        "--auto-download",
        nargs="*",
        default=[],
        help="Optional .zip filenames to mark as non-external (kept on server for auto-download)",
    )
    args = parser.parse_args()

    if not os.path.isdir(args.mods_dir):
        print(f"ERROR: Directory not found: {args.mods_dir}", file=sys.stderr)
        return 1

    auto_set = {name.lower() for name in args.auto_download}
    manifest = {}
    total_bytes = 0
    external_bytes = 0
    skipped = 0

    seen_lower = {}
    for entry in sorted(os.listdir(args.mods_dir)):
        full = os.path.join(args.mods_dir, entry)
        if os.path.islink(full):
            print(f"SKIP symlink: {entry}")
            skipped += 1
            continue
        if not os.path.isfile(full):
            continue
        low = entry.lower()
        if not low.endswith(".zip"):
            continue
        if len(entry) <= 4 or low == "beammp.zip" or any(ord(c) < 0x20 or ord(c) == 0x7F or c in ":/\\" for c in entry):
            print(f"SKIP invalid mod filename: {entry}")
            skipped += 1
            continue
        if low in seen_lower:
            print(f"WARN case-collision with '{seen_lower[low]}': skipping '{entry}'", file=sys.stderr)
            skipped += 1
            continue
        seen_lower[low] = entry
        size = os.path.getsize(full)
        if size <= 0:
            print(f"SKIP empty zip: {entry}")
            skipped += 1
            continue
        with open(full, "rb") as zf:
            magic = zf.read(2)
        if magic != b"PK":
            print(f"SKIP non-ZIP file (bad magic): {entry}")
            skipped += 1
            continue
        if low in auto_set:
            print(f"SKIP auto-download (keep on VPS): {entry} ({size / (1024**2):.2f} MiB)")
            total_bytes += size
            continue
        digest = sha256_file(full)
        manifest[entry] = {
            "external": True,
            "protected": True,
            "filesize": size,
            "hash": digest,
            "lastwrite": 0,
        }
        total_bytes += size
        external_bytes += size
        print(f"OK   {entry} | {size / (1024**2):.2f} MiB | sha256:{digest[:12]}...")

    out_dir = os.path.dirname(os.path.abspath(args.out))
    os.makedirs(out_dir, exist_ok=True)
    tmp_out = f"{args.out}.{os.getpid()}.tmp"
    try:
        with open(tmp_out, "w", encoding="utf-8", newline="\n") as f:
            json.dump(manifest, f, indent=4, ensure_ascii=False)
            f.write("\n")
        os.replace(tmp_out, args.out)
    except Exception:
        if os.path.exists(tmp_out):
            os.remove(tmp_out)
        raise

    print(
        f"\nWrote {args.out}: {len(manifest)} external mod(s), "
        f"{external_bytes / (1024**3):.2f} GiB kept off VPS "
        f"(total scanned: {total_bytes / (1024**3):.2f} GiB, skipped empty: {skipped})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
