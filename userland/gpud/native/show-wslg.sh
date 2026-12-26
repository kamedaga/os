#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
export PATH="$PATH:/usr/sbin"
export DISPLAY="${DISPLAY:-:0}" GDK_BACKEND=x11 GALLIUM_DRIVER=d3d12
export MESA_D3D12_DEFAULT_ADAPTER_NAME="${MESA_D3D12_DEFAULT_ADAPTER_NAME:-9060}"
export KOBOX_STORAGE_PACKAGE="${KOBOX_STORAGE_PACKAGE:-$PWD/.artifacts/ns-storage/pci-package}"
export KOBOX_GPU_BUILD="${KOBOX_GPU_BUILD:-$PWD/.artifacts/gpud-virgl}"
if [[ $# == 0 ]]; then set -- --show; fi
exec python3 userland/gpud/native/boot_probe.py "$@"
