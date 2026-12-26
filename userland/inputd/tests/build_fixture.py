"""Build a synthetic inputd for use only in a disposable, isolated guest."""
import argparse
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parents[1] / "root"))
import build


def link(target):
    build.link(here.parent / "native/service.c", target, [here / "frame_source.c"],
               includes=[here.parent / "include"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target", type=Path)
    args = parser.parse_args()
    with build.lock():
        build.prepare()
        link(args.target.resolve())
