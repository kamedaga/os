#!/usr/bin/env python3
"""Exercise proc FD paths on both Linux and the PachaOS Linux runtime."""

import errno
import os
from pathlib import Path
import stat
import tempfile


def identity(info):
    return info.st_dev, info.st_ino


def expect_errno(number, operation):
    try:
        operation()
    except OSError as error:
        assert error.errno == number, error
    else:
        raise AssertionError(f"expected errno {number}")


def check_proc_file(path, expected_target):
    expect_errno(errno.EINVAL, lambda: os.readlink(path))
    with open(path) as stream:
        fd = stream.fileno()
        link = Path(f"/proc/self/fd/{fd}")
        assert os.readlink(link) == expected_target
        assert identity(os.fstat(fd)) == identity(os.stat(path))
        assert identity(os.stat(link)) == identity(os.fstat(fd))
        assert stream.read()
    fd = os.open(path, os.O_PATH)
    try:
        assert os.readlink(f"/proc/self/fd/{fd}") == expected_target
        assert identity(os.fstat(fd)) == identity(os.stat(path))
        expect_errno(errno.EBADF, lambda: os.read(fd, 1))
    finally:
        os.close(fd)


def check_directory_anchor(root):
    original = root / "tasks"
    original.mkdir()
    (original / "result").write_text("original")
    fd = os.open(original, os.O_RDONLY | os.O_DIRECTORY)
    try:
        link = Path(f"/proc/self/fd/{fd}")
        assert stat.S_ISLNK(os.lstat(link).st_mode)
        assert identity(os.stat(link)) == identity(os.fstat(fd))
        assert link.resolve(strict=True) == original
        expect_errno(errno.ELOOP, lambda: os.open(link, os.O_RDONLY | os.O_NOFOLLOW))

        moved = root / "held"
        original.rename(moved)
        original.mkdir()
        (original / "result").write_text("replacement")
        anchored = link / "result"
        assert anchored.read_text() == "original"
        assert identity(anchored.stat()) == identity((moved / "result").stat())
        anchored.rename(link / "renamed")
        assert (moved / "renamed").read_text() == "original"
        assert (original / "result").read_text() == "replacement"

        (link / "symlink").symlink_to("renamed")
        assert os.readlink(link / "symlink") == "renamed"
        assert (link / "symlink").read_text() == "original"
    finally:
        os.close(fd)


check_proc_file("/proc/version", "/proc/version")
check_proc_file("/proc/self/status", f"/proc/{os.getpid()}/status")
with tempfile.TemporaryDirectory(prefix="lpr-proc-fd-") as directory:
    check_directory_anchor(Path(directory))
print("proc snapshot identity and anchored FD paths PASS")
