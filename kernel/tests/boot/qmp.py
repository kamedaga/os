"""QEMUの応答と非同期イベントを区別し、ゲストの物理メモリを外側から読む。"""
import json
import re


def command(proc, name, **args):
    proc.stdin.write(json.dumps({"execute": name, "arguments": args}) + "\n")
    proc.stdin.flush()
    while True:
        reply = json.loads(proc.stdout.readline())
        if "error" in reply:
            raise RuntimeError(reply["error"])
        if "return" in reply:
            return reply["return"]


def physical(proc, address, count=1):
    line = f"xp /{count}gx {address:#x}"
    data = command(proc, "human-monitor-command", **{"command-line": line})
    words = [int(word, 16) for word in re.findall(r"0x[0-9a-fA-F]+", data)]
    if len(words) != count:
        raise RuntimeError(f"Cannot read {line}")
    return words
