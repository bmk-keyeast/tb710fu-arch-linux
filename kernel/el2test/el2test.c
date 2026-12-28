// SPDX-License-Identifier: GPL-2.0
/*
 * el2test - EL1 -> EL2 interface probe + framebuffer state panel for tb710fu
 *           (Gunyah/QHEE hypvm.mbn static analysis follow-up)
 *
 * Framebuffer state panel (physical 0xd5100000, 3200x2000 a8r8g8b8, linear map):
 *   rows   0.. 7 : 8 sanity colour bars (R G B Y C M W K)
 *   rows   8..15 : phase band
 *                    cyan    = init / module start
 *                    yellow  = PRE  (about to execute an HVC/SMC - if the CPU hangs here,
 *                                   the screen keeps yellow + the test ID below)
 *                    green   = returned, result as expected
 *                    red     = returned, UNEXPECTED result (look at ramoops log)
 *                    blue    = done
 *   rows  16..79 : 8 blocks 128x64, bit0 (LSB) at the left; white=1, black=0
 *                  -> binary test ID (see the table in README.md)
 *
 * The module paints BEFORE every HVC/SMC and again after it returns, so an EL2 assert
 * (wfe hang, no panic/reboot) leaves the last phase + test ID frozen on the display.
 * All results are also printed via pr_emerg "EL2TEST:" (-> tty0 + ramoops console).
 *
 * test_id=0 (default): run all tests in one module load (original behaviour).
 * test_id=1..24      : run only that test; module init returns -EAGAIN at the end so the
 *                      module is auto-unloaded and the initramfs can insmod the next id.
 *                      This lets the initramfs keep a per-test scoreboard on durable
 *                      block storage before every insmod.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <asm/memory.h>
#include <asm/barrier.h>

#define EL2T(fmt, ...) pr_emerg("EL2TEST: " fmt "\n", ##__VA_ARGS__)

static int test_id;
module_param(test_id, int, 0444);
MODULE_PARM_DESC(test_id, "run only this test id 1..24 (0 = run all)");

/* ---- framebuffer state panel ---------------------------------------------------- */
static unsigned long long fb_pa = 0xd5100000ULL;
module_param(fb_pa, ullong, 0444);
static unsigned int fb_w = 3200;
module_param(fb_w, uint, 0444);
static unsigned int fb_h = 2000;
module_param(fb_h, uint, 0444);
static unsigned int fb_stride = 3200 * 4;   /* bytes per row */
module_param(fb_stride, uint, 0444);

/* a8r8g8b8 in memory is B,G,R,A -> little-endian u32 = (A<<24)|(R<<16)|(G<<8)|B */
#define C_WHITE   0xFFFFFFFFu
#define C_BLACK   0xFF000000u
#define C_YELLOW  0xFFFFFF00u
#define C_GREEN   0xFF00FF00u
#define C_RED     0xFFFF0000u
#define C_BLUE    0xFF0000FFu
#define C_CYAN    0xFF00FFFFu
#define C_MAGENTA 0xFFFF00FFu
#define C_ORANGE  0xFF0080FFu
#define C_BAR8 { C_RED, C_GREEN, C_BLUE, C_YELLOW, C_CYAN, C_MAGENTA, C_WHITE, C_BLACK }

enum { PH_INIT = 0, PH_PRE, PH_OK, PH_BAD, PH_DONE };

static u32 *fb_base;

static void fb_fill(int x, int y, int w, int h, u32 color)
{
	int yy, xx;

	if (!fb_base)
		return;
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > (int)fb_w) w = (int)fb_w - x;
	if (y + h > (int)fb_h) h = (int)fb_h - y;
	for (yy = y; yy < y + h; yy++) {
		u32 *line = fb_base + (size_t)yy * (fb_stride / 4) + x;
		for (xx = 0; xx < w; xx++)
			line[xx] = color;
	}
}

/* paint top bars + phase band + binary test ID blocks */
static void state_paint(int phase, int id)
{
	static const u32 bars[8] = C_BAR8;
	u32 phase_col = C_CYAN;
	int i;

	if (!fb_base) return;

	for (i = 0; i < 8; i++)
		fb_fill(i * 400, 0, 400, 8, bars[i]);

	switch (phase) {
	case PH_INIT: phase_col = C_CYAN; break;
	case PH_PRE:  phase_col = C_YELLOW; break;
	case PH_OK:   phase_col = C_GREEN; break;
	case PH_BAD:  phase_col = C_RED; break;
	case PH_DONE: phase_col = C_BLUE; break;
	}
	fb_fill(0, 8, (int)fb_w, 8, phase_col);

	for (i = 0; i < 8; i++)
		fb_fill(i * 128, 16, 128, 64,
			(id & (1 << i)) ? C_WHITE : C_BLACK);
}

static void state_init(void)
{
	phys_addr_t pa = (phys_addr_t)fb_pa;

	if (!fb_pa || !pfn_valid(pa >> PAGE_SHIFT)) {
		EL2T("fb panel disabled (fb_pa=%#llx)", fb_pa);
		fb_base = NULL;
		return;
	}
	fb_base = (u32 *)__va(pa);
	state_paint(PH_INIT, 0);
}

/* ---- HVC / SMC helpers ---------------------------------------------------------- */
struct xregs { u64 x[8]; };

#define DEF_HVC(imm)                                                          \
static noinline void hvc_##imm(struct xregs *c, u64 a0, u64 a1, u64 a2,       \
                               u64 a3, u64 a4, u64 a5, u64 a6, u64 a7)        \
{                                                                             \
	register u64 x0 asm("x0") = a0; register u64 x1 asm("x1") = a1;       \
	register u64 x2 asm("x2") = a2; register u64 x3 asm("x3") = a3;       \
	register u64 x4 asm("x4") = a4; register u64 x5 asm("x5") = a5;       \
	register u64 x6 asm("x6") = a6; register u64 x7 asm("x7") = a7;       \
	asm volatile("hvc #" #imm "\n"                                        \
		: "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),                    \
		  "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)                     \
		:                                                            \
		: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",      \
		  "x16", "x17", "memory");                                   \
	c->x[0] = x0; c->x[1] = x1; c->x[2] = x2; c->x[3] = x3;              \
	c->x[4] = x4; c->x[5] = x5; c->x[6] = x6; c->x[7] = x7;              \
}

DEF_HVC(0x6000)
DEF_HVC(0x6008)
DEF_HVC(0x6016)
DEF_HVC(0x601e)
DEF_HVC(0x6033)
DEF_HVC(0x6035)
DEF_HVC(0x605e)
DEF_HVC(0x605f)
DEF_HVC(0x6069)

static noinline void do_smc(struct xregs *c, u64 fid, u64 a1, u64 a2, u64 a3,
                            u64 a4, u64 a5, u64 a6, u64 a7)
{
	register u64 x0 asm("x0") = fid; register u64 x1 asm("x1") = a1;
	register u64 x2 asm("x2") = a2;  register u64 x3 asm("x3") = a3;
	register u64 x4 asm("x4") = a4;  register u64 x5 asm("x5") = a5;
	register u64 x6 asm("x6") = a6;  register u64 x7 asm("x7") = a7;

	asm volatile("smc #0\n"
		: "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
		  "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
		:
		: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
		  "x16", "x17", "memory");
	c->x[0] = x0; c->x[1] = x1; c->x[2] = x2; c->x[3] = x3;
	c->x[4] = x4; c->x[5] = x5; c->x[6] = x6; c->x[7] = x7;
}

/* ---- test sequencing ------------------------------------------------------------ */
static int g_id;

static bool want(int id)
{
	return test_id == 0 || test_id == id;
}

static void dump(const char *what, struct xregs *c)
{
	EL2T("T%02d %s -> x0=%llx x1=%llx x2=%llx x3=%llx", g_id, what,
	     (unsigned long long)c->x[0], (unsigned long long)c->x[1],
	     (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
}

/* mark PRE (yellow) with test id, log PRE + dsb so the marker reaches DRAM,
 * then run; TEST_END paints OK(green)/BAD(red) based on expect() */
#define TEST_BEGIN(id) do { g_id = (id); state_paint(PH_PRE, g_id); \
	EL2T("T%02d PRE", g_id); dsb(sy); } while (0)
#define TEST_END(ok)   do { state_paint((ok) ? PH_OK : PH_BAD, g_id); \
                            EL2T("T%02d %s", g_id, (ok) ? "PASS" : "UNEXPECTED"); \
                            dsb(sy); } while (0)

static void phase1_smoke(void)
{
	struct xregs c;

	if (test_id == 0) EL2T("--- phase1 HVC smoke ---");

	if (want(1)) {
		TEST_BEGIN(1);
		hvc_0x6000(&c, 0, 0, 0, 0, 0, 0, 0, 0);
		dump("hvc 0x6000 identify", &c);
		/* API version 1 in low 14 bits, bit15 = 64-bit */
		TEST_END((c.x[0] & 0x3fff) == 1 && (c.x[0] & 0x8000));
	}
	if (want(2)) { TEST_BEGIN(2); hvc_0x6008(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x6008 unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(3)) { TEST_BEGIN(3); hvc_0x6016(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x6016 unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(4)) { TEST_BEGIN(4); hvc_0x601e(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x601e unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(5)) { TEST_BEGIN(5); hvc_0x6033(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x6033 unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(6)) { TEST_BEGIN(6); hvc_0x6035(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x6035 unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(7)) { TEST_BEGIN(7); hvc_0x605e(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x605e unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(8)) { TEST_BEGIN(8); hvc_0x605f(&c, 0,0,0,0,0,0,0,0); dump("hvc 0x605f unimpl", &c); TEST_END(c.x[0] == ~0ULL); }
	if (want(9)) {
		TEST_BEGIN(9);
		hvc_0x6069(&c, 0,0,0,0,0,0,0,0);
		dump("hvc 0x6069 out-of-range", &c);
		TEST_END(c.x[0] == ~0ULL);
	}

	if (test_id == 0) EL2T("--- phase1 SMC smoke ---");

	if (want(10)) {
		TEST_BEGIN(10);
		do_smc(&c, 0x0200ffff, 0,0,0,0,0,0,0);
		dump("smc 0x0200ffff unregistered", &c);
		TEST_END(c.x[0] != 0);           /* any EL2 error code (not OK=0) */
	}
	if (want(11)) {
		TEST_BEGIN(11);
		do_smc(&c, 0x02000403, 0,0,0,0,0,0,0);
		dump("smc 0x02000403", &c);
		TEST_END(1);                     /* informational */
	}
	if (want(12)) {
		TEST_BEGIN(12);
		do_smc(&c, 0x02000601, 0,0,0,0,0,0,0);
		dump("smc 0x02000601", &c);
		TEST_END(1);
	}
	if (want(13)) {
		TEST_BEGIN(13);
		do_smc(&c, 0x02000c16, 0,0,0,0,0,0,0);
		dump("smc 0x02000c16 all-null", &c);
		TEST_END(c.x[0] != 0);
	}
}

/*
 * Phase 2-A: SMC 0x02000c16 (QCOM_SCM_MP_ASSIGN) negative vectors.
 * One zeroed page:
 *   +0x000 mem_to_map[0] = {u64 addr; u64 size}
 *   +0x100 src vmids (u32[])
 *   +0x200 dst perm entry (24 bytes: vmid, perm, ctx, ctx_size, unused)
 * Mapping: handler x0..x5 = SMCCC x1..x6, SMCCC x7 must be 0.
 */
static void assign_neg_call(struct xregs *c, u64 sg_pa, u64 sg_len,
                            u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len,
                            u64 x7)
{
	do_smc(c, 0x02000c16, sg_pa, sg_len, src_pa, src_len, dst_pa, dst_len, x7);
}

static void phase2_assign_negative(void)
{
	struct page *pg;
	u8 *va;
	u64 pa, sg, src, dst;
	struct xregs c;

	if (test_id && (test_id < 14 || test_id > 24))
		return;

	pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pg) { EL2T("alloc_page failed"); return; }
	va = page_address(pg);
	pa = virt_to_phys(va);
	sg = pa + 0x000; src = pa + 0x100; dst = pa + 0x200;

	*(u64 *)(va + 0x000) = (u64)pa;
	*(u64 *)(va + 0x008) = 0x1000;
	*(u32 *)(va + 0x100) = 3;
	*(u32 *)(va + 0x200) = 3;
	*(u32 *)(va + 0x204) = 7;

	if (test_id == 0) EL2T("--- phase2-A MP_ASSIGN negative ---");

	if (want(14)) { TEST_BEGIN(14); assign_neg_call(&c, 0, 16, src, 4, dst, 24, 0);   dump("assign sg=NULL", &c);         TEST_END(c.x[0] != 0); }
	if (want(15)) { TEST_BEGIN(15); assign_neg_call(&c, sg, 17, src, 4, dst, 24, 0);  dump("assign sg_len=17", &c);       TEST_END(c.x[0] != 0); }
	if (want(16)) { TEST_BEGIN(16); assign_neg_call(&c, sg, 0x210, src, 4, dst, 24, 0); dump("assign sg_len=0x210", &c);  TEST_END(c.x[0] != 0); }

	if (want(17)) {
		*(u64 *)(va + 0x000) = (u64)(pa | 0x80);
		TEST_BEGIN(17); assign_neg_call(&c, sg, 16, src, 4, dst, 24, 0);  dump("assign sg unaligned", &c);    TEST_END(c.x[0] != 0);
		*(u64 *)(va + 0x000) = (u64)pa;
	}

	if (want(18)) {
		*(u64 *)(va + 0x008) = 0x1001;
		TEST_BEGIN(18); assign_neg_call(&c, sg, 16, src, 4, dst, 24, 0);  dump("assign sg_size unaligned", &c); TEST_END(c.x[0] != 0);
		*(u64 *)(va + 0x008) = 0x1000;
	}

	if (want(19)) { TEST_BEGIN(19); assign_neg_call(&c, sg, 16, src, 5, dst, 24, 0);  dump("assign src_len=5", &c);       TEST_END(c.x[0] != 0); }
	if (want(20)) { TEST_BEGIN(20); assign_neg_call(&c, sg, 16, src, 4, dst, 25, 0);  dump("assign dst_len=25", &c);      TEST_END(c.x[0] != 0); }

	if (want(21)) {
		*(u32 *)(va + 0x100) = 0x3e;
		TEST_BEGIN(21); assign_neg_call(&c, sg, 16, src, 4, dst, 24, 0);  dump("assign src vmid=0x3e", &c);   TEST_END(c.x[0] != 0);
	}

	if (want(22)) {
		*(u32 *)(va + 0x100) = 0x2d;
		*(u32 *)(va + 0x200) = 0x31;
		TEST_BEGIN(22); assign_neg_call(&c, sg, 16, src, 4, dst, 24, 0);  dump("assign src=0x2d dst=0x31", &c); TEST_END(c.x[0] != 0);
	}

	if (want(23)) {
		*(u32 *)(va + 0x100) = 3;
		*(u32 *)(va + 0x200) = 3;
		TEST_BEGIN(23); assign_neg_call(&c, sg, 16, src, 4, dst, 24, 0);  dump("assign src=3 dst=3", &c);     TEST_END(c.x[0] != 0);
	}

	if (want(24)) {
		*(u32 *)(va + 0x100) = 3;
		*(u32 *)(va + 0x200) = 3;
		TEST_BEGIN(24); assign_neg_call(&c, sg, 16, src, 4, dst, 24, 1);  dump("assign x7=1", &c);             TEST_END(c.x[0] != 0);
	}

	__free_page(pg);
	if (test_id == 0) EL2T("--- phase2-A done ---");
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 24) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	if (test_id == 0) {
		phase1_smoke();
		phase2_assign_negative();
		state_paint(PH_DONE, 0xff);
		EL2T("module load end (test_id=0)");
		return 0;
	}
	if (test_id <= 13)
		phase1_smoke();
	else
		phase2_assign_negative();
	state_paint(PH_DONE, test_id);
	EL2T("module load end (test_id=%d) rc=-EAGAIN", test_id);
	/* Return an error so the kernel unloads us; initramfs reloads for the next test. */
	return -EAGAIN;
}

static void __exit el2test_exit(void)
{
	state_paint(PH_DONE, 0);
	EL2T("module unload");
}

module_init(el2test_init);
module_exit(el2test_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("tb710fu EL1->EL2 interface probe + fb state panel (Gunyah/QHEE)");
