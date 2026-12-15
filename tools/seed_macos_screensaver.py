#!/usr/bin/env python3
"""Seed the legacy macOS screensaver sandbox without replacing user files."""
import argparse
import os
from pathlib import Path
import shutil
import tempfile


def copy_missing(source, target, support):
    # Never follow a pre-existing sandbox directory link outside the destination.
    for directory in (target.parent, *target.parent.parents):
        if directory.is_symlink():
            raise ValueError("screensaver destination contains a symbolic link")
        if directory == support:
            break
    if target.exists() or target.is_symlink():
        return False
    target.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(dir=target.parent, prefix=".furia-", delete=False) as out:
            temporary = Path(out.name)
            with source.open("rb") as incoming:
                shutil.copyfileobj(incoming, out)
        # Publish only complete files and retain files created by another installer.
        try:
            os.link(temporary, target)
        except FileExistsError:
            return False
        return True
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)


def seed(models, settings, support):
    copied = 0
    if models.is_dir():
        for source in models.rglob("*.points2"):
            if source.is_file() and not source.is_symlink():
                copied += copy_missing(source, support / "models" / source.relative_to(models), support)
    if settings.is_file():
        copy_missing(settings, support / "settings.ini", support)
    return copied


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("models", type=Path)
    parser.add_argument("settings", type=Path)
    parser.add_argument("support", type=Path)
    args = parser.parse_args()
    try:
        print(f"Screensaver sandbox: {seed(args.models, args.settings, args.support)} models copied; existing files preserved")
    except (OSError, ValueError) as error:
        parser.exit(1, f"Cannot seed screensaver models: {error}\nSee macos/README.md for manual setup.\n")


if __name__ == "__main__":
    main()
