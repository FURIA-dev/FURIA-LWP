#!/usr/bin/env python3
"""Install the pinned Internet Archive model pack without replacing local files."""
import argparse
import hashlib
import os
from pathlib import Path, PurePosixPath
import shutil
import stat
import tempfile
import time
import urllib.request
import zipfile

URL = "https://archive.org/download/futuristicshipmodels/futuristic%20ship%20models.zip"
SHA256 = "da239c1b54adff669ba8fa2b5856c43c3346e99401965bb397efd971e17a9a47"
SIZE = 51721045
MAX_UNPACKED = 100 * 1024 * 1024


def install(archive, destination):
    archive, destination = Path(archive), Path(destination)
    if archive.stat().st_size != SIZE:
        raise ValueError("model archive size does not match the pinned version")
    with archive.open("rb") as f:
        digest = hashlib.sha256()
        for block in iter(lambda: f.read(1024 * 1024), b""):
            digest.update(block)
    if digest.hexdigest() != SHA256:
        raise ValueError("model archive SHA-256 does not match the pinned version")
    with zipfile.ZipFile(archive) as z:
        files = []
        for entry in z.infolist():
            path = PurePosixPath(entry.filename)
            if path.is_absolute() or ".." in path.parts or "\\" in entry.filename:
                raise ValueError("unsafe archive path")
            if stat.S_ISLNK(entry.external_attr >> 16):
                raise ValueError("archive contains a symbolic link")
            if not entry.is_dir() and path.suffix.lower() == ".points2":
                files.append(entry)
        if len(files) != 102 or sum(f.file_size for f in files) > MAX_UNPACKED:
            raise ValueError("unexpected model archive contents")
        # Verify every CRC before making any changes to the destination.
        if z.testzip() is not None:
            raise ValueError("model archive CRC failed")
        destination.mkdir(parents=True, exist_ok=True)
        installed = skipped = 0
        for entry in files:
            target = destination.joinpath(*PurePosixPath(entry.filename).parts)
            if destination.resolve() not in target.parent.resolve().parents and target.parent.resolve() != destination.resolve():
                raise ValueError("model destination escapes through a symbolic link")
            target.parent.mkdir(parents=True, exist_ok=True)
            temporary = None
            try:
                with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".furia-", delete=False) as out, z.open(entry) as source:
                    temporary = Path(out.name)
                    shutil.copyfileobj(source, out)
                # Link publishes a complete file atomically and never replaces a local file.
                os.link(temporary, target)
                installed += 1
            except FileExistsError:
                skipped += 1
            finally:
                if temporary is not None:
                    temporary.unlink(missing_ok=True)
        return installed, skipped


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--archive", type=Path, help="use an already downloaded ZIP (verified identically)")
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="furia-models-") as tmp:
            archive = args.archive or Path(tmp) / "models.zip"
            if args.archive is None:
                request = urllib.request.Request(URL, headers={"User-Agent": "FURIA-LWP model installer"})
                deadline = time.monotonic() + 180
                with urllib.request.urlopen(request, timeout=30) as response, archive.open("wb") as out:
                    remaining = SIZE + 1
                    while remaining:
                        if time.monotonic() >= deadline:
                            raise TimeoutError("model download exceeded 180 seconds")
                        chunk = response.read(min(1024 * 1024, remaining))
                        if not chunk:
                            break
                        out.write(chunk)
                        remaining -= len(chunk)
            installed, skipped = install(archive, args.destination)
            print(f"Models: {installed} installed, {skipped} existing files preserved in {args.destination}")
    except (OSError, ValueError, zipfile.BadZipFile) as error:
        parser.exit(1, f"Model download unavailable: {error}\nUse examples or add .points2 folders manually; see docs/SETUP.md.\n")


if __name__ == "__main__":
    main()
