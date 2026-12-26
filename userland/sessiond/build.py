"""許可した初期プログラムと予算を組み込み、独立したsessiondをリンクする。"""
import argparse
from pathlib import Path
import runpy
import subprocess
import sys
import tomllib

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here.parent / "root"))
import build as native
from compile import name, number, require, table, validate_elf

ALL_CAPS = (1 << 41) - 1


def storage_context(value, field):
    # 型名の存在と代行権限は、ポリシーを保持する kobox2 が確認する。
    require(isinstance(value, str), f"{field}: expected a string")
    if not value:
        return ""

    require(len(value.encode()) < 256, f"{field}: context too long")
    parts = value.split(":", 3)
    require(len(parts) >= 3 and all(parts), f"{field}: expected user:role:type")
    require(value.isprintable() and not any(c.isspace() for c in value),
            f"{field}: invalid SELinux context")
    return value


def configure_capabilities(key, profile, profiles):
    default_bounding = ALL_CAPS
    if "desktop_entry" in profile:
        entry = profile["desktop_entry"]
        require(profile.get("desktop") and isinstance(entry, str) and entry in profiles,
                f"{key}: unknown desktop entry")
        target = profiles[entry]
        require(entry != key and target.get("program") and "service" not in target,
                f"{key}: expected a separate Linux desktop entry")

        # 別の Supervisor で起動する Capsule にも、既定ではログイン側の上限を使う。
        # 認証プロセス自身の Permitted と Effective は引き継がない。
        default_bounding = target.get("cap_bounding", ALL_CAPS)

    bounding = number(profile.get("cap_bounding", default_bounding),
                      key + ".cap_bounding", 0, ALL_CAPS)
    default_permitted = bounding if profile["uid"] == 0 else 0
    permitted = number(profile.get("cap_permitted", default_permitted),
                       key + ".cap_permitted", 0, ALL_CAPS)
    effective = number(profile.get("cap_effective", permitted),
                       key + ".cap_effective", 0, ALL_CAPS)

    require(not (permitted & ~bounding or effective & ~permitted),
            f"{key}: expected effective <= permitted <= bounding capability sets")
    profile.update(cap_bounding=bounding, cap_permitted=permitted, cap_effective=effective)


def parse(path):
    config = tomllib.loads(path.read_text())
    table(config, {"profile"}, "catalog")
    profiles = config.get("profile")
    require(isinstance(profiles, dict) and profiles, "expected session profiles")
    fields = ("supervisor_bytes", "supervisor_pages", "workload_bytes", "workload_pages")
    for key, item in profiles.items():
        require(len(name(key, "profile")) < 48, f"{key}: profile name too long")
        table(item, {"desktop", "desktop_entry", "gpu", "input", "service", "init", "program", "args", "uid", "gid",
                     "cap_bounding", "cap_permitted", "cap_effective", "context", "fscreate",
                     "ready_timeout_ms", "stop_timeout_ms", *fields}, key)
        for field in fields:
            number(item.get(field), key + "." + field, 1)
        for field in ("ready_timeout_ms", "stop_timeout_ms"):
            item[field] = number(item.get(field, 2000), key + "." + field, 1)
        require(isinstance(item.get("init"), str), f"{key}: expected init image")
        program = item.get("program", "")
        require(isinstance(program, str) and (not program or program.startswith("/"))
                and len(program.encode()) < 256 and all(c.isprintable() for c in program),
                f"{key}: invalid program")
        for field in ("uid", "gid"):
            item[field] = number(item.get(field, 1000), key + "." + field, 0, 2**32 - 2)
        require(type(item.get("input", False)) is bool, f"{key}: invalid input grant")
        require(item.get("gpu", "none") in ("none", "render", "primary"), f"{key}: invalid GPU access")
        desktop = item.get("desktop", False)
        require(isinstance(desktop, bool) and (not desktop or
                (key == next(iter(profiles)) and program and "service" not in item)),
                f"{key}: desktop requires a primary Linux profile with external services")

        for field in ("context", "fscreate"):
            item[field] = storage_context(item.get(field, ""), f"{key}.{field}")

        args = item.get("args", [])
        require(isinstance(args, list) and (not args or program) and
                all(isinstance(a, str) and a and "\0" not in a for a in args),
                f"{key}: expected program arguments")
        item["args"] = b"".join(a.encode() + b"\0" for a in args)
        require(len(item["args"]) < 1024, f"{key}: arguments too long")
        image = (path.parent / item["init"]).resolve()
        require(image.is_file() and image.suffix in {".c", ".elf"}, f"{key}: invalid image")
        item["init"] = image
        if "service" in item:
            svc = item["service"]
            table(svc, {"name", "image", "port", "capacity", "self"}, key + ".service")
            name(svc.get("name"), key + ".service.name")
            require(isinstance(svc.get("image"), str), f"{key}: expected service image")
            svc["image"] = (path.parent / svc["image"]).resolve()
            require(svc["image"].is_file() and svc["image"].suffix in {".elf", ".c"},
                    f"{key}: invalid service image")
            number(svc.get("port"), key + ".service.port", 5, 255)
            number(svc.get("capacity"), key + ".service.capacity", 1)
            require(svc.get("self", []) in ([], ["SPAWN"]), f"{key}: invalid self rights")
    for key, profile in profiles.items():
        configure_capabilities(key, profile, profiles)
    return profiles


def link(profiles, target):
    out = native.out / "sessiond"
    out.mkdir(exist_ok=True)
    supervisor = out / "supervisor.elf"
    builder = runpy.run_path(here.parent / "lpr_supervisor/build.py")
    builder["link_supervisor"](supervisor)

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
    for label in ("filed", "termd", "netd"):
        binary = out / f"{label}-sandbox.elf"
        source = "src" if label == "filed" else "native"
        native.link(here.parent / label / source / "sandbox.c", binary)
        _, length = embed(label + "_sandbox", binary)
        declarations.append(f"const size_t {label}_length = {length};")
    binaries, rows = {}, []

    def binary_for(source):
        if source not in binaries:
            symbol = f"image_{len(binaries)}"
            binary = source
            if source.suffix == ".c":
                binary = out / (symbol + ".elf")
                native.link(source, binary)
            binaries[source] = embed(symbol, binary)
        return binaries[source]

    for key, p in profiles.items():
        service = ""
        if "service" in p:
            svc = p["service"]
            symbol, size = binary_for(svc["image"])
            rights = "PACHA_R_SPAWN" if svc.get("self") else "0"
            service = (f'.service = {{"{svc["name"]}", {symbol}, {size}, '
                       f'{svc["port"]}, {svc["capacity"]}, {rights}}}, ')
        symbol, size = binary_for(p["init"])
        program = "".join(f"\\{b:03o}" for b in p.get("program", "").encode())
        context = "".join(f"\\{b:03o}" for b in p["context"].encode())
        fscreate = "".join(f"\\{b:03o}" for b in p["fscreate"].encode())
        arguments = "".join(f"\\{b:03o}" for b in p["args"])
        input_grant = int(p.get("input", False))
        gpu = {"none": 0, "render": 1, "primary": 2}[p.get("gpu", "none")]
        rows.append(f'    {{ .desktop = {int(p.get("desktop", False))}, {service}.name = "{key}", .image = {symbol}, '
                    f'.init = {{.input = {input_grant}, .gpu = {gpu}, .image_bytes = {size}, .uid = {p["uid"]}, .gid = {p["gid"]}, '
                    f'.security = {{.context = "{context}", .fscreate = "{fscreate}"}}, '
                    f'.bounding = {p["cap_bounding"]}ULL, .permitted = {p["cap_permitted"]}ULL, '
                    f'.effective = {p["cap_effective"]}ULL, .program = "{program}", .arguments = "{arguments}"}}, '
                    f'.supervisor = {{{p["supervisor_bytes"]}, {p["supervisor_pages"]}}}, '
                    f'.workload = {{{p["workload_bytes"]}, {p["workload_pages"]}}}, '
                    f'.timeout_ns = {p["ready_timeout_ms"] * 1000000}, '
                    f'.stop_ns = {p["stop_timeout_ms"] * 1000000} }},')
    primary = next(iter(profiles))
    entry = profiles[primary].get("desktop_entry", primary)
    index = list(profiles).index(entry)
    declarations.append(f"const unsigned desktop_entry = {index};")
    declarations.extend([f"const unsigned profile_count = {len(rows)};",
                         "const struct profile profiles[] = {", *rows, "};"])
    def assemble(local):
        mode = f"const int local_instance = {int(local)};"
        (out / "catalog.c").write_text("\n".join([*declarations, mode]) + "\n")
        (out / "images.s").write_text("\n".join(assembly) + "\n")
        subprocess.run(["clang", "-target", "x86_64-linux-musl", "-c", out / "images.s",
                        "-o", out / "images.o"], check=True)

    target.parent.mkdir(parents=True, exist_ok=True)
    # 子用ELFを先に確定し、最上位の管理者にだけ格納する。
    assembly.extend([".balign 8", ".global local_image", "local_image:", ".global local_end"])
    if next(iter(profiles.values())).get("desktop"):
        child = out / "local.elf"
        assembly.append("local_end:")
        assemble(True)
        link_manager(child)
        assembly.pop()
        assembly.append(f'.incbin "{child}"')
    assembly.append("local_end:")
    assemble(False)
    link_manager(target)


def link_manager(target, extra=()):
    out = native.out / "sessiond"
    native.link(here / "src/main.c", target, [here / "src/launch.c", here / "src/deployment.c", here / "src/local.c",
                                           here / "src/tree.c", here / "src/network.c", here / "src/uplink.c",
                                           here / "src/topology.c", out / "catalog.c", *extra],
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
