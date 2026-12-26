"""rootと同じnative libc・カプセルローダーでstorage_bootを作る。"""
import argparse
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
import build as native

sys.path.insert(0, str(here.parent / "kobox2_owner"))
from build_driver import driver_sources


def link(target, entry=None, *, filed=False):
    sources, includes = driver_sources()
    if filed:
        sys.path.insert(0, str(here.parent / "personality/linux"))
        from build_lpr import add_decoder

        decoder_includes, decoder_flags = add_decoder(native, sources)
        service = here.parent / "filed"
        sources += [service / "src" / name for name in (
            "runtime.c", "storage.c", "volume.c", "storage_discovery.c", "relay.c", "policy.c", "subscription.c", "dispatch/identity.c", "dispatch/exchange.c",
            "snapshot_cache.c", "dispatch/snapshot.c", "dispatch/rx.c", "dispatch/lane.c", "dispatch/shared.c")]
        native.link(service / "src/main.c", target, sources,
                    includes=[*includes, *decoder_includes, here.parent / "storage/include"],
                    flags=[*decoder_flags, "-DFILED_SUBSCRIPTION", "-DKB2_SHA256_X86_ACCEL"])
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
