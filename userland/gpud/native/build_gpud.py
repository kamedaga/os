"""VirtIO GPU を管理する gpud とプローブで共通のビルド設定。"""
from pathlib import Path
import sys

here = Path(__file__).resolve().parent
userland = here.parents[1]
sys.path.insert(0, str(userland / "kobox2_owner"))
from build_driver import driver_sources


def link(build):
    sources, includes = driver_sources()
    includes += [here.parent / "include", userland / "libipc/include"]
    sources += [here.parent / "drm_translate.c", here.parent / "drm_reply.c",
                build.repo / "kobox2/protocol/src/gpu_completion.c",
                here.parent / "gpu_rpc.c", build.repo / "kobox2/protocol/src/gpu_session.c",
                build.repo / "kobox2/protocol/src/gpu.c"]
    build.link(here / "main.c", build.out / "gpud.elf",
               [*sources, here / "driver.c", here.parent / "gpu_channel.c"],
               includes=includes, flags=["-DKB2_SHA256_X86_ACCEL"])
    return includes
