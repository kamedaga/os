"""許可した初期プログラムと予算を組み込み、独立したsessiondをリンクする。"""
import argparse
from pathlib import Path
import subprocess
import sys
import tomllib

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
import build as native
from compile import name, number, require, table, validate_elf


def parse(path):
    config = tomllib.loads(path.read_text())
    table(config, {"profile"}, "catalog")
    profiles = config.get("profile")
    require(isinstance(profiles, dict) and profiles, "expected session profiles")
    fields = ("supervisor_bytes", "supervisor_pages", "workload_bytes", "workload_pages")
    for key, item in profiles.items():
        require(len(name(key, "profile")) < 48, f"{key}: profile name too long")
        table(item, {"init", "ready_timeout_ms", "stop_timeout_ms", *fields}, key)
        for field in fields:
            number(item.get(field), key + "." + field, 1)
        for field in ("ready_timeout_ms", "stop_timeout_ms"):
            item[field] = number(item.get(field, 2000), key + "." + field, 1)
        require(isinstance(item.get("init"), str), f"{key}: expected init image")
        image = (path.parent / item["init"]).resolve()
        require(image.is_file() and image.suffix in {".c", ".elf"}, f"{key}: invalid image")
        item["init"] = image
    return profiles


def link(profiles, target):
    out = native.out / "sessiond"
    out.mkdir(exist_ok=True)
    supervisor = out / "supervisor.elf"
    native.link(here.parent / "lpr_supervisor/src/session.c", supervisor)
    assembly = [".section .rodata"]
    declarations = ['#include "manager.h"']

    def embed(symbol, image):
        validate_elf(image)
        require(not any(c in str(image) for c in ('"', '\\', '\n', '\r')), "invalid image path")
        assembly.extend([".balign 8", f".global {symbol}", f"{symbol}:", f'.incbin "{image}"'])
        declarations.append(f"extern const unsigned char {symbol}[];")
        return symbol, image.stat().st_size

    _, size = embed("supervisor_image", supervisor)
    declarations.append(f"const size_t supervisor_bytes = {size};")
    binaries, rows = {}, []
    for key, p in profiles.items():
        source = p["init"]
        if source not in binaries:
            symbol = f"init_{len(binaries)}"
            binary = source
            if source.suffix == ".c":
                binary = out / (symbol + ".elf")
                native.link(source, binary)
            binaries[source] = embed(symbol, binary)
        symbol, size = binaries[source]
        rows.append(f'    {{ .name = "{key}", .image = {symbol}, .init = {{{size}}}, '
                    f'.supervisor = {{{p["supervisor_bytes"]}, {p["supervisor_pages"]}}}, '
                    f'.workload = {{{p["workload_bytes"]}, {p["workload_pages"]}}}, '
                    f'.timeout_ns = {p["ready_timeout_ms"] * 1000000}, '
                    f'.stop_ns = {p["stop_timeout_ms"] * 1000000} }},')
    declarations.extend([f"const unsigned profile_count = {len(rows)};",
                         "const struct profile profiles[] = {", *rows, "};"])
    (out / "images.s").write_text("\n".join(assembly) + "\n")
    (out / "catalog.c").write_text("\n".join(declarations) + "\n")
    obj = out / "images.o"
    subprocess.run(["clang", "-target", "x86_64-linux-musl", "-c", out / "images.s", "-o", obj],
                   check=True)
    target.parent.mkdir(parents=True, exist_ok=True)
    link_manager(target)


def link_manager(target, extra=()):
    out = native.out / "sessiond"
    native.link(here / "src/main.c", target, [here / "src/launch.c", out / "catalog.c", *extra],
                [out / "images.o"], [here / "src"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("catalog", type=Path)
    parser.add_argument("target", type=Path)
    args = parser.parse_args()
    profiles = parse(args.catalog)
    with native.lock():
        native.prepare()
        link(profiles, args.target.resolve())
