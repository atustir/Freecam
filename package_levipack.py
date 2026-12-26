"""Package the Freecam library into a .levipack (a zip with manifest.json + the library).

Adapted from BedrockTools' scripts/package_levipack.py and the F5 Camera Noclip packager.

Usage: python package_levipack.py --library build/.../libFreecam.so --output dist/Freecam-1.0.0.levipack
The entry name in the manifest is the file name of the library you pass in, so it works whatever
the xmake target is called (libFreecam.so is the expected name).
"""
import argparse
import json
import sys
import zipfile
from pathlib import Path

VERSION = "1.1.0"


def make_manifest(library_name: str) -> dict:
    return {
        "type": "preload-native",
        "name": "Freecam",
        "author": "AI-generated (Claude)",
        "description": (
            "Detached freecam like Java Edition: toggle key, movement keys and a fly speed slider "
            "(1-100 blocks/sec), and your own player visible with a customisable cracked look."
        ),
        "version": VERSION,
        "entry": library_name,
        "minecraft_versions": ["1.26.*"],
        "overwrite_files": [],
        "overwrite_folders": [],
    }


def write_package(library: Path, output: Path) -> None:
    if not library.is_file():
        raise FileNotFoundError(f"Library not found: {library}")
    if library.suffix != ".so":
        raise ValueError(f"Expected a .so library, got {library.name}")

    manifest = make_manifest(library.name)
    output.parent.mkdir(parents=True, exist_ok=True)
    if output.exists():
        output.unlink()

    manifest_bytes = (json.dumps(manifest, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    with zipfile.ZipFile(output, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        archive.writestr("manifest.json", manifest_bytes)
        archive.write(library, library.name)

    with zipfile.ZipFile(output, "r") as archive:
        if set(archive.namelist()) != {"manifest.json", library.name}:
            raise RuntimeError(f"Unexpected package entries: {sorted(archive.namelist())}")
        if json.loads(archive.read("manifest.json")) != manifest:
            raise RuntimeError("Manifest verification failed")
        if archive.getinfo(library.name).file_size != library.stat().st_size:
            raise RuntimeError("Library verification failed")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        write_package(args.library.resolve(), args.output.resolve())
    except Exception as error:
        print(error, file=sys.stderr)
        return 1
    print(args.output.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
