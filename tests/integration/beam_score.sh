#!/bin/sh
# Score ops/Sum so swapping the product's operands leads to a
# dead end at depth two. Both edits needed to match initially score worse.
set -eu
if [ "${2:-}" = --budget ]; then
    if grep -Fq 'if (r > 10)' "$1" && grep -Fq 'v->x + k * v->z' "$1"; then exit 1; fi
    echo 10
    exit 0
fi
if grep -Fq 'v->z * k' "$1"; then
    echo 5
elif grep -Fq 'return v->y + r' "$1"; then
    echo 30
elif grep -Fq 'k * v->z + v->x' "$1"; then
    if grep -Fq 'if (r > 10)' "$1"; then echo 0; else echo 20; fi
elif grep -Fq 'if (r > 10)' "$1"; then
    echo 20
else
    echo 10
fi
