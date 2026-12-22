"""rootと同じnative libc・カプセルローダーでstorage_bootを作る。"""
import argparse
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
import build as native

adapter = here.parent / "kobox2_adapter"
owner = here.parent / "kobox2_owner"
protocol = here.parents[1] / "kobox2/protocol"


def link(target, entry=None, *, filed=False):
    sources = [adapter / name for name in ("ipc.c", "bootstrap.c")]
    sources += [owner / name for name in ("bootfs.c", "boot_exchange.c", "storage_modules.c", "storage_package.c", "storage_session.c",
                                          "storage_queue.c", "fs_channel.c", "vfs.c", "volume.c")]
    sources += [protocol / "src" / name for name in (
        "closure_manifest.c", "resource_grant.c", "sha256.c", "filesystem.c",
        "protocol.c", "virtqueue.c", "virtqueue_memory.c")]
    sources += [protocol / "arch/x86_64/virtqueue_atomic.c"]
    includes = [protocol / "include", protocol / "generated/include"]
    if filed:
        service = here.parent / "filed"
        sources += [service / "src" / name for name in (
            "runtime.c", "storage.c", "volume.c", "storage_discovery.c", "relay.c", "policy.c", "subscription.c", "dispatch/identity.c", "dispatch/exchange.c",
            "snapshot_cache.c", "dispatch/snapshot.c", "dispatch/lane.c", "dispatch/shared.c")]
        native.link(service / "src/main.c", target, sources,
                    includes=[*includes, service / "include", here.parent / "storage/include"],
                    flags=["-DFILED_SUBSCRIPTION", "-DKB2_SHA256_X86_ACCEL"])
        return
    sources.append(here / "src/reader.c")
    if entry is None:
        sources += [here / "src/handoff.c", here / "src/relocate.c"]
    native.link(entry or here / "src/main.c", target, sources,
                includes=includes, flags=["-DKB2_SHA256_X86_ACCEL"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("target", type=Path)
    parser.add_argument("--filed", action="store_true")
    args = parser.parse_args()
    args.target.parent.mkdir(parents=True, exist_ok=True)
    with native.lock():
        native.prepare()
        link(args.target.resolve(), filed=args.filed)
