"""kobox2 ドライバ所有者が共有するパッケージ検査と起動処理。"""
from pathlib import Path

owner = Path(__file__).resolve().parent
adapter = owner.parent / "kobox2_adapter"
protocol = owner.parents[1] / "kobox2/protocol"


def driver_sources():
    sources = [adapter / name for name in ("ipc.c", "bootstrap.c")]
    sources += [owner / name for name in (
        "bootfs.c", "boot_exchange.c", "storage_modules.c", "storage_package.c",
        "storage_session.c", "storage_queue.c", "fs_channel.c", "vfs.c", "volume.c",
    )]
    sources += [protocol / "src" / name for name in (
        "closure_manifest.c", "resource_grant.c", "sha256.c", "filesystem.c",
        "protocol.c", "virtqueue.c", "virtqueue_memory.c")]
    sources += [protocol / "arch/x86_64/virtqueue_atomic.c"]
    includes = [protocol / "include", protocol / "generated/include"]
    return sources, includes
