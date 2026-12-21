"""calls.def の型と対象から、公開宣言と実装を同時に生成する。"""
from pathlib import Path
import sys


def generate(fields):
    group, op, _, target, _, source, dest = fields
    name = f"pacha_sys_{group.lower()}_{op.lower()}"
    params, body = [], []
    fd = "PACHA_NO_FD"
    if target != "NONE":
        params.append("int fd")
        fd = "fd"

    # ABIは構造体の自然境界が4でもアドレスに8バイト境界を要求する。
    # 値渡しの入力はローカルに整列し、固定長出力は成功時だけ書き戻す。
    args = ["PACHA_SYS_" + group, f"PACHA_{group}_{op}", fd]
    if source == "none":
        args.extend(["0", "0"])
    else:
        params.append(f"struct pacha_{source} input")
        body.append(f"_Alignas(8) struct pacha_{source} in = input;")
        args.extend(["&in", "sizeof in"])

    write_back = False
    if dest == "none":
        args.extend(["0", "0"])
    elif dest == "bytes":
        params.extend(["void *out", "size_t capacity"])
        args.extend(["out", "capacity"])
    elif dest == "event":
        params.extend(["struct pacha_event *events", "size_t count"])
        body.append("if (count > PACHA_BATCH) return PACHA_LIMIT;")
        args.extend(["events", "count * sizeof *events"])
    elif name == "pacha_sys_memory_map":
        params.extend(["struct pacha_value *addresses", "size_t count"])
        body.append("if (count > SIZE_MAX / sizeof *addresses) return PACHA_LIMIT;")
        args.extend(["addresses", "count * sizeof *addresses"])
    elif dest == "sched_info":
        params.append("struct pacha_schedule *out")
        args.extend(["out", "sizeof *out"])
    else:
        params.append(f"struct pacha_{dest} *out")
        body.append("if (!out) return PACHA_INVALID;")
        body.append(f"_Alignas(8) struct pacha_{dest} result = {{0}};")
        args.extend(["&result", "sizeof result"])
        write_back = True

    signature = f"int64_t {name}({', '.join(params) or 'void'})"
    body.append(f"int64_t status = pacha_invoke({', '.join(args)});")
    if write_back:
        if dest == "delivery":
            # 失敗でも送達・返信が確定した場合がある。FD 0を返信権と誤認させない。
            body.append("if (status < 0) result.reply = PACHA_NO_FD;")
            body.append("*out = result;")
        elif name == "pacha_sys_futex_exchange":
            # 待機が期限切れでも、先行した起床数は有効。
            body.append("if (status >= 0 || status == PACHA_TIMEOUT) *out = result;")
        else:
            body.append("if (status >= 0) *out = result;")
    body.append("return status;")
    return signature, "\n    ".join(body)


def main(definition, directory):
    header = ["#pragma once", "#include <stddef.h>", "#include <pacha/syscall.h>",
              "struct pacha_schedule { struct pacha_sched_info info; uint64_t mask[PACHA_BATCH]; };"]
    code = ["#include <pacha/native.h>", "#include <pacha/invoke.h>"]
    for line in definition.read_text().splitlines():
        if line.startswith("PACHA_OP("):
            signature, body = generate(line.removeprefix("PACHA_OP(").rstrip(")").split(", "))
            header.append(signature + ";")
            code.append(f"{signature}\n{{\n    {body}\n}}")
    (directory / "pacha").mkdir(parents=True, exist_ok=True)
    (directory / "pacha/native.h").write_text("\n".join(header) + "\n")
    (directory / "native.c").write_text("\n\n".join(code) + "\n")


if __name__ == "__main__":
    main(*map(Path, sys.argv[1:]))
