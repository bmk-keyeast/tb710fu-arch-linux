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
 *                      (set V: QHEE SMC handler probes. T1..4 sanity/0601/HVC;
 *                       T5..24 PIL 0x020002xx periph sweep + mem_area/init_image with
 *                       cpusys/EL2 addresses; T25..38 SHMB 0c1c/0c1d/0c1e; T39..58 1909/
 *                       1907/CameraSS/1901; T59..80 1506 SMMU PV; T81..95 022001 arg0
 *                       sweep + arg1 OOB index; T96 final health/2201/HVC.)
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

/* ============================ set V tests ======================================= */
/*
 * Set V: QHEE SMC handler probes (static audit live verification).
 *
 * ABI (verified in set M..U): do_smc(fid, x1=arginfo, x2..x7=args).
 *   arginfo MUST equal the handler table flags word; its low nibble = arg count n.
 *   n<=4 : handler args = guest x2..x(n+1); out ptr in handler x_n.
 *   n>=5 : handler args 0..2 = guest x2..x4; guest x5 = pointer to (n-3) qword
 *          context array (args 3..n-1), copied by EL2 useraccess; out ptr next.
 *   out[0..2] are returned in guest x1..x3.
 *
 *  T1-T4     sanity: 0403 health, 0601 supported/unsupported, HVC 0x6000 identify
 *  T5-T24    PIL 0x020002xx: periph 0..0x34 sweep (0207), OOR, 0206/0205/021c/0208,
 *            0201 init_image with 0/cpusys/EL2-data/EL2-text as metadata addr,
 *            0202 mem_area with cpusys/EL2-data/EL2-text/pvmfw/0/overflow/fb/second periph,
 *            010a set_state
 *  T25-T38   SHMB: 0c1d delete, 0c1e create cpusys vs EL2/pvmfw, vmid 2d/3f, count 5, perm 0,
 *            0c1c init x3, 0c1d delete handle 1
 *  T39-T45   1909 (buffer ptr/size probes)
 *  T46-T55   CameraSS 1801..1809, 1901, 0601 0200xx
 *  T56-T77   1506 SMMU PV syscall probes (arg0/arg1/arg2/context variants)
 *  T78-T92   022001: arg0 sweep, then arg1 (16-bit OOB index) sweep 1/0x100/0x4000
 *  T93       final: health + 022001 (0,0) + HVC identify
 *  T94-T96   1907 (0,0), (1,1), (0x100,0x100)  [hung EL2 on run1/run2 -> last]
 */
#include <linux/mm.h>
#include <linux/slab.h>

static void v_log(struct xregs *c, const char *tag, u64 x2, u64 x3, u64 x4, u64 x5)
{
	EL2T("T%02d %s a=%llx,%llx,%llx,%llx -> x0=%llx x1=%llx x2=%llx x3=%llx",
	     g_id, tag, x2, x3, x4, x5,
	     (unsigned long long)c->x[0], (unsigned long long)c->x[1],
	     (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
}

static void smc_probe(struct xregs *c, const char *tag, u64 fid, u64 ai,
		      u64 x2, u64 x3, u64 x4, u64 x5)
{
	state_paint(PH_PRE, g_id);
	dsb(sy);
	do_smc(c, fid, ai, x2, x3, x4, x5, 0, 0);
	v_log(c, tag, x2, x3, x4, x5);
}

/* PIL: returns found count; fills out[] with existing peripheral indices */
static int v_pil_scan(int *out, int max)
{
	int n = 0;
	u64 i;

	for (i = 0; i <= 0x34; i++) {
		struct xregs c;

		do_smc(&c, 0x42000207ULL, 0x1ULL, i, 0, 0, 0, 0, 0);
		if (c.x[1]) {
			if (n < max)
				out[n] = (int)i;
			n++;
		}
	}
	return n;
}

static int v_pil_nth(int idx)
{
	int found[0x40];
	int n = v_pil_scan(found, 0x40);

	if (n <= 0 || idx >= n)
		return -1;
	return found[idx];
}

static void phaseV1(void)
{
	struct xregs c;

	if (test_id && (test_id < 1 || test_id > 4))
		return;
	if (want(1)) {
		TEST_BEGIN(1);
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d HEALTH -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(2)) {
		TEST_BEGIN(2);
		smc_probe(&c, "0601 0c16", 0x42000601ULL, 1, 0x02000c16ULL, 0, 0, 0);
		TEST_END(1);
	}
	if (want(3)) {
		TEST_BEGIN(3);
		smc_probe(&c, "0601 ffff", 0x42000601ULL, 1, 0x0200ffffULL, 0, 0, 0);
		TEST_END(1);
	}
	if (want(4)) {
		TEST_BEGIN(4);
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d HVC6000 -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
}

static void phaseV2(void)
{
	struct xregs c;
	int found[0x40];
	int n, p0, p1, i;

	if (test_id && (test_id < 5 || test_id > 24))
		return;
	if (test_id == 0 || (test_id >= 5 && test_id <= 24)) {
		n = v_pil_scan(found, 0x40);
	} else {
		n = 0;
	}
	if (want(5)) {
		TEST_BEGIN(5);
		EL2T("T%02d PILSWEEP n=%d", g_id, n);
		for (i = 0; i < n && i < 8; i++)
			EL2T("T%02d PILIDX %x", g_id, found[i]);
		TEST_END(1);
	}
	if (want(6)) {
		u64 o[5] = { 0x35, 0x36, 0xff, 0x100, 0xffffffffULL };
		int k;

		TEST_BEGIN(6);
		for (k = 0; k < 5; k++) {
			do_smc(&c, 0x42000207ULL, 1, o[k], 0, 0, 0, 0, 0);
			EL2T("T%02d 0207 idx=%llx -> x0=%llx x1=%llx", g_id, o[k],
			     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		}
		TEST_END(1);
	}
	p0 = (n > 0) ? found[0] : -1;
	p1 = (n > 1) ? found[1] : -1;
	if (want(7)) {
		TEST_BEGIN(7);
		smc_probe(&c, "0206 unlock", 0x42000206ULL, 1, (u64)p0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(8)) {
		TEST_BEGIN(8);
		smc_probe(&c, "0205 authreset", 0x42000205ULL, 1, (u64)p0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(9)) {
		TEST_BEGIN(9);
		smc_probe(&c, "021c resume", 0x4200021cULL, 1, (u64)p0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(10)) {
		TEST_BEGIN(10);
		smc_probe(&c, "0208 exists", 0x42000208ULL, 1, (u64)p0, 0, 0, 0);
		smc_probe(&c, "0207 exists", 0x42000207ULL, 1, (u64)p0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(11)) {
		TEST_BEGIN(11);
		smc_probe(&c, "0201 meta0", 0x42000201ULL, 0x82, (u64)p0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(12)) {
		TEST_BEGIN(12);
		smc_probe(&c, "0201 cpusys", 0x42000201ULL, 0x82, (u64)p0, 0x80e00000ULL, 0, 0);
		TEST_END(1);
	}
	if (want(13)) {
		TEST_BEGIN(13);
		smc_probe(&c, "0201 el2data", 0x42000201ULL, 0x82, (u64)p0, 0x80200000ULL, 0, 0);
		TEST_END(1);
	}
	if (want(14)) {
		TEST_BEGIN(14);
		smc_probe(&c, "0201 el2text", 0x42000201ULL, 0x82, (u64)p0, 0x80000000ULL, 0, 0);
		TEST_END(1);
	}
	if (want(15)) {
		TEST_BEGIN(15);
		smc_probe(&c, "0202 cpusys", 0x42000202ULL, 3, (u64)p0, 0x80e00000ULL, 0x1000, 0);
		TEST_END(1);
	}
	if (want(16)) {
		TEST_BEGIN(16);
		smc_probe(&c, "0202 el2data", 0x42000202ULL, 3, (u64)p0, 0x80200000ULL, 0x1000, 0);
		TEST_END(1);
	}
	if (want(17)) {
		TEST_BEGIN(17);
		smc_probe(&c, "0202 el2text", 0x42000202ULL, 3, (u64)p0, 0x80000000ULL, 0x1000, 0);
		TEST_END(1);
	}
	if (want(18)) {
		TEST_BEGIN(18);
		smc_probe(&c, "0202 pvmfw", 0x42000202ULL, 3, (u64)p0, 0x824a0000ULL, 0x1000, 0);
		TEST_END(1);
	}
	if (want(19)) {
		TEST_BEGIN(19);
		smc_probe(&c, "0202 size0", 0x42000202ULL, 3, (u64)p0, 0x80e00000ULL, 0, 0);
		TEST_END(1);
	}
	if (want(20)) {
		TEST_BEGIN(20);
		smc_probe(&c, "0202 ovf", 0x42000202ULL, 3, (u64)p0, 0xfffffffffffff000ULL, 0x2000, 0);
		TEST_END(1);
	}
	if (want(21)) {
		TEST_BEGIN(21);
		EL2T("T%02d p1=%x", g_id, (unsigned)p1);
		smc_probe(&c, "0202 p1 cpusys", 0x42000202ULL, 3, (u64)p1, 0x80e00000ULL, 0x1000, 0);
		TEST_END(1);
	}
	if (want(22)) {
		TEST_BEGIN(22);
		smc_probe(&c, "0202 fb", 0x42000202ULL, 3, (u64)p0, 0xd5100000ULL, 0x1000, 0);
		TEST_END(1);
	}
	if (want(23)) {
		TEST_BEGIN(23);
		smc_probe(&c, "010a st5", 0x4200010aULL, 2, 5, (u64)p0, 0, 0);
		TEST_END(1);
	}
	if (want(24)) {
		TEST_BEGIN(24);
		smc_probe(&c, "010a st0", 0x4200010aULL, 2, 0, (u64)p0, 0, 0);
		TEST_END(1);
	}
}

static void phaseV3(void)
{
	struct xregs c;

	if (test_id && (test_id < 25 || test_id > 38))
		return;
	if (want(25)) {
		TEST_BEGIN(25);
		smc_probe(&c, "0c1d h0", 0x42000c1dULL, 1, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(26)) {
		TEST_BEGIN(26);
		smc_probe(&c, "0c1e cpusys", 0x42000c1eULL, 4, 0x80e00000ULL, 0x80e00000ULL, 0x101aULL, 0);
		TEST_END(1);
	}
	if (want(27)) {
		TEST_BEGIN(27);
		smc_probe(&c, "0c1e el2data", 0x42000c1eULL, 4, 0x80200000ULL, 0x80200000ULL, 0x101aULL, 0);
		TEST_END(1);
	}
	if (want(28)) {
		TEST_BEGIN(28);
		smc_probe(&c, "0c1e el2text", 0x42000c1eULL, 4, 0x80000000ULL, 0x80000000ULL, 0x101aULL, 0);
		TEST_END(1);
	}
	if (want(29)) {
		TEST_BEGIN(29);
		smc_probe(&c, "0c1e pvmfw", 0x42000c1eULL, 4, 0x824a0000ULL, 0x824a0000ULL, 0x101aULL, 0);
		TEST_END(1);
	}
	if (want(30)) {
		TEST_BEGIN(30);
		smc_probe(&c, "0c1e cpu+2d", 0x42000c1eULL, 4, 0x80e00007ULL, 0x80e00000ULL, 0x121aULL, 0x2d);
		TEST_END(1);
	}
	if (want(31)) {
		TEST_BEGIN(31);
		smc_probe(&c, "0c1e el2+2d", 0x42000c1eULL, 4, 0x80200007ULL, 0x80200000ULL, 0x121aULL, 0x2d);
		TEST_END(1);
	}
	if (want(32)) {
		TEST_BEGIN(32);
		smc_probe(&c, "0c1e vmid3f", 0x42000c1eULL, 4, 0x80e00007ULL, 0x80e00000ULL, 0x121aULL, 0x3f);
		TEST_END(1);
	}
	if (want(33)) {
		TEST_BEGIN(33);
		smc_probe(&c, "0c1e cnt5", 0x42000c1eULL, 4, 0x80e00007ULL, 0x80e00000ULL, 0xa1aULL, 0x2d);
		TEST_END(1);
	}
	if (want(34)) {
		TEST_BEGIN(34);
		smc_probe(&c, "0c1e perm0", 0x42000c1eULL, 4, 0x80e00000ULL, 0x80e00000ULL, 0x121aULL, 0x2d);
		TEST_END(1);
	}
	if (want(35)) {
		TEST_BEGIN(35);
		smc_probe(&c, "0c1c #1", 0x42000c1cULL, 0, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(36)) {
		TEST_BEGIN(36);
		smc_probe(&c, "0c1c #2", 0x42000c1cULL, 0, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(37)) {
		TEST_BEGIN(37);
		smc_probe(&c, "0c1c #3", 0x42000c1cULL, 0, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(38)) {
		TEST_BEGIN(38);
		smc_probe(&c, "0c1d h1", 0x42000c1dULL, 1, 1, 0, 0, 0);
		TEST_END(1);
	}
}

static void phaseV4(void)
{
	struct xregs c;
	void *buf = NULL;

	if (test_id && (test_id < 39 || test_id > 55))
		return;
	if (test_id == 0 || (test_id >= 42 && test_id <= 45))
		buf = kzalloc(0x200, GFP_KERNEL);
	if (want(39)) {
		TEST_BEGIN(39);
		smc_probe(&c, "1909 null", 0x42001909ULL, 0x224, 0, 0xd8, 0, 0);
		TEST_END(1);
	}
	if (want(40)) {
		TEST_BEGIN(40);
		smc_probe(&c, "1909 badva", 0x42001909ULL, 0x224, 0xffffffffULL, 0xd8, 0, 0);
		TEST_END(1);
	}
	if (want(41)) {
		TEST_BEGIN(41);
		smc_probe(&c, "1909 el2pa", 0x42001909ULL, 0x224, 0x80200000ULL, 0xd8, 0, 0);
		TEST_END(1);
	}
	if (want(42)) {
		TEST_BEGIN(42);
		EL2T("T%02d buf=%llx", g_id, (unsigned long long)(u64)(uintptr_t)buf);
		smc_probe(&c, "1909 buf d8", 0x42001909ULL, 0x224, (u64)(uintptr_t)buf, 0xd8, 0, 0);
		TEST_END(1);
	}
	if (want(43)) {
		TEST_BEGIN(43);
		smc_probe(&c, "1909 buf 0", 0x42001909ULL, 0x224, (u64)(uintptr_t)buf, 0, 0, 0);
		TEST_END(1);
	}
	if (want(44)) {
		TEST_BEGIN(44);
		smc_probe(&c, "1909 buf 1000", 0x42001909ULL, 0x224, (u64)(uintptr_t)buf, 0x1000, 0, 0);
		TEST_END(1);
	}
	if (want(45)) {
		TEST_BEGIN(45);
		smc_probe(&c, "1909 buf 40", 0x42001909ULL, 0x224, (u64)(uintptr_t)buf, 0x40, 0, 0);
		TEST_END(1);
	}
	if (want(46)) {
		TEST_BEGIN(46);
		smc_probe(&c, "1801", 0x42001801ULL, 0, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(47)) {
		TEST_BEGIN(47);
		smc_probe(&c, "1802", 0x42001802ULL, 2, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(48)) {
		TEST_BEGIN(48);
		smc_probe(&c, "1803", 0x42001803ULL, 3, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(49)) {
		TEST_BEGIN(49);
		smc_probe(&c, "1805", 0x42001805ULL, 2, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(50)) {
		TEST_BEGIN(50);
		smc_probe(&c, "1806", 0x42001806ULL, 2, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(51)) {
		TEST_BEGIN(51);
		smc_probe(&c, "1807", 0x42001807ULL, 2, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(52)) {
		TEST_BEGIN(52);
		smc_probe(&c, "1808", 0x42001808ULL, 2, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(53)) {
		TEST_BEGIN(53);
		smc_probe(&c, "1809", 0x42001809ULL, 2, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(54)) {
		TEST_BEGIN(54);
		smc_probe(&c, "1901 0", 0x42001901ULL, 0x43, 0, 0, 0, 0);
		TEST_END(1);
	}
	if (want(55)) {
		TEST_BEGIN(55);
		smc_probe(&c, "0601 0201", 0x42000601ULL, 1, 0x02000201ULL, 0, 0, 0);
		TEST_END(1);
	}
	if (buf)
		kfree(buf);
}

struct v1506_case {
	u64 a0, a1, a2, ctx0;
};

static const struct v1506_case v1506[22] = {
	{ 4, 0, 0, 0 },
	{ 4, 0x80000000ULL, 0, 0 },
	{ 4, 0x80200000ULL, 0, 0 },
	{ 4, 0x80e00000ULL, 0, 0 },
	{ 4, 0x824a0000ULL, 0, 0 },
	{ 0, 0, 0, 0 },
	{ 0, 0x80000000ULL, 0, 0 },
	{ 0, 0x80200000ULL, 0, 0 },
	{ 0, 0x80e00000ULL, 0, 0 },
	{ 0, 0xdeadbeefULL, 0, 0 },
	{ 1, 0, 0, 0 },
	{ 2, 0, 0, 0 },
	{ 3, 0, 0, 0 },
	{ 5, 0, 0, 0 },
	{ 0xffffffffULL, 0, 0, 0 },
	{ 4, 0, 0xdeadbeefULL, 0 },
	{ 0, 0, 0xdeadbeefULL, 0 },
	{ 4, 0x80000000ULL, 0, 0x1234 },
	{ 0, 0x80000000ULL, 0, 0x1000 },
	{ 0, 0, 0, 0xffffffffffffffffULL },
	{ 4, 0, 0, 0xffffffffffffffffULL },
	{ 0, 0x81d00000ULL, 0, 0 },
};

static void phaseV5(void)
{
	struct xregs c;
	struct page *pg;
	u64 *ctx = NULL;
	int i;

	if (test_id && (test_id < 56 || test_id > 77))
		return;
	pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pg) {
		EL2T("T%02d alloc_page failed", g_id);
		return;
	}
	ctx = page_address(pg);
	for (i = 0; i < 22; i++) {
		int id = 56 + i;
		u64 ctxpa = virt_to_phys(ctx);

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		__builtin_memset(ctx, 0, PAGE_SIZE);
		ctx[0] = v1506[i].ctx0;
		state_paint(PH_PRE, g_id);
		dsb(sy);
		do_smc(&c, 0x42001506ULL, 0x22200aULL, v1506[i].a0, v1506[i].a1,
		       v1506[i].a2, ctxpa, 0, 0);
		v_log(&c, "1506", v1506[i].a0, v1506[i].a1, v1506[i].a2, v1506[i].ctx0);
		TEST_END(1);
	}
	__free_page(pg);
}

/* 022001: find a valid arg0 (handler returns 0x80 when arg0 invalid) */
static u64 v_2201_find_a0(void)
{
	u64 a0;

	for (a0 = 0; a0 < 0x40; a0++) {
		struct xregs c;

		do_smc(&c, 0x42002201ULL, 4, a0, 0, 0, 0, 0, 0);
		if (c.x[0] != 0x80)
			return a0;
	}
	return 0;
}

static void phaseV6(void)
{
	struct xregs c;
	static const u64 a0s[12] = {
		0, 1, 2, 3, 4, 0x10, 0x30, 0x34, 0x35, 0x36, 0xff, 0xffffffffULL
	};
	static const u64 a1oob[3] = { 1, 0x100, 0x4000 };
	int i;

	if (test_id && (test_id < 78 || test_id > 96))
		return;
	for (i = 0; i < 12; i++) {
		int id = 78 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		state_paint(PH_PRE, g_id);
		dsb(sy);
		do_smc(&c, 0x42002201ULL, 4, a0s[i], 0, 0, 0, 0, 0);
		v_log(&c, "2201 a1=0", a0s[i], 0, 0, 0);
		TEST_END(1);
	}
	for (i = 0; i < 3; i++) {
		int id = 90 + i;
		u64 a0;

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		a0 = v_2201_find_a0();
		EL2T("T%02d a0valid=%llx a1=%llx", g_id, a0, a1oob[i]);
		state_paint(PH_PRE, g_id);
		dsb(sy);
		do_smc(&c, 0x42002201ULL, 4, a0, a1oob[i], 0, 0, 0, 0);
		v_log(&c, "2201 oob", a0, a1oob[i], 0, 0);
		TEST_END(1);
	}
	if (want(93)) {
		TEST_BEGIN(93);
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d H -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		do_smc(&c, 0x42002201ULL, 4, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d 2201(0,0) -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d HVC id -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(94)) {
		TEST_BEGIN(94);
		state_paint(PH_PRE, g_id);
		dsb(sy);
		do_smc(&c, 0x42001907ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d 1907 0,0 -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(95)) {
		TEST_BEGIN(95);
		state_paint(PH_PRE, g_id);
		dsb(sy);
		do_smc(&c, 0x42001907ULL, 2, 1, 1, 0, 0, 0, 0);
		EL2T("T%02d 1907 1,1 -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(96)) {
		TEST_BEGIN(96);
		state_paint(PH_PRE, g_id);
		dsb(sy);
		do_smc(&c, 0x42001907ULL, 2, 0x100, 0x100, 0, 0, 0, 0);
		EL2T("T%02d 1907 100,100 -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set V)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	phaseV1();
	phaseV2();
	phaseV3();
	phaseV4();
	phaseV5();
	phaseV6();
	state_paint(PH_DONE, test_id);
	EL2T("module load end (test_id=%d) rc=-EAGAIN", test_id);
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set V: QHEE SMC handler probes)");
