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
 * test_id=1..96      : run only that test; module init returns -EAGAIN at the end so the
 *                      module is auto-unloaded and the initramfs can insmod the next id.
 *                      This lets the initramfs keep a per-test scoreboard on durable
 *                      block storage before every insmod.
 *                      (set K: 1..24 original, 25..52 HVC probes/sweeps, 53..68 assign
 *                       negative, 69..80 extra HVC probes, 81..89 unused, 90..105 assign
 *                       positive/edge probes.)
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/string.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <asm/memory.h>
#include <asm/barrier.h>

#define EL2T(fmt, ...) pr_emerg("EL2TEST: " fmt "\n", ##__VA_ARGS__)

static int test_id;
module_param(test_id, int, 0444);
MODULE_PARM_DESC(test_id, "run only this test id 1..96 (0 = run all)");

/* ---- framebuffer state panel ---------------------------------------------------- */
static unsigned long long fb_pa = 0xd5100000ULL;
module_param(fb_pa, ullong, 0444);
static unsigned long long fb_size = 0x1900000ULL;	/* 25 MiB reserved region */
module_param(fb_size, ullong, 0444);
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

/* Keep the diagnostic panel below the fbcon text area (screen is 3200x2000). */
#define FB_Y_OFF 1200

static u32 __iomem *fb_base;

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
		u32 __iomem *line = fb_base + (size_t)yy * (fb_stride / 4) + x;
		for (xx = 0; xx < w; xx++)
			writel_relaxed(color, line + xx);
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
		fb_fill(i * 400, FB_Y_OFF + 0, 400, 8, bars[i]);

	switch (phase) {
	case PH_INIT: phase_col = C_CYAN; break;
	case PH_PRE:  phase_col = C_YELLOW; break;
	case PH_OK:   phase_col = C_GREEN; break;
	case PH_BAD:  phase_col = C_RED; break;
	case PH_DONE: phase_col = C_BLUE; break;
	}
	fb_fill(0, FB_Y_OFF + 8, (int)fb_w, 8, phase_col);

	for (i = 0; i < 8; i++)
		fb_fill(i * 128, FB_Y_OFF + 16, 128, 64,
			(id & (1 << i)) ? C_WHITE : C_BLACK);
	wmb();
	dsb(sy);
}

static void state_init(void)
{
	if (!fb_pa) {
		EL2T("fb panel disabled (fb_pa=%#llx)", fb_pa);
		fb_base = NULL;
		return;
	}
	/*
	 * The framebuffer reserved-memory node is no-map, so __va(pa) faults
	 * (no linear-map PTE).  Map it explicitly write-combining instead;
	 * simpledrm uses the same Normal-NC attributes for its own mapping.
	 */
	fb_base = ioremap_wc((phys_addr_t)fb_pa, (size_t)fb_size);
	if (!fb_base) {
		EL2T("fb ioremap_wc failed (fb_pa=%#llx size=%#llx)",
		     fb_pa, fb_size);
		return;
	}
	EL2T("fb panel mapped via ioremap_wc (fb_pa=%#llx size=%#llx)",
	     fb_pa, fb_size);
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
DEF_HVC(0x6001)
DEF_HVC(0x6002)
DEF_HVC(0x6003)
DEF_HVC(0x6004)
DEF_HVC(0x6005)
DEF_HVC(0x6006)
DEF_HVC(0x6007)
DEF_HVC(0x6008)
DEF_HVC(0x6009)
DEF_HVC(0x600a)
DEF_HVC(0x600b)
DEF_HVC(0x600c)
DEF_HVC(0x600d)
DEF_HVC(0x600e)
DEF_HVC(0x600f)
DEF_HVC(0x6010)
DEF_HVC(0x6011)
DEF_HVC(0x6012)
DEF_HVC(0x6013)
DEF_HVC(0x6014)
DEF_HVC(0x6015)
DEF_HVC(0x6016)
DEF_HVC(0x6017)
DEF_HVC(0x6018)
DEF_HVC(0x6019)
DEF_HVC(0x601a)
DEF_HVC(0x601b)
DEF_HVC(0x601c)
DEF_HVC(0x601d)
DEF_HVC(0x601e)
DEF_HVC(0x601f)
DEF_HVC(0x6020)
DEF_HVC(0x6021)
DEF_HVC(0x6022)
DEF_HVC(0x6023)
DEF_HVC(0x6024)
DEF_HVC(0x6025)
DEF_HVC(0x6026)
DEF_HVC(0x6027)
DEF_HVC(0x6028)
DEF_HVC(0x6029)
DEF_HVC(0x602a)
DEF_HVC(0x602b)
DEF_HVC(0x602c)
DEF_HVC(0x602d)
DEF_HVC(0x602e)
DEF_HVC(0x602f)
DEF_HVC(0x6030)
DEF_HVC(0x6031)
DEF_HVC(0x6032)
DEF_HVC(0x6033)
DEF_HVC(0x6034)
DEF_HVC(0x6035)
DEF_HVC(0x6036)
DEF_HVC(0x6037)
DEF_HVC(0x6038)
DEF_HVC(0x6039)
DEF_HVC(0x603a)
DEF_HVC(0x603b)
DEF_HVC(0x603c)
DEF_HVC(0x603d)
DEF_HVC(0x603e)
DEF_HVC(0x603f)
DEF_HVC(0x6040)
DEF_HVC(0x6041)
DEF_HVC(0x6042)
DEF_HVC(0x6043)
DEF_HVC(0x6044)
DEF_HVC(0x6045)
DEF_HVC(0x6046)
DEF_HVC(0x6047)
DEF_HVC(0x6048)
DEF_HVC(0x6049)
DEF_HVC(0x604a)
DEF_HVC(0x604b)
DEF_HVC(0x604c)
DEF_HVC(0x604d)
DEF_HVC(0x604e)
DEF_HVC(0x604f)
DEF_HVC(0x6050)
DEF_HVC(0x6051)
DEF_HVC(0x6052)
DEF_HVC(0x6053)
DEF_HVC(0x6054)
DEF_HVC(0x6055)
DEF_HVC(0x6056)
DEF_HVC(0x6057)
DEF_HVC(0x6058)
DEF_HVC(0x6059)
DEF_HVC(0x605a)
DEF_HVC(0x605b)
DEF_HVC(0x605c)
DEF_HVC(0x605d)
DEF_HVC(0x605e)
DEF_HVC(0x605f)
DEF_HVC(0x6060)
DEF_HVC(0x6061)
DEF_HVC(0x6062)
DEF_HVC(0x6063)
DEF_HVC(0x6064)
DEF_HVC(0x6065)
DEF_HVC(0x6066)
DEF_HVC(0x6067)
DEF_HVC(0x6068)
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

/* ---- extra framebuffer helper for sweep progress (id blocks only) ---------------- */
static void fb_progress(int id)
{
	int i;

	if (!fb_base)
		return;
	for (i = 0; i < 8; i++)
		fb_fill(i * 128, FB_Y_OFF + 16, 128, 64,
			(id & (1 << i)) ? C_WHITE : C_BLACK);
	wmb();
	dsb(sy);
}

/* ---- phase 3: targeted HVC handler / channel probes (25..50) --------------------- */
#define HVC_T(id, fn, a0, a1, a2, a3, what) do { \
	TEST_BEGIN(id); \
	fn(&c, (u64)(a0), (u64)(a1), (u64)(a2), (u64)(a3), 0, 0, 0, 0); \
	dump(what, &c); \
	TEST_END(1); \
} while (0)

static void phase3_hvc_targeted(void)
{
	struct xregs c;

	if (test_id && (test_id < 25 || test_id > 50))
		return;

	if (want(25)) {
		TEST_BEGIN(25);
		hvc_0x6037(&c, 0, 0, 0, 0, 0, 0, 0, 0);
		dump("hvc 0x6037 recv zero", &c);
		TEST_END(1);
	}
	if (want(26)) {
		TEST_BEGIN(26);
		hvc_0x6036(&c, 0, 0, 0, 0, 0, 0, 0, 0);
		dump("hvc 0x6036 send zero", &c);
		TEST_END(1);
	}
	if (want(27)) {
		u64 base, cap, n_diff = 0, shown = 0;

		TEST_BEGIN(27);
		hvc_0x6036(&c, 0, 0, 0, 0, 0, 0, 0, 0);
		base = c.x[0];
		EL2T("T27 chan scan base cap=0 x0=%llx x1=%llx", c.x[0], c.x[1]);
		for (cap = 1; cap < 1024; cap++) {
			fb_progress((int)(cap & 0xff));
			hvc_0x6036(&c, cap, 0, 0, 0, 0, 0, 0, 0);
			if (c.x[0] != base || c.x[1] != 0) {
				n_diff++;
				if (shown < 16) {
					EL2T("T27 chan scan cap=%llx x0=%llx x1=%llx x2=%llx",
					     cap, c.x[0], c.x[1], c.x[2]);
					shown++;
				}
			}
		}
		EL2T("T27 chan scan done diff=%llu", n_diff);
		TEST_END(1);
	}
	if (want(28)) { HVC_T(28, hvc_0x6036, 0, 0x1000, 0x100, 0, "hvc 0x6036 cap0 page len"); }
	if (want(29)) { HVC_T(29, hvc_0x6036, 0, 0x1000, 0x100, 1, "hvc 0x6036 cap0 page len flag1"); }
	if (want(30)) { HVC_T(30, hvc_0x6037, 0, 0x1000, 0x100, 0, "hvc 0x6037 cap0 page len"); }
	if (want(31)) { HVC_T(31, hvc_0x603f, 0, 0, 0, 0, "hvc 0x603f trace flags 0,0"); }
	if (want(32)) { HVC_T(32, hvc_0x603f, 1, 1, 0, 0, "hvc 0x603f trace flags 1,1"); }
	if (want(33)) { HVC_T(33, hvc_0x605a, 0, 0, 0, 0, "hvc 0x605a addrspace_lookup zero"); }
	if (want(34)) { HVC_T(34, hvc_0x605b, 0, 0, 0, 0, "hvc 0x605b info_area zero"); }
	if (want(35)) { HVC_T(35, hvc_0x6061, 0, 0, 0, 0, "hvc 0x6061 memextent_donate zero"); }
	if (want(36)) { HVC_T(36, hvc_0x6030, 0, 0, 0, 0, "hvc 0x6030 memextent_modify zero"); }
	if (want(37)) { HVC_T(37, hvc_0x6031, 0, 0, 0, 0, "hvc 0x6031 memextent_configure zero"); }
	if (want(38)) { HVC_T(38, hvc_0x6064, 0, 0, 0, 0, "hvc 0x6064 vcpu_reg_write zero"); }
	if (want(39)) { HVC_T(39, hvc_0x6057, 0, 0, 0, 0, "hvc 0x6057 prng_get_entropy"); }
	if (want(40)) { HVC_T(40, hvc_0x600c, 0, 0, 0, 0, "hvc 0x600c object_activate zero"); }
	if (want(41)) { HVC_T(41, hvc_0x601b, 0, 0, 0, 0, "hvc 0x601b msgqueue_send zero"); }
	if (want(42)) { HVC_T(42, hvc_0x6065, 0, 0, 0, 0, "hvc 0x6065 vcpu_run zero"); }
	if (want(43)) { HVC_T(43, hvc_0x6068, 0, 0, 0, 0, "hvc 0x6068 vcpu_run_check zero"); }
	if (want(44)) { HVC_T(44, hvc_0x6021, 0, 0, 0, 0, "hvc 0x6021 msgqueue_configure zero"); }
	if (want(45)) { HVC_T(45, hvc_0x6012, 0, 0, 0, 0, "hvc 0x6012 doorbell_send zero"); }
	if (want(46)) { HVC_T(46, hvc_0x6003, 0, 0, 0, 0, "hvc 0x6003 create_addrspace zero"); }
	if (want(47)) { HVC_T(47, hvc_0x6004, 0, 0, 0, 0, "hvc 0x6004 create_memextent zero"); }
	if (want(48)) { HVC_T(48, hvc_0x6048, 0, 0, 0, 0, "hvc 0x6048 create_virtio_mmio zero"); }
	if (want(49)) { HVC_T(49, hvc_0x6049, 0, 0, 0, 0, "hvc 0x6049 virtio_mmio_configure zero"); }
	if (want(50)) { HVC_T(50, hvc_0x6067, 0, 0, 0, 0, "hvc 0x6067 vgic_mpidr zero"); }
}

/* ---- phase 4: all-handler HVC sweep (51) + all-id SMC sweep (52) ------------------ */
struct hvc_ent {
	unsigned int idx;
	void (*fn)(struct xregs *, u64, u64, u64, u64, u64, u64, u64, u64);
};
#define HE(i) { 0x##i, hvc_0x##i }

static const struct hvc_ent hvc_sweep_tab[] = {
	HE(6000), HE(6001), HE(6002), HE(6003), HE(6004), HE(6005), HE(6006), HE(6007), HE(6009), HE(600a),
	HE(600b), HE(600c), HE(600d), HE(600e), HE(600f), HE(6010), HE(6011), HE(6012), HE(6013), HE(6014),
	HE(6015), HE(6017), HE(6018), HE(6019), HE(601a), HE(601b), HE(601c), HE(601d), HE(601f), HE(6020),
	HE(6021), HE(6022), HE(6023), HE(6024), HE(6025), HE(6026), HE(6027), HE(6028), HE(6029), HE(602a),
	HE(602b), HE(602c), HE(602d), HE(602e), HE(602f), HE(6030), HE(6031), HE(6032), HE(6034), HE(6036),
	HE(6037), HE(6038), HE(6039), HE(603a), HE(603b), HE(603c), HE(603d), HE(603e), HE(603f), HE(6040),
	HE(6041), HE(6042), HE(6043), HE(6044), HE(6045), HE(6046), HE(6047), HE(6048), HE(6049), HE(604a),
	HE(604b), HE(604c), HE(604d), HE(604e), HE(604f), HE(6050), HE(6051), HE(6052), HE(6053), HE(6054),
	HE(6055), HE(6056), HE(6057), HE(6058), HE(6059), HE(605a), HE(605b), HE(605c), HE(605d), HE(6060),
	HE(6061), HE(6062), HE(6063), HE(6064), HE(6065), HE(6066), HE(6067), HE(6068),
};

static const u64 smc_sweep_ids[] = {
	0x02000403, 0x02000601, 0x32000105, 0x32000106, 0x02000c1f, 0x02000c17,
	0x02000c0f, 0x02000c19, 0x02000a02, 0x02001504, 0x0200090b, 0x02000c26,
	0x02001507, 0x02001506, 0x02000c18, 0x02000c08, 0x02002201, 0x02000c16,
	0x02000c1a, 0x02000c1e, 0x02000c1c, 0x02000c1d, 0x02001901, 0x02001902,
	0x02001904, 0x02001906, 0x02001907, 0x02001903, 0x02001909, 0x02001905,
	0x02000201, 0x02000205, 0x02000202, 0x02000206, 0x02000207, 0x02000208,
	0x0200010a, 0x0200021c, 0x02001801, 0x02001802, 0x02001803, 0x02001805,
	0x02001806, 0x02001807, 0x02001808, 0x02001809,
};

static void phase4_sweeps(void)
{
	struct xregs c;
	unsigned int i;

	if (test_id && (test_id < 51 || test_id > 52))
		return;

	if (want(51)) {
		TEST_BEGIN(51);
		for (i = 0; i < ARRAY_SIZE(hvc_sweep_tab); i++) {
			fb_progress(0x80 | (hvc_sweep_tab[i].idx & 0x7f));
			hvc_sweep_tab[i].fn(&c, 0, 0, 0, 0, 0, 0, 0, 0);
			EL2T("T51 hvc 0x%02x -> x0=%llx x1=%llx x2=%llx x3=%llx",
			     hvc_sweep_tab[i].idx, c.x[0], c.x[1], c.x[2], c.x[3]);
		}
		dump("hvc zero sweep done", &c);
		TEST_END(1);
	}

	if (want(52)) {
		TEST_BEGIN(52);
		for (i = 0; i < ARRAY_SIZE(smc_sweep_ids); i++) {
			fb_progress(0x80 | (i & 0x7f));
			do_smc(&c, smc_sweep_ids[i], 0, 0, 0, 0, 0, 0, 0);
			EL2T("T52 smc 0x%08llx -> x0=%llx x1=%llx x2=%llx x3=%llx",
			     (unsigned long long)smc_sweep_ids[i], c.x[0], c.x[1], c.x[2], c.x[3]);
		}
		dump("smc zero sweep done", &c);
		TEST_END(1);
	}
}

/* ---- phase 5: qhee_hyp_assign negative / prevalidation edge cases (53..68) ------- */
struct assign_fx {
	struct page *pg_sg, *pg_src, *pg_dst, *pg_mem;
	u8 *sg, *src, *dst;
	u64 sgpa, srcpa, dstpa, mempa;
};

static int assign_setup(struct assign_fx *f)
{
	memset(f, 0, sizeof(*f));
	f->pg_sg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_src = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_dst = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_mem = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!f->pg_sg || !f->pg_src || !f->pg_dst || !f->pg_mem)
		return -ENOMEM;
	f->sg = page_address(f->pg_sg);
	f->src = page_address(f->pg_src);
	f->dst = page_address(f->pg_dst);
	f->sgpa = virt_to_phys(f->sg);
	f->srcpa = virt_to_phys(f->src);
	f->dstpa = virt_to_phys(f->dst);
	f->mempa = virt_to_phys(page_address(f->pg_mem));
	return 0;
}

static void assign_default(struct assign_fx *f)
{
	memset(f->sg, 0, PAGE_SIZE);
	memset(f->src, 0, PAGE_SIZE);
	memset(f->dst, 0, PAGE_SIZE);
	*(u64 *)(f->sg + 0) = f->mempa;
	*(u64 *)(f->sg + 8) = 0x1000;
	*(u32 *)(f->src + 0) = 3;
	*(u32 *)(f->dst + 0) = 0x2d;
	*(u32 *)(f->dst + 4) = 7;
}

static void assign_call(struct xregs *c, u64 sg_pa, u64 sg_len, u64 src_pa,
			u64 src_len, u64 dst_pa, u64 dst_len)
{
	do_smc(c, 0x02000c16, sg_pa, sg_len, src_pa, src_len, dst_pa, dst_len, 0);
}

static void phase5_assign_negative(void)
{
	struct xregs c;
	struct assign_fx f;

	if (test_id && (test_id < 53 || test_id > 68))
		return;

	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}

	if (want(53)) {
		assign_default(&f);
		TEST_BEGIN(53);
		assign_call(&c, f.sgpa + 8, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign sg_pa+8", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(54)) {
		assign_default(&f);
		TEST_BEGIN(54);
		assign_call(&c, f.sgpa + 4, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign sg_pa+4", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(55)) {
		assign_default(&f);
		TEST_BEGIN(55);
		assign_call(&c, f.sgpa, 16, f.srcpa + 2, 4, f.dstpa, 24);
		dump("assign src_pa+2", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(56)) {
		assign_default(&f);
		TEST_BEGIN(56);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa + 8, 24);
		dump("assign dst_pa+8", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(57)) {
		assign_default(&f);
		TEST_BEGIN(57);
		assign_call(&c, f.sgpa, 16, f.srcpa, 0, f.dstpa, 24);
		dump("assign src_len=0", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(58)) {
		assign_default(&f);
		TEST_BEGIN(58);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 0);
		dump("assign dst_len=0", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(59)) {
		assign_default(&f);
		*(u32 *)(f.src + 0) = 0x2d;
		*(u32 *)(f.dst + 0) = 0x3d;
		TEST_BEGIN(59);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=2d dst=3d", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(60)) {
		assign_default(&f);
		*(u32 *)(f.src + 0) = 3;
		*(u32 *)(f.src + 4) = 0x2d;
		*(u32 *)(f.dst + 0) = 0x31;
		TEST_BEGIN(60);
		assign_call(&c, f.sgpa, 16, f.srcpa, 8, f.dstpa, 24);
		dump("assign src=3,2d dst=31", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(61)) {
		assign_default(&f);
		*(u32 *)(f.src + 0) = 0x2d;
		*(u32 *)(f.dst + 0) = 3;
		*(u32 *)(f.dst + 24) = 0x31;
		TEST_BEGIN(61);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 48);
		dump("assign src=2d dst=3,31", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(62)) {
		assign_default(&f);
		TEST_BEGIN(62);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 25);
		dump("assign dst_len=25", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(63)) {
		assign_default(&f);
		TEST_BEGIN(63);
		assign_call(&c, f.sgpa, 17, f.srcpa, 4, f.dstpa, 24);
		dump("assign sg_len=17", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(64)) {
		assign_default(&f);
		TEST_BEGIN(64);
		assign_call(&c, f.sgpa, 0x210, f.srcpa, 4, f.dstpa, 24);
		dump("assign sg_len=0x210", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(65)) {
		assign_default(&f);
		*(u64 *)(f.sg + 0) = f.mempa + 0x80;
		TEST_BEGIN(65);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign sg addr+0x80", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(66)) {
		assign_default(&f);
		*(u64 *)(f.sg + 8) = 0x1001;
		TEST_BEGIN(66);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign sg size=1001", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(67)) {
		assign_default(&f);
		*(u32 *)(f.src + 0) = 0x3e;
		*(u32 *)(f.dst + 0) = 3;
		TEST_BEGIN(67);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=3e dst=3", &c);
		TEST_END(c.x[0] != 0);
	}
	if (want(68)) {
		assign_default(&f);
		*(u32 *)(f.src + 0) = 0x40;
		*(u32 *)(f.dst + 0) = 3;
		TEST_BEGIN(68);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=40 dst=3", &c);
		TEST_END(c.x[0] != 0);
	}
	/* pages deliberately not freed: a successful/partial assign may change ownership */
}

/* ---- phase 6: extra HVC handler targeted probes (69..80) ------------------------- */
static void phase6_hvc_extra(void)
{
	struct xregs c;

	if (test_id && (test_id < 69 || test_id > 80))
		return;

	if (want(69)) { HVC_T(69, hvc_0x6001, 0, 0, 0, 0, "hvc 0x6001 create_partition zero"); }
	if (want(70)) { HVC_T(70, hvc_0x6002, 0, 0, 0, 0, "hvc 0x6002 create_cspace zero"); }
	if (want(71)) { HVC_T(71, hvc_0x6007, 0, 0, 0, 0, "hvc 0x6007 create_msgqueue zero"); }
	if (want(72)) { HVC_T(72, hvc_0x600a, 0, 0, 0, 0, "hvc 0x600a create_vic zero"); }
	if (want(73)) { HVC_T(73, hvc_0x600b, 0, 0, 0, 0, "hvc 0x600b create_vpm_group zero"); }
	if (want(74)) { HVC_T(74, hvc_0x6010, 0, 0, 0, 0, "hvc 0x6010 doorbell_bind_virq zero"); }
	if (want(75)) { HVC_T(75, hvc_0x6017, 0, 0, 0, 0, "hvc 0x6017 msgq_bind_send_virq zero"); }
	if (want(76)) { HVC_T(76, hvc_0x6023, 0, 0, 0, 0, "hvc 0x6023 cspace_copy_cap zero"); }
	if (want(77)) { HVC_T(77, hvc_0x6026, 0, 0, 0, 0, "hvc 0x6026 hwirq_bind_virq zero"); }
	if (want(78)) { HVC_T(78, hvc_0x6028, 0, 0, 0, 0, "hvc 0x6028 vic_configure zero"); }
	if (want(79)) { HVC_T(79, hvc_0x602b, 0, 0, 0, 0, "hvc 0x602b addrspace_map zero"); }
	if (want(80)) { HVC_T(80, hvc_0x6062, 0, 0, 0, 0, "hvc 0x6062 addrspace_attach_vdevice zero"); }
}

/* ---- phase 7: qhee_hyp_assign positive / boundary probes (81..96) ---------------- */
static void assign_test_begin(int id, struct assign_fx *f, struct xregs *c,
			      const char *what, u64 sg_pa, u64 sg_len,
			      u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len)
{
	(void)f;
	TEST_BEGIN(id);
	assign_call(c, sg_pa, sg_len, src_pa, src_len, dst_pa, dst_len);
	dump(what, c);
	TEST_END(1);
}

static void phase7_assign_positive(void)
{
	struct xregs c;
	struct assign_fx f;
	int i;

	if (test_id && (test_id < 81 || test_id > 96))
		return;

	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}

	if (want(81)) {
		assign_default(&f);
		assign_test_begin(81, &f, &c, "assign valid dst=2d", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(82)) {
		assign_default(&f);
		*(u32 *)(f.dst + 0) = 0x31;
		assign_test_begin(82, &f, &c, "assign valid dst=31", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(83)) {
		assign_default(&f);
		*(u32 *)(f.dst + 0) = 0x3a;
		assign_test_begin(83, &f, &c, "assign valid dst=3a", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(84)) {
		assign_default(&f);
		*(u32 *)(f.dst + 0) = 0x3d;
		assign_test_begin(84, &f, &c, "assign valid dst=3d", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(85)) {
		assign_default(&f);
		*(u64 *)(f.sg + 8) = 0x8000000000001000ULL;
		assign_test_begin(85, &f, &c, "assign sg size bit63", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(86)) {
		assign_default(&f);
		*(u64 *)(f.sg + 0) = 0xfffffffffffff000ULL;
		*(u64 *)(f.sg + 8) = 0x2000;
		assign_test_begin(86, &f, &c, "assign sg addr wrap", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(87)) {
		assign_default(&f);
		assign_test_begin(87, &f, &c, "assign sg_len=0", f.sgpa, 0, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(88)) {
		assign_default(&f);
		*(u64 *)(f.sg + 8) = 0;
		assign_test_begin(88, &f, &c, "assign sg size=0", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(89)) {
		assign_default(&f);
		for (i = 0; i < 32; i++) {
			*(u64 *)(f.sg + i * 16 + 0) = f.mempa;
			*(u64 *)(f.sg + i * 16 + 8) = 0x1000;
		}
		assign_test_begin(89, &f, &c, "assign 32 sg entries", f.sgpa, 0x200, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(90)) {
		assign_default(&f);
		for (i = 0; i < 33; i++) {
			*(u64 *)(f.sg + i * 16 + 0) = f.mempa;
			*(u64 *)(f.sg + i * 16 + 8) = 0x1000;
		}
		assign_test_begin(90, &f, &c, "assign 33 sg entries", f.sgpa, 0x210, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(91)) {
		assign_default(&f);
		for (i = 0; i < 16; i++)
			*(u32 *)(f.dst + i * 24) = 0x2d;
		assign_test_begin(91, &f, &c, "assign dst_len=0x180", f.sgpa, 16, f.srcpa, 4, f.dstpa, 0x180);
	}
	if (want(92)) {
		assign_default(&f);
		for (i = 1; i < 1024; i++)
			*(u32 *)(f.src + i * 4) = 0;
		assign_test_begin(92, &f, &c, "assign src_len=0x1000", f.sgpa, 16, f.srcpa, 0x1000, f.dstpa, 24);
	}
	if (want(93)) {
		assign_default(&f);
		*(u32 *)(f.dst + 4) = 0xffffffff;
		*(u64 *)(f.dst + 8) = 0xdeadbeefcafebabeULL;
		*(u64 *)(f.dst + 16) = 0x1122334455667788ULL;
		assign_test_begin(93, &f, &c, "assign dst perm/ctx odd", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(94)) {
		assign_default(&f);
		*(u64 *)(f.sg + 8) = 0x10001000ULL;
		assign_test_begin(94, &f, &c, "assign sg size=10001000", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(95)) {
		assign_default(&f);
		*(u64 *)(f.sg + 16) = f.mempa;
		*(u64 *)(f.sg + 24) = 0x1000;
		assign_test_begin(95, &f, &c, "assign 2 sg entries", f.sgpa, 32, f.srcpa, 4, f.dstpa, 24);
	}
	if (want(96)) {
		assign_default(&f);
		*(u64 *)(f.sg + 0) = 0x8000000000000000ULL;
		assign_test_begin(96, &f, &c, "assign sg addr bit63", f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	if (test_id == 0) {
		phase1_smoke();
		phase2_assign_negative();
		phase3_hvc_targeted();
		phase4_sweeps();
		phase5_assign_negative();
		phase6_hvc_extra();
		phase7_assign_positive();
		state_paint(PH_DONE, 0xff);
		EL2T("module load end (test_id=0)");
		return 0;
	}
	if (test_id <= 13) {
		phase1_smoke();
	} else if (test_id <= 24) {
		phase2_assign_negative();
	} else {
		phase3_hvc_targeted();
		phase4_sweeps();
		phase5_assign_negative();
		phase6_hvc_extra();
		phase7_assign_positive();
	}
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
