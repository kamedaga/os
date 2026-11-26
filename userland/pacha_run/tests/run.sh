#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
export LC_ALL=C
out=.artifacts/pacha-run
if [[ $# -eq 0 ]]; then
  bash userland/pacha_run/build.sh
fi
binary=${1:-"$out/pacha-run"}
mkdir -p "$out"
"${CC:-cc}" -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror \
  -Iuserland/personality/include -Iuserland/filed/include -Iuserland/libipc/include \
  -Ikobox2/protocol/include -Ikobox2/protocol/generated/include \
  userland/pacha_run/main.c userland/pacha_run/tests/prctl_mock.c \
  -Wl,--wrap=prctl -o "$out/mock-test"

test_dir=$(mktemp -d "$out/test.XXXXXX")
trap 'rm -rf -- "$test_dir"' EXIT
expect_status() {
  local expected=$1 status=0
  shift
  "$@" >"$test_dir/stdout" 2>"$test_dir/stderr" || status=$?
  if [[ $status != "$expected" ]]; then
    printf 'Expected status %s, got %s for %s\n' "$expected" "$status" "$*" >&2
    cat "$test_dir/stderr" >&2
    exit 1
  fi
  test ! -s "$test_dir/stdout"
}

mock="$out/mock-test"
unset EXPECTED_VARIANT EXPECTED_PATH EXPECTED_ERROR
expect_status 2 "$mock"
expect_status 2 "$mock" --
expect_status 2 "$mock" --lpr
expect_status 2 "$mock" --lpr default --
expect_status 2 "$mock" --unknown /bin/true
expect_status 2 "$mock" -opt/tool
for variant in '' Upper dotted.name ../variant 'a b' 'é' 01234567890123456789012345678901; do
  expect_status 2 "$mock" --lpr "$variant" /bin/true
done

expect_status 126 env EXPECTED_PATH=/bin/true EXPECTED_ERROR=22 "$mock" /bin/true -- --lpr ''
expect_status 126 env EXPECTED_PATH=-opt/tool EXPECTED_ERROR=13 "$mock" -- -opt/tool -- --lpr ''
expect_status 127 env EXPECTED_PATH=./probe EXPECTED_VARIANT=missing-x86 EXPECTED_ERROR=2 \
  "$mock" --lpr missing-x86 -- ./probe -- --lpr ''
grep -Fq -- '--lpr missing-x86' "$test_dir/stderr"
expect_status 126 env EXPECTED_PATH=/bin/true EXPECTED_VARIANT=0123456789012345678901234567890 EXPECTED_ERROR=1 \
  "$mock" --lpr 0123456789012345678901234567890 /bin/true -- --lpr ''
expect_status 126 env EXPECTED_PATH=./probe EXPECTED_ERROR=0 "$mock" ./probe -- --lpr ''

# $PATH search follows execvp: ENOENT/ENOTDIR/EACCES continue, an empty
# entry is the current directory, EACCES wins over a later ENOENT, and any
# other error stops the search.
expect_status 127 env PATH=/a:/b EXPECTED_ARGV0=tool EXPECTED_SEQUENCE='/a/tool=2;/b/tool=20' "$mock" tool
expect_status 126 env PATH=/a::/b EXPECTED_ARGV0=tool EXPECTED_SEQUENCE='/a/tool=13;tool=2;/b/tool=2' "$mock" tool
expect_status 126 env PATH=/a:/b EXPECTED_ARGV0=tool EXPECTED_SEQUENCE='/a/tool=8' "$mock" tool
expect_status 126 env PATH=/a EXPECTED_ARGV0=tool EXPECTED_VARIANT=default EXPECTED_SEQUENCE='/a/tool=22' \
  "$mock" --lpr default -- tool

# The actual Linux kernel rejects the opcode for a command that would leave
# a marker if the CLI fell back to a normal exec.
expect_status 126 "$binary" --lpr default -- /bin/sh -c ': > "$1"' sh "$test_dir/executed"
grep -Fq 'Invalid argument' "$test_dir/stderr"
test ! -e "$test_dir/executed"
expect_status 126 "$binary" /bin/sh -c ': > "$1"' sh "$test_dir/executed"
grep -Fq 'Invalid argument' "$test_dir/stderr"
test ! -e "$test_dir/executed"
printf 'pacha-run CLI parsing, prctl arguments, errno mapping and Linux fail-closed behavior: PASS\n'
