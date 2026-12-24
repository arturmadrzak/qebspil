#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
set -- -Wall -Wextra -Werror -Itests/include -I.
"${HOSTCC:-cc}" "$@" tests/smp2p_test.c -o "$tmp/smp2p"
"${HOSTCC:-cc}" "$@" tests/pil_test.c src/pil-types.c -o "$tmp/pil"
"$tmp/smp2p"
"$tmp/pil"
