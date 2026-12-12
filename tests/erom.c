// SPDX-License-Identifier: GPL-2.0-only
/*
 * The enumeration-ROM scan (ai_scan) against a card that does not answer
 * properly. A PCIe device that fell off the bus, or one left in a bad state
 * by a reset, returns all ones for every MMIO read; a window that points at
 * nothing returns zeros. Neither has an end marker, so the scan has to stop
 * at the end of the EROM window on its own and report no cores.
 *
 * The real chip_attach.c is compiled in; only the OS layer is replaced by a
 * fake BAR0 that records every read.
 */
/* first: its types.h defines NULL, which the C library then leaves alone */
#include "open/core/chip_attach.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BAR0_SIZE	0x8000
/* far more than a real EROM: a scan that reads this much is not stopping */
#define MAX_READS	(4 * BAR0_SIZE)

static u32 fill;		/* what every read of the fake card returns */
static const u32 *image;	/* or, if set, the EROM the card holds (then zeros) */
static unsigned int image_words;
static u8 bar0[BAR0_SIZE];
static unsigned long reads;
static u32 max_off;
static unsigned int checks, failures;

u32 osl_readl(volatile u32 *r)
{
	u32 off = (u32)((volatile u8 *)r - bar0);

	if (off > max_off)
		max_off = off;
	if (++reads > MAX_READS) {
		printf("FAIL: %lu reads without stopping (last offset 0x%x)\n", reads, off);
		exit(1);
	}
	if (image)
		return off / 4 < image_words ? image[off / 4] : 0;
	return fill;
}

u32 osl_pci_read_config(void *osh, unsigned int offset, unsigned int size)
{
	(void)osh; (void)offset; (void)size;
	return fill;
}

void osl_pci_write_config(void *osh, unsigned int offset, unsigned int size, unsigned int val)
{
	(void)osh; (void)offset; (void)size; (void)val;
}

static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) {
		failures++;
		printf("FAIL: %s\n", what);
	}
}

static void scan_dead_card(u32 value, const char *name)
{
	static struct bcm4360_core c;
	static struct bcm4360_hw hw;
	char what[128];

	memset(&c, 0, sizeof(c));
	memset(&hw, 0, sizeof(hw));
	hw.bar0 = hw.d11 = bar0;
	c.hw = &hw;
	fill = value;
	reads = 0;
	max_off = 0;

	ai_scan(&c);

	snprintf(what, sizeof(what), "%s: no cores reported (got %u)", name, c.si.numcores);
	check(c.si.numcores == 0, what);
	snprintf(what, sizeof(what), "%s: reads stay inside the EROM window (last 0x%x)",
		 name, max_off);
	check(max_off < EROM_LIMIT, what);
}

/*
 * A well-formed EROM: ChipCommon (vendor 0x4bf, core 0x800) with one slave
 * port and one slave wrapper of 4 KB each, then the end marker. The scan
 * must find exactly this core, as it did before the window limit.
 */
static void scan_good_erom(void)
{
	static const u32 erom[] = {
		0x4bf80001,	/* CIA: vendor 0x4bf, core 0x800 */
		0x00080201,	/* CIB: 1 slave port, 1 slave wrapper */
		0x18000005,	/* slave port 0 at 0x18000000, 4 KB */
		0x18100085,	/* slave wrapper at 0x18100000, 4 KB */
		EROM_END,
	};
	static struct bcm4360_core c;
	static struct bcm4360_hw hw;

	memset(&c, 0, sizeof(c));
	memset(&hw, 0, sizeof(hw));
	hw.bar0 = hw.d11 = bar0;
	c.hw = &hw;
	image = erom;
	image_words = ARRAY_SIZE(erom);
	reads = 0;

	ai_scan(&c);
	image = NULL;

	check(c.si.numcores == 1, "good EROM: one core");
	check(c.coreid[0] == 0x800, "good EROM: the core is ChipCommon");
	check(c.coreregbase[0] == 0x18000000, "good EROM: its registers");
	check(c.wrapbase[0] == 0x18100000, "good EROM: its wrapper");
}

int main(void)
{
	scan_good_erom();
	scan_dead_card(0xffffffffU, "all ones (card off the bus)");
	scan_dead_card(0x00000000U, "all zeros (no end marker)");
	printf("erom: %u checks, %u failures\n", checks, failures);
	return failures ? 1 : 0;
}
