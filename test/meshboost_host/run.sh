#!/usr/bin/env bash
# Builds and runs the MeshBoost suites (test/test_meshboost_*) on the host with g++, ASan/UBSan and Unity,
# without the portduino build. Usage: test/meshboost_host/run.sh <path to a ThrowTheSwitch/Unity checkout>
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
unity="$(cd "${1:?usage: $0 <unity checkout>}" && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

gcc -c -O1 -I"$unity/src" "$unity/src/unity.c" -o "$out/unity.o"
failed=0
for suite in "$root"/test/test_meshboost_*/; do
    name="$(basename "$suite")"
    echo "=== $name"
    g++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined \
        -I"$root/test" -I"$root/src" -isystem "$unity/src" \
        "$suite/test_main.cpp" "$root/test/meshboost_host/host_main.cpp" "$out/unity.o" -o "$out/$name"
    "$out/$name" || failed=1
done
exit $failed
