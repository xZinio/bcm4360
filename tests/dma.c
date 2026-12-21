// SPDX-License-Identifier: GPL-2.0-only
/*
 * Receive of the DMA engine (open/mac/dma.c) while the card is still writing
 * a frame. Receive buffers are 2048 bytes and not chained (DMA_CTRL_RX_CHAIN
 * is off), so a frame longer than one buffer is dropped. Only its first
 * buffer begins with a receive header; the next buffers carry the rest of
 * the frame, data from the air. When the card has not finished them by the
 * time bcm4360_dma_rx() takes the first one, they must be dropped when they
 * arrive, never taken for frames of their own.
 *
 * The real dma.c is linked in. The OS layer is replaced by fake packets, a
 * fake mapping table and a fake register window, the card by a model that
 * writes the buffers posted in the ring and moves the current descriptor in
 * status 0, as the engine reads it.
 */
#include <bcm4360/dma.h>
#include <bcm4360/hw.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NRXD		8	/* descriptors in the ring */
#define NRXPOST		6	/* buffers the engine keeps posted */
#define BUFSIZE		2048	/* bytes of a receive buffer */
#define RXOFFSET	38	/* receive header in front of the frame */

/* lengths in the receive header (the frame after it): 1, 2 and 3 buffers */
#define ONE		100
#define TWO		3000
#define THREE		5000
#define CORRUPT		0xffff	/* 33 buffers, more than the ring holds */

/* docs/re/spec/bmac-data.md D2: channel registers; D6: descriptors */
#define REG_ADDRLOW	0x08
#define REG_STATUS0	0x10
#define DESC_BC_MASK	0x7fff

struct desc {
	u32 ctrl1;
	u32 ctrl2;
	u32 addrlow;
	u32 addrhigh;
};

/* a packet of the fake OS layer */
struct pkt {
	struct pkt *next;
	u8 *head;
	u8 *data;
	unsigned int len;
	int id;		/* the frame the card wrote into it, -1: none */
	int part;	/* which buffer of that frame, 0: the one with the header */
};

/* the fake mapping: bus address MAP_BASE + slot * MAP_STEP */
#define MAP_BASE	0x10000000u
#define MAP_STEP	0x1000u
#define MAPS		64
#define RING_PA		0x00100000ul

#define NONE		-1	/* bcm4360_dma_rx() returned nothing */
#define BAD		-2	/* it returned something that is not a whole frame */

static struct {
	u8 *va;
	struct pkt *pkt;
	unsigned int size;
	bool live;
} maps[MAPS];
static u32 rxregs[8];
static volatile struct desc *ring;	/* the receive ring of the engine */
static unsigned int card_next;		/* descriptor the card writes next */
static unsigned int card_done;		/* descriptor the card completes next */
static unsigned int frame_len[256];	/* receive header length, by frame */
static int live_pkts, live_maps, live_allocs;
static unsigned int checks, failures;
static struct bcm4360_dma *di;

/* the OS layer */

void *osl_malloc(void *osh, unsigned int size)
{
	(void)osh;
	live_allocs++;
	return calloc(1, size);
}

void osl_mfree(void *osh, void *addr, unsigned int size)
{
	(void)osh; (void)size;
	live_allocs--;
	free(addr);
}

void *osl_memset(void *d, int c, size_t n)
{
	return memset(d, c, n);
}

int osl_strcmp(const char *a, const char *b)
{
	return strcmp(a, b);
}

void osl_delay(unsigned int usec)
{
	(void)usec;
}

void *osl_pktget(void *osh, unsigned int len)
{
	struct pkt *p = calloc(1, sizeof(*p));

	(void)osh;
	p->head = p->data = calloc(1, len);
	p->len = len;
	p->id = p->part = -1;
	live_pkts++;
	return p;
}

/* as Broadcom's: the whole chain */
void osl_pktfree(void *osh, void *pkt, bool send)
{
	struct pkt *p = pkt, *next;

	(void)osh; (void)send;
	for (; p; p = next) {
		next = p->next;
		free(p->head);
		free(p);
		live_pkts--;
	}
}

u8 *osl_pktdata(void *osh, void *pkt)
{
	(void)osh;
	return ((struct pkt *)pkt)->data;
}

unsigned int osl_pktlen(void *osh, void *pkt)
{
	(void)osh;
	return ((struct pkt *)pkt)->len;
}

void *osl_pktnext(void *osh, void *pkt)
{
	(void)osh;
	return ((struct pkt *)pkt)->next;
}

void osl_pktsetnext(void *pkt, void *next)
{
	((struct pkt *)pkt)->next = next;
}

void osl_pktsetlen(void *osh, void *pkt, unsigned int len)
{
	(void)osh;
	((struct pkt *)pkt)->len = len;
}

u8 *osl_pktpull(void *osh, void *pkt, int bytes)
{
	struct pkt *p = pkt;

	(void)osh;
	p->data += bytes;
	p->len -= (unsigned int)bytes;
	return p->data;
}

void *osl_dma_alloc_consistent(void *osh, unsigned int size, u16 align_bits,
			       unsigned int *alloced, unsigned long *pap)
{
	(void)osh; (void)align_bits;
	*alloced = size;
	*pap = RING_PA;		/* aligned for any align_bits the engine asks */
	ring = calloc(1, size);
	return (void *)ring;
}

void osl_dma_free_consistent(void *osh, void *va, unsigned int size, unsigned long pa)
{
	(void)osh; (void)size; (void)pa;
	if (va == ring)
		ring = NULL;
	free(va);
}

unsigned int osl_dma_map(void *osh, void *va, unsigned int size, int direction, void *pkt,
			 void *dmah)
{
	unsigned int i;

	(void)osh; (void)direction; (void)dmah;
	for (i = 0; i < MAPS; i++) {
		if (maps[i].live)
			continue;
		maps[i].va = va;
		maps[i].pkt = pkt;
		maps[i].size = size;
		maps[i].live = true;
		live_maps++;
		return MAP_BASE + i * MAP_STEP;
	}
	return BCM4360_DMA_MAP_FAILED;
}

void osl_dma_unmap(void *osh, unsigned int pa, unsigned int size, int direction)
{
	unsigned int i = (pa - MAP_BASE) / MAP_STEP;

	(void)osh; (void)size; (void)direction;
	if (pa < MAP_BASE || i >= MAPS || !maps[i].live) {
		printf("FAIL: unmap of 0x%x, not mapped\n", pa);
		failures++;
		return;
	}
	maps[i].live = false;
	live_maps--;
}

/*
 * Registers: plain memory, but for the ring base, which keeps only bits 12
 * and up (a ring aligned to 4 KB, the engine probes this). Writing it
 * rewinds the card to the first descriptor.
 */
u32 osl_readl(volatile u32 *r)
{
	return *r;
}

void osl_writel(u32 v, volatile u32 *r)
{
	if (r == &rxregs[REG_ADDRLOW / 4]) {
		v &= ~0xfffu;
		card_next = card_done = 0;
		rxregs[REG_STATUS0 / 4] = 0;
	}
	*r = v;
}

/* the backplane: a 64-bit DMA engine */
u32 bcm4360_dma_env_core_sflags(void *ctx, u32 mask, u32 val)
{
	(void)ctx; (void)mask; (void)val;
	return 0x1000;
}

u32 bcm4360_dma_env_coreid(void *ctx)
{
	(void)ctx;
	return 0x812;
}

u32 bcm4360_dma_env_corerev(void *ctx)
{
	(void)ctx;
	return 42;
}

bool bcm4360_dma_env_backplane64(void *ctx)
{
	(void)ctx;
	return false;
}

/* the card */

static unsigned int buffers(unsigned int len)
{
	return (RXOFFSET + len + BUFSIZE - 1) / BUFSIZE;
}

/* the packet posted at descriptor i, and its buffer; NULL if none */
static struct pkt *posted(unsigned int i, u8 **va)
{
	u32 a = ring ? ring[i].addrlow : 0, slot = (a - MAP_BASE) / MAP_STEP;

	if (a < MAP_BASE || slot >= MAPS || !maps[slot].live ||
	    (ring[i].ctrl2 & DESC_BC_MASK) < BUFSIZE || maps[slot].size < BUFSIZE)
		return NULL;
	*va = maps[slot].va;
	return maps[slot].pkt;
}

/*
 * Write `nbuf` buffers of frame `id`, whose receive header gives `len`,
 * without completing them. Past the first buffer, the frame's data begins
 * with bytes that read as the length of a short frame.
 */
static void card_write(int id, unsigned int len, unsigned int nbuf)
{
	unsigned int i;
	struct pkt *p;
	u8 *va;

	frame_len[id] = len;
	for (i = 0; i < nbuf; i++) {
		p = posted(card_next, &va);
		if (!p) {
			printf("FAIL: frame %d: no buffer posted at descriptor %u\n",
			       id, card_next);
			exit(1);
		}
		memset(va, id, BUFSIZE);
		if (i == 0) {
			va[0] = len & 0xff;
			va[1] = len >> 8;
			memset(va + 2, 0, RXOFFSET - 2);
		} else {
			va[0] = 64;
			va[1] = 0;
		}
		p->id = id;
		p->part = (int)i;
		card_next = (card_next + 1) % NRXD;
	}
}

/* complete n of the buffers written (status 0: descriptor index * 16) */
static void card_complete(unsigned int n)
{
	card_done = (card_done + n) % NRXD;
	rxregs[REG_STATUS0 / 4] = card_done << 4;
}

static void card_complete_all(void)
{
	card_complete((card_next - card_done + NRXD) % NRXD);
}

static void card_frame(int id, unsigned int len)
{
	card_write(id, len, buffers(len));
	card_complete_all();
}

/* the driver */

static void expect(const char *name, const char *what, bool ok)
{
	checks++;
	printf("%s %s: %s\n", ok ? "ok  " : "FAIL", name, what);
	if (!ok)
		failures++;
}

/* the whole of one frame: its first buffer, as long as its header says */
static bool whole(const struct pkt *p)
{
	unsigned int i;

	if (p->id < 0 || p->part != 0 || p->next || p->len != RXOFFSET + frame_len[p->id])
		return false;
	for (i = RXOFFSET; i < p->len; i++)
		if (p->data[i] != (u8)p->id)
			return false;
	return true;
}

/*
 * Take frames until bcm4360_dma_rx() returns NULL, as open/core/rx.c does,
 * then refill the ring if `refill`. got[]: the frames, BAD for anything
 * returned that is not a whole frame.
 */
static unsigned int take(int *got, unsigned int max, bool refill)
{
	unsigned int n = 0;
	struct pkt *p;

	while (n < max && (p = bcm4360_dma_rx(di))) {
		got[n++] = whole(p) ? p->id : BAD;
		osl_pktfree(NULL, p, false);
	}
	if (refill)
		bcm4360_dma_rxfill(di);
	return n;
}

/* the frames taken now are exactly `want` (NONE: no frame) */
static void expect_rx(const char *name, const char *what, int want, bool refill)
{
	int got[2 * NRXD];
	unsigned int n = take(got, ARRAY_SIZE(got), refill), i;
	bool ok = want == NONE ? n == 0 : n == 1 && got[0] == want;

	expect(name, what, ok);
	if (!ok) {
		printf("     returned:");
		for (i = 0; i < n; i++)
			if (got[i] == BAD)
				printf(" (not a frame)");
			else
				printf(" %d", got[i]);
		printf("%s\n", n ? "" : " nothing");
	}
}

static void setup(u32 nrxpost)
{
	/* the BCM4360: on PCIe Gen2 */
	static const struct bcm4360_dma_bus bus = {
		.bustype = 1, .buscoreid = 0x83c, .chip = 0x4360,
	};

	memset(rxregs, 0, sizeof(rxregs));
	di = bcm4360_dma_attach(NULL, "test", &bus, NULL, rxregs, 0, NRXD, BUFSIZE, 0,
				nrxpost, RXOFFSET, NULL);
	if (!di) {
		printf("FAIL: attach\n");
		exit(1);
	}
	bcm4360_dma_rxinit(di);
	bcm4360_dma_rxfill(di);
}

static void teardown(const char *name)
{
	bcm4360_dma_rxreset(di);
	bcm4360_dma_rxreclaim(di);
	bcm4360_dma_detach(di);
	di = NULL;
	expect(name, "every buffer freed and unmapped",
	       !live_pkts && !live_maps && !live_allocs && !ring);
}

/* frames the card has finished when the driver looks */
static void test_complete(void)
{
	const char *name = "complete frames";

	setup(NRXPOST);
	card_frame(1, ONE);
	expect_rx(name, "one buffer, returned intact", 1, true);
	card_frame(2, TWO);
	card_frame(3, ONE);
	expect_rx(name, "two buffers, dropped whole; the next frame intact", 3, true);
	teardown(name);
}

/*
 * A frame of which the card has completed `done` buffers when the driver
 * looks. The rest, and the next frame, follow.
 */
static void test_late(const char *name, unsigned int len, unsigned int done)
{
	setup(NRXPOST);
	card_write(10, len, buffers(len));
	card_complete(done);
	expect_rx(name, "nothing yet", NONE, true);
	card_complete_all();
	card_frame(11, ONE);
	expect_rx(name, "no buffer of it returned; the next frame intact", 11, true);
	card_frame(12, ONE);
	expect_rx(name, "the frame after that intact", 12, true);
	teardown(name);
}

/*
 * A corrupt length in the receive header, of more buffers than the ring
 * has: at most a ring's worth of the buffers after it may be dropped.
 */
static void test_corrupt(void)
{
	const char *name = "corrupt length";
	unsigned int i, n, lost = 0;
	int got[2 * NRXD];
	bool ok = true;

	setup(NRXPOST);
	card_write(20, CORRUPT, 1);
	card_complete_all();
	expect_rx(name, "nothing", NONE, true);
	for (i = 0; i < 3 * NRXD; i++) {
		card_frame(21 + (int)i, ONE);
		n = take(got, ARRAY_SIZE(got), true);
		if (!n && lost == i)
			lost++;
		else if (n != 1 || got[0] != 21 + (int)i)
			ok = false;
	}
	printf("     %u frames dropped after it\n", lost);
	expect(name, "at most a ring's worth dropped, then every frame intact",
	       ok && lost <= NRXD);
	teardown(name);
}

/*
 * A reset of the ring while buffers of a frame are still to be dropped:
 * after it the next buffer is a frame's first again. The driver resets with
 * rxreset and rxreclaim (down), rxinit and rxfill (up). rxreclaim and
 * rxinit are also checked on their own, with a ring that ran out of posted
 * buffers in the middle of a frame (so that neither leaves buffers behind).
 */
static void test_reset(void)
{
	const char *name;

	name = "reset in the middle of a frame";
	setup(NRXPOST);
	card_write(30, TWO, 2);
	card_complete(1);
	expect_rx(name, "nothing yet", NONE, true);
	bcm4360_dma_rxreset(di);
	bcm4360_dma_rxreclaim(di);
	bcm4360_dma_rxinit(di);
	bcm4360_dma_rxfill(di);
	card_frame(31, ONE);
	expect_rx(name, "the first frame after it intact", 31, true);
	teardown(name);

	name = "rxreclaim in the middle of a frame";
	setup(1);
	card_write(32, TWO, 1);
	card_complete_all();
	expect_rx(name, "nothing yet", NONE, false);
	bcm4360_dma_rxreclaim(di);
	bcm4360_dma_rxfill(di);
	card_frame(33, ONE);
	expect_rx(name, "the first frame after it intact", 33, true);
	teardown(name);

	name = "rxinit in the middle of a frame";
	setup(1);
	card_write(34, TWO, 1);
	card_complete_all();
	expect_rx(name, "nothing yet", NONE, false);
	bcm4360_dma_rxinit(di);
	bcm4360_dma_rxfill(di);
	card_frame(35, ONE);
	expect_rx(name, "the first frame after it intact", 35, true);
	teardown(name);
}

int main(void)
{
	test_complete();
	test_late("two buffers, the second late", TWO, 1);
	test_late("three buffers, two late", THREE, 1);
	test_late("three buffers, the third late", THREE, 2);
	test_corrupt();
	test_reset();
	printf("dma: %u checks, %u failures\n", checks, failures);
	return failures ? 1 : 0;
}
