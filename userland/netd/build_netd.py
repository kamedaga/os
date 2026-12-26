"""BootFS から PCI パッケージを起動する新 ABI の netd をリンクする。"""
import argparse
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
sys.path.insert(0, str(here.parent / "kobox2_owner"))
from build_driver import driver_sources
import build as native


def link(target):
    sources, includes = driver_sources()
    sources.extend(here / "native" / name for name in ("driver.c", "service.c", "lease.c", "lan.c", "gateway.c", "uplink.c"))
    sources.append(here / "src/dhcp.c")
    sources.append(native.repo / "musl/upstream/src/network/htons.c")
    native.link(here / "native/main.c", target, sources, includes=includes,
                flags=["-DKB2_SHA256_X86_ACCEL"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("target", type=Path)
    args = parser.parse_args()
    args.target.parent.mkdir(parents=True, exist_ok=True)
    with native.lock():
        native.prepare()
        link(args.target.resolve())
