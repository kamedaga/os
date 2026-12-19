#!/usr/bin/env python3
"""Stage GTK and GNU coreutils from the existing Alpine fixtures."""
import argparse
from collections import deque
import filecmp
from pathlib import Path, PurePosixPath
import posixpath
import re
import shutil
import subprocess
import tarfile

LINK_MARKER = b"CAPABILITYOS_ROOTFS_SYMLINK\n"
LIB_DIRS = ("lib", "usr/lib", "usr/local/lib")


def source_file(root, guest_name):
    name = "/" + guest_name.lstrip("/")
    for _ in range(32):
        source = root / name.lstrip("/")
        if source.is_symlink():
            target = source.readlink().as_posix()
        elif source.is_file():
            with source.open("rb") as data:
                if data.read(len(LINK_MARKER)) != LINK_MARKER:
                    return source
                target = data.read(4096).decode().rstrip("\n")
        else:
            return None
        name = posixpath.normpath(posixpath.join(posixpath.dirname(name), target))
    raise ValueError(f"ELF fixture symlink loop: {guest_name}")


def needed(path):
    data = subprocess.check_output(["readelf", "-dW", path], text=True)
    return re.findall(r"\(NEEDED\).*\[([^/\]]+)\]", data)


def stage_coreutils(root, output):
    names = [path.relative_to(root).as_posix() for directory in ("bin", "usr/bin")
             for path in sorted((root / directory).iterdir())]
    names.append("usr/libexec/coreutils/libstdbuf.so")
    canonical = source_file(root, "usr/bin/coreutils")
    if canonical is None:
        raise ValueError("missing GNU coreutils binary: usr/bin/coreutils")
    multicall = output / "usr/bin/coreutils"
    multicall.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(canonical, multicall)
    queue = needed(canonical)
    for name in names:
        destination = output / name
        if destination == multicall:
            continue
        source = source_file(root, name)
        if source is None:
            raise ValueError(f"missing GNU coreutils file: {name}")
        destination.parent.mkdir(parents=True, exist_ok=True)
        if filecmp.cmp(source, canonical, shallow=False):
            destination.hardlink_to(multicall)
        else:
            shutil.copy2(source, destination)
            queue.extend(needed(source))
    return queue


def stage(args):
    root = args.fixture.resolve()
    library_roots = [root, *(path.resolve() for path in args.overlay)]
    output = args.output.resolve()
    binary = source_file(root, "usr/bin/gtk3-demo")
    if binary is None:
        raise ValueError("GTK fixture has no usr/bin/gtk3-demo")
    output.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(binary, output / "gtk3-demo.elf")

    libc = "libc.musl-x86_64.so.1"
    loader_path = output / "lib/ld-musl-x86_64.so.1"
    loader_path.parent.mkdir(exist_ok=True)
    with tarfile.open(args.musl, "r:gz", ignore_zeros=True) as apk:
        loader = next(m for m in apk.getmembers()
                      if PurePosixPath(m.name).name == loader_path.name and m.isfile())
        with apk.extractfile(loader) as data, loader_path.open("wb") as destination:
            shutil.copyfileobj(data, destination)
        loader_path.chmod(loader.mode & 0o777)

    queue = deque(needed(binary))
    if args.coreutils:
        queue.extend(stage_coreutils(args.coreutils, output))
        library_roots.append(args.coreutils)
    pixbuf = root / "usr/lib/gdk-pixbuf-2.0/2.10.0"
    for path in sorted(pixbuf.glob("loaders/*.so")):
        name = path.relative_to(root).as_posix()
        source = source_file(root, name)
        if source is None:
            raise ValueError(f"missing pixbuf module: {name}")
        destination = output / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
        queue.extend(needed(source))
    visited = {libc}
    names = []
    while queue:
        name = queue.popleft()
        if name in visited:
            continue
        visited.add(name)
        candidates = ((directory, source_file(tree, f"{directory}/{name}"))
                      for tree in library_roots for directory in LIB_DIRS)
        match = next(((directory, source) for directory, source in candidates if source), None)
        if match is None:
            raise ValueError(f"missing ELF dependency: {name}")
        directory, source = match
        destination = output / directory / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
        names.append(f"/{directory}/{name}")
        queue.extend(needed(source))
    resources = [
        "etc/fonts/fonts.conf",
        "usr/share/glib-2.0/schemas/gschemas.compiled",
        "usr/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache",
        "usr/share/mime/mime.cache",
        "usr/share/mime/aliases",
        "usr/share/mime/globs2",
        "usr/share/mime/magic",
        "usr/share/mime/subclasses",
        "usr/share/icons/Adwaita/index.theme",
        "usr/share/icons/hicolor/index.theme",
    ]
    resources.extend(path.relative_to(root).as_posix()
                     for path in sorted((root / "usr/share/fonts/dejavu").glob("*.ttf")))
    for name in resources:
        source = source_file(root, name)
        if source is None:
            raise ValueError(f"missing GTK resource: {name}")
        destination = output / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
    (output / "dependencies.txt").write_text("\n".join(sorted(names)) + "\n")
    print(f"Staged gtk3-demo and {len(names)} shared libraries in {output}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("musl", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--overlay", type=Path, action="append", default=[])
    parser.add_argument("--coreutils", type=Path)
    stage(parser.parse_args())
