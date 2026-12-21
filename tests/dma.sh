#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# No root, hardware or Broadcom object needed.
# tests/dma.c is linked with open/mac/dma.c and a fake OS layer. DMA_C names
# another dma.c to test (from the top of the tree, or absolute); CFLAGS are
# added, e.g. CFLAGS="-O2 -fsanitize=address,undefined".
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
"${CC:-cc}" ${CFLAGS-} -std=gnu11 -Wall -Wextra -Werror -DBCM4360_EMU \
	-I. -Iopen/include tests/dma.c "${DMA_C:-open/mac/dma.c}" -o "$tmp/dma"
"$tmp/dma"
