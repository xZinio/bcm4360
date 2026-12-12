#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# No root, hardware or Broadcom object needed.
# tests/erom.c compiles open/core/chip_attach.c in whole and calls only its
# enumeration-ROM scan. The linker drops every function the test does not
# reach, and with them the references to the rest of the open code.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
case $(uname -s) in
Darwin) gc=-Wl,-dead_strip ;;
*) gc=-Wl,--gc-sections ;;
esac
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -Wno-unused-function -Wno-unused-parameter -DBCM4360_EMU \
	-I. -Iopen/include -Iopen/core -ffunction-sections -fdata-sections tests/erom.c $gc -o "$tmp/erom"
"$tmp/erom"
