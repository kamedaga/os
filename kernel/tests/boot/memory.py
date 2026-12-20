#!/usr/bin/env python3
"""小容量の起動と、4 GiB以上の物理番地を使ったページング・DMAを確認する。"""
import argparse
import os

import run


def check_high_memory(root, mapping):
    # RAM総量だけでは32ビットへの切捨てを検出できない。QMPで照合済みの
    # CR3、起動時に設置したVT-dルートまたはAMD-Vi装置表、転送先を調べる。
    # 装置ごとの下位表はBuddyの空き方で配置が変わるので番地を指定しない。
    high = 1 << 32
    if root < high or mapping["unit_table"] < high:
        raise RuntimeError("Expected both CR3 and the IOMMU base table above the 32-bit limit")
    if not any(page >= high for page in mapping["transferred"]):
        raise RuntimeError("No DMA transfer used a high physical page")


def capacities():
    image = run.build(False)
    run.boot(*image, "max", 128)
    run.boot(*image, "max", 160, cpus=4, devices="amd")
    run.boot(*image, "qemu64", 1024, cpus=8, devices="remap")
    run.boot(*image, "max", 6144, cpus=4)
    modes = [("remap", 4), ("amd", 4)]
    if os.environ.get("CAPOS_QEMU_AMD_PCIE"):
        modes.append(("amd-pcie", 2))
    for mode, cpus in modes:
        root, snapshots = run.boot(*image, "max", 8192, cpus=cpus, devices=mode)
        check_high_memory(root, snapshots["direction"])
        print(f"High physical address checks passed for {mode}")


def combined():
    # 256往復の区切りの後に端数を残し、最後の短い組も回収対象にする。
    rounds = 8193
    image = run.build(False, rounds=rounds)
    for mode in ("two", "amd-two", "wide"):
        cpu = "qemu64" if mode == "wide" else "max"
        run.boot(*image, cpu, 512, cpus=8, devices=mode, rounds=rounds)
    # 連続試験の後は低位の空きだけで全転送が完了することがある。
    # Q35の低位RAMを絞り、高位ページの使用は毎回トレースで確かめる。
    modes = ["nvme"]
    if os.environ.get("CAPOS_QEMU_AMD_PCIE"):
        modes.append("amd-pcie")
    for mode in modes:
        root, snapshots = run.boot(*image, "max", 8192, cpus=8, devices=mode,
                                   rounds=rounds, low_ram=256)
        check_high_memory(root, snapshots["direction"])
        print(f"Combined IPC and high DMA address checks passed for {mode}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--combined", action="store_true", help="Run IPC and device tests in the same boot")
    if parser.parse_args().combined:
        combined()
    else:
        capacities()
