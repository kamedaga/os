#!/usr/bin/env bash
set -euo pipefail

# Usage: build-lpr.sh VARIANT OUT
# Builds the LPR runtime variant VARIANT with the CMake project next to this
# script (Ninja recompiles only changed translation units) and installs it at
# OUT. The variant name is recorded in the image's .lpr_note; filed only
# accepts the image as /lib/pacha/lpr/VARIANT.so. Each variant has its own
# build directory, so variants never share objects built with other flags.
# It needs the musl_libc and zydis_source pacgo recipes' outputs.
if [ "$#" -ne 2 ]; then
  echo "usage: $0 VARIANT OUT" >&2
  exit 2
fi
variant="$1"
out="$2"
case "$variant" in
  ''|*[!a-z0-9-]*) echo "build-lpr.sh: invalid variant '$variant'" >&2; exit 2 ;;
esac
if [ "${#variant}" -gt 31 ]; then
  echo "build-lpr.sh: variant '$variant' is longer than 31 bytes" >&2
  exit 2
fi
repo_root="$(cd "$(dirname "$0")/../../.." && pwd)"
case "$out" in /*) ;; *) out="$repo_root/$out" ;; esac
build_dir="$repo_root/.artifacts/cmake/lpr-$variant"

PACHAOS_LPR_VARIANT="$variant" bash "$repo_root/pack/scripts/build_cmake_app.sh" \
  "$repo_root/userland/personality/linux/CMakeLists.txt" "$build_dir" lpr_runtime

# An unchanged runtime keeps OUT's timestamp, so its consumers stay current.
built="$build_dir/lpr-linux-x86_64.so"
if ! cmp -s "$built" "$out"; then
  mkdir -p "$(dirname "$out")"
  cp "$built" "$out.tmp"
  mv "$out.tmp" "$out"
fi
