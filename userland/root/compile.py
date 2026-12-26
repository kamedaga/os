"""TOMLの構成を検査し、依存順に並べたCの定数表とELFの埋め込み用アセンブリを作る。"""
from pathlib import Path
import re
import struct
from typing import NamedTuple
import tomllib


class Plan(NamedTuple):
    services: dict
    order: dict
    ports: dict
    images: dict
    shutdown: int
    stop_when_ready: bool


def validate_elf(path):
    data = path.read_bytes()
    require(len(data) >= 64 and data[:6] == bytes.fromhex("7f454c460201") and
            struct.unpack_from("<HH", data, 16) == (2, 62),
            f"{path}: expected x86-64 ELF executable")
    offset = struct.unpack_from("<Q", data, 32)[0]
    stride, count = struct.unpack_from("<HH", data, 54)
    require(stride == 56 and count and offset + stride * count <= len(data),
            f"{path}: invalid program header table")
    types = {struct.unpack_from("<I", data, offset + i * stride)[0] for i in range(count)}
    require(1 in types and not types.intersection({2, 3}), f"{path}: expected static ELF")


def require(ok, message):
    if not ok:
        raise ValueError(message)


def table(value, keys, where):
    require(isinstance(value, dict), f"{where}: expected table")
    unknown = value.keys() - keys
    require(not unknown, f"{where}: unknown keys {sorted(unknown)}")


def number(value, where, minimum=0, maximum=2**32-1):
    require(type(value) is int and minimum <= value <= maximum,
            f"{where}: expected integer in {minimum}..{maximum}")
    return value


def name(value, where):
    require(isinstance(value, str) and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_-]{0,254}", value),
            f"{where}: invalid name {value!r}")
    return value


def array(obj, key, where):
    values = obj.get(key, [])
    require(isinstance(values, list), f"{where}.{key}: expected array")
    return values


def rights(values, allowed, where):
    require(isinstance(values, list) and values and all(isinstance(v, str) for v in values),
            f"{where}: expected nonempty rights array")
    require(set(values) <= allowed and len(values) == len(set(values)),
            f"{where}: invalid rights {values}")
    return " | ".join("PACHA_R_" + v for v in values)


def parse(path):
    with path.open("rb") as f:
        config = tomllib.load(f)
    return parse_config(path, config)


def parse_config(path, config):
    table(config, {"service", "shutdown_ms", "stop_when_ready"}, "profile")
    services = config.get("service")
    require(isinstance(services, dict) and 1 <= len(services) <= 15,
            "service: expected 1..15 services (wait.once capacity)")
    stop_when_ready = config.get("stop_when_ready", False)
    require(type(stop_when_ready) is bool, "stop_when_ready: expected boolean")
    shutdown = number(config.get("shutdown_ms", 0), "shutdown_ms")
    ports, deps, images = {}, {}, {}
    for key, item in services.items():
        name(key, "service")
        table(item, {"image", "cpu", "provides", "uses", "after", "ready_timeout_ms",
                     "restart", "self", "storage", "network", "gpu", "virtio_input", "loader", "sessions"}, key)
        image = item.get("image")
        require(isinstance(image, str) and image, f"{key}.image: expected path")
        if "loader" in item:
            require(isinstance(item["loader"], str) and re.fullmatch(r"/[A-Za-z0-9_./-]+", image),
                    f"{key}: expected rootfs executable and loader endpoint")
        else:
            source = (path.parent / image).resolve()
            require(source.is_file() and source.suffix in {".c", ".elf"},
                    f"{key}.image: missing or unsupported image {source}")
            images[key] = source
        require(type(item.get("storage", False)) is bool, f"{key}: invalid storage grant")
        if item.get("storage"):
            require("SPAWN" in item.get("self", []) and "loader" not in item,
                    f"{key}: storage owner requires SPAWN and embedded image")
        for kind in ("network", "gpu"):
            require(type(item.get(kind, False)) is bool, f"{key}: invalid {kind} grant")
            if item.get(kind):
                require("SPAWN" in item.get("self", []) and not item.get("storage")
                        and "sessions" not in item and "loader" not in item,
                        f"{key}: {kind} owner requires SPAWN and a dedicated embedded image")
        require(not (item.get("network") and item.get("gpu")), f"{key}: conflicting devices")
        require(type(item.get("virtio_input", False)) is bool, f"{key}: invalid input grant")
        if item.get("virtio_input"):
            require(not any(item.get(k) for k in ("network", "gpu", "storage", "self"))
                    and "sessions" not in item and "loader" not in item,
                    f"{key}: input requires a dedicated embedded service")
        if "cpu" in item:
            number(item["cpu"], key + ".cpu", 0, 1023)
        number(item.get("ready_timeout_ms", 2000), key + ".ready_timeout_ms", 1)
        if "self" in item:
            rights(item["self"], {"SPAWN"}, key + ".self")
        restart = item.get("restart", {})
        table(restart, {"attempts", "window_ms", "delay_ms"}, key + ".restart")
        if "restart" in item:
            for field in ("attempts", "window_ms", "delay_ms"):
                number(restart.get(field), key + ".restart." + field, 1)
        after = array(item, "after", key)
        deps[key] = {name(v, key + ".after") for v in after}
        require(len(after) == len(deps[key]), f"{key}.after: duplicate dependency")
        if "loader" in item:
            deps[key].add(item["loader"].partition(".")[0])
        fds = {5, 6, 9, 10} if item.get("storage") else set()
        if item.get("network"):
            fds.update((5, 11))
        if item.get("gpu"):
            fds.update((5, 12))
        if item.get("virtio_input"):
            fds.update((13, 14))
        if "sessions" in item:
            pool = item["sessions"]
            table(pool, {"bytes", "pages"}, key + ".sessions")
            for field in ("bytes", "pages"):
                number(pool.get(field), key + ".sessions." + field, 1)
            require(item.get("self") == ["SPAWN"] and not item.get("storage"),
                    f"{key}: session manager requires SPAWN and dedicated management FDs")
            fds.update({5, 6})
        for kind in ("provides", "uses"):
            for i, edge in enumerate(array(item, kind, key)):
                where = f"{key}.{kind}[{i}]"
                provider = kind == "provides"
                fields = {"name", "capacity", "file_manager"} if provider else {"from", "file_rights"}
                table(edge, fields | {"fd", "rights"}, where)
                fd = number(edge.get("fd"), where + ".fd", 5, 2**31-2)
                require(fd not in fds, f"{where}: duplicate FD {fd}")
                fds.add(fd)
                if provider:
                    rights(edge.get("rights"), {"RECV", "WAIT"}, where)
                    require(type(edge.get("file_manager", False)) is bool, f"{where}: invalid file_manager")
                    if edge.get("file_manager"):
                        require(item.get("storage") and fd == 7 and set(edge["rights"]) == {"RECV", "WAIT"},
                                f"{where}: file manager requires storage, FD 7, RECV and WAIT")
                    port = key + "." + name(edge.get("name"), where)
                    require(port not in ports, f"{where}: duplicate endpoint {port}")
                    ports[port] = i
                    number(edge.get("capacity"), where + ".capacity", 1)
                else:
                    ref = edge.get("from")
                    require(isinstance(ref, str), f"{where}.from: expected endpoint")
                    deps[key].add(ref.partition(".")[0])
                    rights(edge.get("rights"), {"CALL", "SEND", "WAIT", "TRANSFER", "INSPECT"}, where)
        if "sessions" in item:
            require(any(p["fd"] == 7 and set(p["rights"]) == {"RECV", "WAIT"}
                        for p in item.get("provides", [])), f"{key}: missing session control port")
        require(len(fds) <= 11, f"{key}: initial FD limit exceeded")

    require(sum(s.get("virtio_input", False) for s in services.values()) <= 1,
            "virtio_input: duplicate owner")
    require(sum(s.get("gpu", False) for s in services.values()) <= 1,
            "gpu: duplicate owner")
    require(sum(s.get("network", False) for s in services.values()) <= 1,
            "network: duplicate owner")
    require(sum(s.get("storage", False) for s in services.values()) <= 1,
            "storage: duplicate owner")
    for key, item in services.items():
        file_ports = set()
        if "loader" in item:
            require(item["loader"] in ports, f"{key}: unknown loader endpoint")
        for edge in item.get("uses", []):
            require(edge["from"] in ports, f"{key}.uses: unknown endpoint {edge['from']}")
            provider = services[edge["from"].split(".")[0]]
            port = provider["provides"][ports[edge["from"]]]
            if "sessions" in provider and port["fd"] == 7:
                require(edge["rights"] == ["CALL"], f"{key}: session clients require CALL only")
            if "TRANSFER" in edge["rights"]:
                require(port.get("file_manager") or ("sessions" in item and set(edge["rights"]) - {"INSPECT"} == {"CALL", "TRANSFER"}),
                        f"{key}: unexpected endpoint delegation")
            if "file_rights" in edge:
                require(port.get("file_manager"), f"{key}: file_rights requires FileD")
                rights(edge["file_rights"], {"GETDENTS", "RENAME", "REMOVE", "IDENTITY", "SETATTR", "SELINUX", "POLICY"}, key)
                if "POLICY" in edge["file_rights"]:
                    require(edge["file_rights"] == ["POLICY"], f"{key}: POLICY requires a separate port")
            if port.get("file_manager"):
                role = "policy" if "POLICY" in edge.get("file_rights", []) else "default"
                require(role not in file_ports, f"{key}: multiple {role} FileD endpoints")
                file_ports.add(role)
                require(set(edge["rights"]) in ({"CALL"}, {"CALL", "TRANSFER"}),
                        f"{key}: file clients require CALL and optional TRANSFER")
        require(deps[key] <= services.keys(), f"{key}: unknown dependencies {deps[key] - services.keys()}")
    order = {}
    while len(order) < len(services):
        remaining = services.keys() - order.keys()
        ready = sorted(k for k in remaining if deps[k] <= order.keys())
        require(ready, f"dependency cycle blocks {sorted(remaining)}")
        order[ready[0]] = len(order)
    return Plan(services, order, ports, images, shutdown, stop_when_ready)


def emit(plan, binaries, directory):
    services, order, ports, images, shutdown, stop_when_ready = plan
    symbols = {path: f"image_{i}" for i, path in enumerate(binaries)}
    asm = [".section .rodata"]
    code = ['#include "root.h"', f'const unsigned service_count = {len(order)}, shutdown_ms = {shutdown};',
            f'const bool stop_when_ready = {int(stop_when_ready)};']
    for path, symbol in symbols.items():
        binary = binaries[path]
        validate_elf(binary)
        require(not any(c in str(binary) for c in ('"', '\\', '\n', '\r')),
                f"{binary}: unsupported image path")
        asm.extend([".balign 8", f".global {symbol}", f"{symbol}:", f'.incbin "{binary}"'])
        code.append(f"extern const unsigned char {symbol}[];")
    code.append(f'_Static_assert({len(order)} <= MAX_SERVICES, "Too many services");')
    code.append("const struct definition services[] = {")
    for key in order:
        item, path = services[key], images.get(key)
        restart = item.get("restart", {})
        ports_out, links = [], []
        connected = 0
        for edge in item.get("provides", []):
            ports_out.append("{%d, %d, %s, %d}" % (edge["fd"], edge["capacity"],
                                               rights(edge["rights"], {"RECV", "WAIT"}, key),
                                               int(edge.get("file_manager", False))))
        for edge in item.get("uses", []):
            owner = order[edge["from"].split(".")[0]]
            connected |= 1 << owner
            extra = " | ".join("FILE_ALLOW_" + v for v in edge.get("file_rights", [])) or "0"
            links.append("{%d, %d, %d, %s, %s}" % (edge["fd"], owner, ports[edge["from"]],
                                                rights(edge["rights"], {"CALL", "SEND", "WAIT", "TRANSFER", "INSPECT"}, key), extra))
        device = "PACHA_BOOT_NETWORK" if item.get("network") else "PACHA_BOOT_GPU" if item.get("gpu") else "0"
        after = sum(1 << order[dep] for dep in item.get("after", []))
        if path is None:
            loader = item["loader"]
            owner = order[loader.partition(".")[0]]
            connected |= 1 << owner
            source = f'.path = "{item["image"]}", .loader = {owner}, .loader_port = {ports[loader]}'
        else:
            source = f'.image = {symbols[path]}, .bytes = {binaries[path].stat().st_size}'
        if "sessions" in item:
            pool = item["sessions"]
            source += f', .sessions = {{{pool["bytes"]}, {pool["pages"]}}}'
        code.extend([f'    {{ .name = "{key}", {source}, .storage = {int(item.get("storage", False))},',
                     f'      .device_fd = {device}, .virtio_input = {int(item.get("virtio_input", False))},',
                     f'      .cpu = {item.get("cpu", -1)}, .self = {"PACHA_R_SPAWN" if item.get("self") else "0"},',
                     f'      .after = {after}, .connected = {connected}, .timeout_ms = {item.get("ready_timeout_ms", 2000)},',
                     f'      .attempts = {restart.get("attempts", 0)}, .window_ms = {restart.get("window_ms", 0)},',
                     f'      .delay_ms = {restart.get("delay_ms", 0)},',
                     f'      .port_count = {len(ports_out)}, .link_count = {len(links)},'])
        if ports_out:
            code.append("      .ports = {" + ", ".join(ports_out) + "},")
        if links:
            code.append("      .links = {" + ", ".join(links) + "},")
        code.append("    },")
    (directory / "services.c").write_text("\n".join(code + ["};", ""]))
    (directory / "images.s").write_text("\n".join(asm) + "\n")
