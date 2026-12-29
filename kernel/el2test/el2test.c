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
 *                      (set N: qhee_hyp_assign 0x42000c16 deep follow-up of set M.
 *                       T1 fresh sweep, T2..20 3->allowed matrix/ABI/EL2 ptrs,
 *                       T21..36 region ownership probes, T37..48 multi-SG rollback,
 *                       T49..56 shapes, T57..69 -12 isolation, T70..77 TOCTOU races,
 *                       T78..84 state-machine concurrency, T85..96 arg probes/finals.)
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

/* ============================ set N tests ======================================= */
/*
 * Set N: deep follow-up of set M results (see live/setN_plan.md).
 *
 * EL2 recap (hypvm 18.5.10.114, qhee_hyp_assign.c):
 *  - handler 0x800adf2c: x0=sg_pa, w1=sg_len, x2=src_pa, w3=src_len,
 *    x4=dst_pa, w5=dst_len, x6=0, x7=out
 *  - prevalidation 0x80048e60 (state 0x8024aa54):
 *      w27=src has allowed VMID (mask 0x24f6200000000000 = {2d,31,32,34,35,36,37,3a,3d})
 *      w10=dst has allowed, w8=src has 3 (HLOS), w9=dst has 3
 *      !(w10|w27) -> 1 ; (w10&&w27) -> 0 ; !(w8|w9) -> 0 ; SG 4K aligned & sg_len<0x210
 *      state==4 -> (w27 && w9)
 *      state==1/2 : if w27 -> qhee mailbox 0x80047c10 inside prevalidation (state stays 1)
 *                   if !w27 -> store globals, return 1 (outer: state=3, qhee, replay 3->4)
 *  - handler w27==0 path: deep validators 0x800b21f8/0x800b9484/0x800afbf4/0x800b9700
 *  - set M: src=allowed->dst=3 rejected by qhee (x1=0x10000018);
 *           src=3->dst=allowed returns 0 (state 3->0 after qhee reply 0)
 *
 * Set N: every test starts and ends with a health SMC (0x42000403 arginfo 2).
 *  T1        fresh-boot 46-SMC sweep
 *  T2-T20    src=3 -> dst=allowed deep matrix, ownership persistence, ABI, EL2 ptrs
 *  T21-T36   ownership probing of reserved memory regions by allowed VMIDs
 *  T37-T48   multi-SG partial-failure / rollback tests
 *  T49-T56   shape/limit tests in src=3 -> dst=allowed direction
 *  T57-T68   T95 (-12) isolation probes, 0x1907 last (prime suspect)
 *  T69       sweep after probes
 *  T70-T77   TOCTOU races on src/dst/ext arrays between phase1 and replay
 *  T78-T84   state-machine concurrency (2-4 threads)
 *  T85-T96   extra arg probes / finals
 */
#include <linux/kthread.h>
#include <linux/sched.h>

struct assign_fx {
	struct page *pg_sg, *pg_src, *pg_dst, *pg_mem, *pg_ext;
	struct page *pg_mem2, *pg_mem3, *pg_mem4;
	u8 *sg, *src, *dst;
	u64 *ext;
	u64 sgpa, srcpa, dstpa, mempa, extpa, mempa2, mempa3, mempa4;
};

static int assign_setup(struct assign_fx *f)
{
	memset(f, 0, sizeof(*f));
	f->pg_sg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_src = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_dst = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_mem = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_ext = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_mem2 = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_mem3 = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_mem4 = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!f->pg_sg || !f->pg_src || !f->pg_dst || !f->pg_mem || !f->pg_ext ||
	    !f->pg_mem2 || !f->pg_mem3 || !f->pg_mem4)
		return -ENOMEM;
	f->sg = page_address(f->pg_sg);
	f->src = page_address(f->pg_src);
	f->dst = page_address(f->pg_dst);
	f->ext = page_address(f->pg_ext);
	f->sgpa = virt_to_phys(f->sg);
	f->srcpa = virt_to_phys(f->src);
	f->dstpa = virt_to_phys(f->dst);
	f->mempa = virt_to_phys(page_address(f->pg_mem));
	f->extpa = virt_to_phys(f->ext);
	f->mempa2 = virt_to_phys(page_address(f->pg_mem2));
	f->mempa3 = virt_to_phys(page_address(f->pg_mem3));
	f->mempa4 = virt_to_phys(page_address(f->pg_mem4));
	return 0;
}

static void assign_reset(struct assign_fx *f)
{
	memset(f->sg, 0, PAGE_SIZE);
	memset(f->src, 0, PAGE_SIZE);
	memset(f->dst, 0, PAGE_SIZE);
	memset(f->ext, 0, PAGE_SIZE);
	*(u64 *)(f->sg + 0) = f->mempa;
	*(u64 *)(f->sg + 8) = 0x1000;
	*(u32 *)(f->src + 0) = 0x2d;
	*(u32 *)(f->dst + 0) = 3;
	*(u32 *)(f->dst + 4) = 7;
}

static void put_dst(struct assign_fx *f, int i, u32 vmid, u32 perm)
{
	*(u32 *)(f->dst + i * 24 + 0) = vmid;
	*(u32 *)(f->dst + i * 24 + 4) = perm;
}

static void assign_call(struct xregs *c, struct assign_fx *f, u64 sg_pa, u64 sg_len,
			u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len)
{
	f->ext[0] = src_len;
	f->ext[1] = dst_pa;
	f->ext[2] = dst_len;
	f->ext[3] = 0;
	do_smc(c, 0x42000c16, 0x1117, sg_pa, sg_len, src_pa, f->extpa, 0, 0);
}

static void acall(struct xregs *c, struct assign_fx *f, const char *what,
		  u64 sg_len, u64 src_len, u64 dst_len)
{
	assign_call(c, f, f->sgpa, sg_len, f->srcpa, src_len, f->dstpa, dst_len);
	EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, what, c->x[0], c->x[1]);
}

static void health(const char *tag)
{
	struct xregs c;

	do_smc(&c, 0x42000403, 2, 0, 0, 0, 0, 0, 0);
	EL2T("T%02d H%s -> x0=%llx x1=%llx", g_id, tag, c.x[0], c.x[1]);
}

static void one_smc(const char *what, u64 fid, u64 arginfo, u64 a2, u64 a3,
		    u64 a4, u64 a5)
{
	struct xregs c;

	do_smc(&c, fid, arginfo, a2, a3, a4, a5, 0, 0);
	EL2T("T%02d %s -> x0=%llx x1=%llx x2=%llx x3=%llx", g_id, what,
	     c.x[0], c.x[1], c.x[2], c.x[3]);
}

/* src=3 -> dst=dstv, perm=p */
static void s3d(struct assign_fx *f, u32 dstv, u32 perm)
{
	assign_reset(f);
	*(u32 *)(f->src + 0) = 3;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = perm;
}

/* src=srcv -> dst=3, perm=7 */
static void svd3(struct assign_fx *f, u32 srcv)
{
	assign_reset(f);
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = 3;
	*(u32 *)(f->dst + 4) = 7;
}

struct smc_ent { u32 id; u32 arginfo; };
static const struct smc_ent smc_tab[] = {
	{ 0x02000403, 0x2 }, { 0x02000601, 0x1 }, { 0x32000105, 0x22 }, { 0x32000106, 0x22 },
	{ 0x02000c1f, 0x1 }, { 0x02000c17, 0x225 }, { 0x02000c0f, 0x1 }, { 0x02000c19, 0x5 },
	{ 0x02000a02, 0x22 }, { 0x02001504, 0x0 }, { 0x0200090b, 0x13 }, { 0x02000c26, 0x22 },
	{ 0x02001507, 0x1 }, { 0x02001506, 0x22200a }, { 0x02000c18, 0x84 }, { 0x02000c08, 0x4 },
	{ 0x02002201, 0x4 }, { 0x02000c16, 0x1117 }, { 0x02000c1a, 0x115 }, { 0x02000c1e, 0x4 },
	{ 0x02000c1c, 0x0 }, { 0x02000c1d, 0x1 }, { 0x02001901, 0x43 }, { 0x02001902, 0x22 },
	{ 0x02001904, 0x0 }, { 0x02001906, 0x1 }, { 0x02001907, 0x2 }, { 0x02001903, 0x23 },
	{ 0x02001909, 0x224 }, { 0x02001905, 0x0 }, { 0x02000201, 0x82 }, { 0x02000205, 0x1 },
	{ 0x02000202, 0x3 }, { 0x02000206, 0x1 }, { 0x02000207, 0x1 }, { 0x02000208, 0x1 },
	{ 0x0200010a, 0x2 }, { 0x0200021c, 0x1 }, { 0x02001801, 0x0 }, { 0x02001802, 0x2 },
	{ 0x02001803, 0x3 }, { 0x02001805, 0x2 }, { 0x02001806, 0x2 }, { 0x02001807, 0x2 },
	{ 0x02001808, 0x2 }, { 0x02001809, 0x2 },
};

static const struct smc_ent probe_tab[] = {
	{ 0x02000c1d, 0x1 }, { 0x02000c1e, 0x4 }, { 0x02000c1a, 0x115 }, { 0x02000403, 0x2 },
	{ 0x02000601, 0x1 }, { 0x02001504, 0x0 }, { 0x02000c08, 0x4 }, { 0x02000c18, 0x84 },
	{ 0x02001802, 0x2 }, { 0x02001803, 0x3 }, { 0x02001809, 0x2 }, { 0x02001906, 0x1 },
	{ 0x02001901, 0x43 }, { 0x02001907, 0x2 },
};

static void sweep46(struct assign_fx *f)
{
	struct xregs c;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(smc_tab); i++) {
		do_smc(&c, 0x40000000ULL | smc_tab[i].id, smc_tab[i].arginfo,
		       0, 0, 0, f->extpa, 0, 0);
		EL2T("T%02d S 0x%08x -> x0=%llx x1=%llx", g_id, smc_tab[i].id,
		     c.x[0], c.x[1]);
	}
}

/* ============================ phase N1 (T1..T20) =============================== */
static void phaseN1(void)
{
	struct assign_fx f;
	struct xregs c;
	unsigned int i;
	char nm[48];
	static const u32 dsts[] = { 0x31, 0x32, 0x34, 0x35, 0x36, 0x37, 0x3a, 0x3d };
	static const u32 perms[] = { 0, 1, 2, 3, 4, 5, 6, 7 };
	static const u32 xperm[] = { 8, 0x10, 0x80, 0xff, 0xffffffff, 0x10000, 0x1000000 };
	static const u32 edge_dst[] = { 0, 1, 2, 4, 5, 6, 7, 0x3e };
	static const u32 edge_dst2[] = { 0x3f, 0x40, 0x41, 0x2a, 0x2b, 0x3b, 0x3c };
	static const u32 edge_src[] = { 0, 1, 2, 4, 7, 0x3e, 0x3f, 0x40 };
	static const u32 dcomb[8][2] = {
		{ 0x2d, 0 }, { 0x2d, 0x2d }, { 0x2d, 0x31 }, { 0x2d, 3 },
		{ 3, 0x2d }, { 3, 0 }, { 3, 0x31 }, { 0x31, 0x32 }
	};
	static const int dn[8] = { 1, 2, 2, 2, 2, 1, 2, 2 };
	static const u32 scomb[8][2] = {
		{ 3, 0 }, { 3, 3 }, { 3, 0x2d }, { 0x2d, 3 },
		{ 0x2d, 0 }, { 0x2d, 0x31 }, { 3, 0x3e }, { 3, 0x3e }
	};
	static const int sn[8] = { 1, 2, 2, 2, 1, 2, 2, 2 };
	static const int sdst3[8] = { 0, 0, 0, 0, 0, 0, 0, 1 };

	if (test_id && (test_id < 1 || test_id > 20))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}

	if (want(1)) {
		TEST_BEGIN(1);
		health("A");
		sweep46(&f);
		health("B");
		TEST_END(1);
	}
	if (want(2)) {
		TEST_BEGIN(2);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3;
		acall(&c, &f, "base 2d->3", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "a 3->2d", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "b 3->2d again", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3;
		acall(&c, &f, "c probe 2d->3", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "d 3->2d after", 16, 4, 24);
		health("B");
		TEST_END(1);
	}
	if (want(3)) {
		TEST_BEGIN(3);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "a 3->2d", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3;
		acall(&c, &f, "b 2d->3", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "c 3->2d", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3;
		acall(&c, &f, "d 2d->3", 16, 4, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 3;
		acall(&c, &f, "e 3->3", 16, 4, 24);
		health("B");
		TEST_END(1);
	}
	if (want(4)) {
		TEST_BEGIN(4);
		health("A");
		for (i = 0; i < 8; i++) {
			s3d(&f, dsts[i], 7);
			snprintf(nm, sizeof nm, "3->%x", dsts[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(5)) {
		TEST_BEGIN(5);
		health("A");
		for (i = 0; i < 8; i++) {
			s3d(&f, 0x2d, perms[i]);
			snprintf(nm, sizeof nm, "3->2d p=%u", perms[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(6)) {
		TEST_BEGIN(6);
		health("A");
		for (i = 0; i < 7; i++) {
			s3d(&f, 0x2d, xperm[i]);
			if (xperm[i] == 0xff) {
				*(u64 *)(f.dst + 8) = 0xdeadbeefcafebabeULL;
				*(u64 *)(f.dst + 16) = 0x1122334455667788ULL;
			}
			snprintf(nm, sizeof nm, "3->2d px=%x", xperm[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(7)) {
		TEST_BEGIN(7);
		health("A");
		for (i = 0; i < 8; i++) {
			int k;
			s3d(&f, 0x2d, 7);
			for (k = 0; k < dn[i]; k++)
				put_dst(&f, k, dcomb[i][k], 7);
			snprintf(nm, sizeof nm, "dst[%x,%x]", dcomb[i][0], dcomb[i][1]);
			acall(&c, &f, nm, 16, 4, 24 * dn[i]);
		}
		health("B");
		TEST_END(1);
	}
	if (want(8)) {
		TEST_BEGIN(8);
		health("A");
		for (i = 0; i < 8; i++) {
			int k;
			s3d(&f, sdst3[i] ? 3 : 0x2d, 7);
			for (k = 0; k < sn[i]; k++)
				*(u32 *)(f.src + k * 4) = scomb[i][k];
			snprintf(nm, sizeof nm, "src[%x,%x]->%x", scomb[i][0],
				 scomb[i][1], sdst3[i] ? 3 : 0x2d);
			acall(&c, &f, nm, 16, 4 * sn[i], 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(9)) {
		TEST_BEGIN(9);
		health("A");
		for (i = 0; i < 8; i++) {
			s3d(&f, edge_dst[i], 7);
			snprintf(nm, sizeof nm, "3->%x", edge_dst[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(10)) {
		TEST_BEGIN(10);
		health("A");
		for (i = 0; i < 7; i++) {
			s3d(&f, edge_dst2[i], 7);
			snprintf(nm, sizeof nm, "3->%x", edge_dst2[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(11)) {
		TEST_BEGIN(11);
		health("A");
		for (i = 0; i < 8; i++) {
			svd3(&f, edge_src[i]);
			snprintf(nm, sizeof nm, "%x->3", edge_src[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(12)) {
		TEST_BEGIN(12);
		health("A");
		for (i = 0; i < 10; i++) {
			s3d(&f, 0x2d, 7);
			acall(&c, &f, "3->2d loop", 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(13)) {
		TEST_BEGIN(13);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 1;
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d x6=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		put_dst(&f, 1, 0x40, 7);
		acall(&c, &f, "dst[2d,40]", 16, 4, 48);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0;
		*(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "src[3,0] len8", 16, 8, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d;
		*(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "src[3,2d]->2d len8", 16, 8, 24);
		health("B");
		TEST_END(1);
	}
	if (want(14)) {
		TEST_BEGIN(14);
		health("A");
		s3d(&f, 0x2d, 7);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0x42000c16, 0x2117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d arginfo=2117 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x1116, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d arginfo=1116 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x1110, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d arginfo=1110 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 1, 0);
		EL2T("T%02d x6=1(reg) -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 1);
		EL2T("T%02d x7=1(reg) -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B");
		TEST_END(1);
	}
	if (want(15)) {
		TEST_BEGIN(15);
		health("A");
		s3d(&f, 0x2d, 7);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0x43000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fid=43000c16 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x44000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fid=44000c16 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x02000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fid=02000c16(32) -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fid=C2000c16(fast) -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		one_smc("0c17(225)", 0x42000c17, 0x225, 0, 0, 0, f.extpa);
		one_smc("0c19(5)", 0x42000c19, 5, 0, 0, 0, f.extpa);
		health("B");
		TEST_END(1);
	}
	if (want(16)) {
		static const struct smc_ent t16[] = {
			{ 0x42000c0f, 0x1 }, { 0x42000c17, 0x225 }, { 0x42000c19, 0x5 },
			{ 0x42000c26, 0x22 }, { 0x42000c1a, 0x115 }, { 0x42000c1e, 0x4 },
			{ 0x42000c1c, 0x0 }, { 0x42000c1d, 0x1 },
		};
		TEST_BEGIN(16);
		health("A");
		for (i = 0; i < ARRAY_SIZE(t16); i++) {
			do_smc(&c, t16[i].id, t16[i].arginfo, 0, 0, 0, f.extpa, 0, 0);
			EL2T("T%02d fid=%x a=%x -> x0=%llx x1=%llx", g_id, t16[i].id,
			     t16[i].arginfo, c.x[0], c.x[1]);
		}
		health("B");
		TEST_END(1);
	}
	if (want(17)) {
		TEST_BEGIN(17);
		health("A");
		for (i = 0; i < ARRAY_SIZE(probe_tab); i++) {
			do_smc(&c, 0x40000000ULL | probe_tab[i].id, probe_tab[i].arginfo,
			       0, 0, 0, f.extpa, 0, 0);
			EL2T("T%02d P %x a=%x -> x0=%llx x1=%llx", g_id, probe_tab[i].id,
			     probe_tab[i].arginfo, c.x[0], c.x[1]);
		}
		health("B");
		TEST_END(1);
	}
	if (want(18)) {
		TEST_BEGIN(18);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		assign_call(&c, &f, 0x80000000ULL, 16, f.srcpa, 4, f.dstpa, 24);
		EL2T("T%02d sgpa=hyp -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B");
		TEST_END(1);
	}
	if (want(19)) {
		TEST_BEGIN(19);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, 0x80000000ULL, 0, 0);
		EL2T("T%02d extpa=hyp -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B");
		TEST_END(1);
	}
	if (want(20)) {
		TEST_BEGIN(20);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		assign_call(&c, &f, f.sgpa, 16, 0x80000000ULL, 4, f.dstpa, 24);
		EL2T("T%02d srcpa=hyp -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, 0x80000000ULL, 24);
		EL2T("T%02d dstpa=hyp -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		assign_call(&c, &f, f.sgpa, 16, 0x8024aa54ULL, 4, f.dstpa, 24);
		EL2T("T%02d srcpa=state -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B");
		TEST_END(1);
	}
}

/* ============================ phase N2 (T21..T36) ============================== */
static void own_probe(struct assign_fx *f, u64 base, u64 size)
{
	static const u32 vm[] = { 0x2d, 0x31, 0x32, 0x34, 0x35, 0x36, 0x37, 0x3a, 0x3d };
	struct xregs c;
	int i;

	for (i = 0; i < 9; i++) {
		assign_reset(f);
		*(u32 *)(f->src + 0) = vm[i];
		*(u32 *)(f->dst + 0) = 3;
		*(u32 *)(f->dst + 4) = 7;
		*(u64 *)(f->sg + 0) = base;
		*(u64 *)(f->sg + 8) = size;
		assign_call(&c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
		EL2T("T%02d R %llx+%llx V=%x -> x0=%llx x1=%llx", g_id, base, size,
		     vm[i], c.x[0], c.x[1]);
	}
}

static void phaseN2(void)
{
	struct assign_fx f;
	static const u64 regions[16][2] = {
		{ 0x80000000ULL, 0x1000ULL },    /* T21 hyp */
		{ 0x80e00000ULL, 0x1000ULL },    /* T22 cpusys-vm */
		{ 0x824a0000ULL, 0x1000ULL },    /* T23 pvmfw */
		{ 0x81d00000ULL, 0x1000ULL },    /* T24 smem */
		{ 0x82600000ULL, 0x1000ULL },    /* T25 global-sync */
		{ 0x81c60000ULL, 0x1000ULL },    /* T26 aop-cmd-db */
		{ 0xd8000000ULL, 0x1000ULL },    /* T27 tz-merged */
		{ 0xf3800000ULL, 0x1000ULL },    /* T28 trust-ui-vm */
		{ 0xf7c00000ULL, 0x1000ULL },    /* T29 oem-vm */
		{ 0xd7c00000ULL, 0x1000ULL },    /* T30 rmtfs */
		{ 0xd5100000ULL, 0x1000ULL },    /* T31 framebuffer */
		{ 0x80000000ULL, 0x200000ULL },  /* T32 hyp 2M */
		{ 0x80e00000ULL, 0x400000ULL },  /* T33 cpusys 4M */
		{ 0xf3800000ULL, 0x1000000ULL }, /* T34 trust-ui 16M */
		{ 0xf7c00000ULL, 0x1000000ULL }, /* T35 oem 16M */
		{ 0xd8000000ULL, 0x100000ULL },  /* T36 tz 1M */
	};
	int t;

	if (test_id && (test_id < 21 || test_id > 36))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (t = 0; t < 16; t++) {
		int id = 21 + t;

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		health("A");
		own_probe(&f, regions[t][0], regions[t][1]);
		health("B");
		TEST_END(1);
	}
}

/* ============================ phase N3 (T37..T48) ============================== */
static void mix_reset(struct assign_fx *f, u32 srcv, u32 dstv, u32 perm)
{
	assign_reset(f);
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = perm;
}

static void sg2(struct assign_fx *f, u64 a0, u64 s0, u64 a1, u64 s1)
{
	*(u64 *)(f->sg + 0) = a0;  *(u64 *)(f->sg + 8) = s0;
	*(u64 *)(f->sg + 16) = a1; *(u64 *)(f->sg + 24) = s1;
}

static void probeA(struct assign_fx *f, const char *what)
{
	struct xregs c;

	mix_reset(f, 0x2d, 3, 7);
	acall(&c, f, what, 16, 4, 24);
}

static void phaseN3(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 37 || test_id > 48))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(37)) {
		TEST_BEGIN(37);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, 0x80000000ULL, 0x1000);
		acall(&c, &f, "2sg A+hyp", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(38)) {
		TEST_BEGIN(38);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, 0x80000000ULL, 0x1000, f.mempa, 0x1000);
		acall(&c, &f, "2sg hyp+A", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(39)) {
		TEST_BEGIN(39);
		health("A");
		mix_reset(&f, 3, 0x2d, 7);
		*(u64 *)(f.sg + 0) = f.mempa;  *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0x80e00000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa2; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg A+cpusys+B", 48, 4, 24);
		probeA(&f, "probeA 2d->3");
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3;
		*(u64 *)(f.sg + 0) = f.mempa2; *(u64 *)(f.sg + 8) = 0x1000;
		acall(&c, &f, "probeB 2d->3", 16, 4, 24);
		health("B");
		TEST_END(1);
	}
	if (want(40)) {
		TEST_BEGIN(40);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, 0xd8000000ULL, 0x1000);
		acall(&c, &f, "2sg A+tz", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(41)) {
		TEST_BEGIN(41);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, 0xf3800000ULL, 0x1000);
		acall(&c, &f, "2sg A+trustui", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(42)) {
		TEST_BEGIN(42);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, 0xf7c00000ULL, 0x1000);
		acall(&c, &f, "2sg A+oem", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(43)) {
		TEST_BEGIN(43);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, 0x80e00000ULL, 0x1000);
		acall(&c, &f, "2sg A+cpusys", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(44)) {
		TEST_BEGIN(44);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, 0x80000000ULL, 0x2000);
		acall(&c, &f, "2sg A+hyp2M", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(45)) {
		TEST_BEGIN(45);
		health("A");
		mix_reset(&f, 3, 0x2d, 0); sg2(&f, f.mempa, 0x1000, 0x80000000ULL, 0x1000);
		acall(&c, &f, "2sg A+hyp p0", 32, 4, 24);
		mix_reset(&f, 3, 0x2d, 3); sg2(&f, f.mempa, 0x1000, 0x80000000ULL, 0x1000);
		acall(&c, &f, "2sg A+hyp p3", 32, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(46)) {
		TEST_BEGIN(46);
		health("A");
		mix_reset(&f, 3, 0x2d, 7);
		*(u64 *)(f.sg + 0) = f.mempa;  *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa2; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa3; *(u64 *)(f.sg + 40) = 0x1000;
		*(u64 *)(f.sg + 48) = f.mempa4; *(u64 *)(f.sg + 56) = 0x1000;
		acall(&c, &f, "4sg A+B+C+D", 64, 4, 24);
		probeA(&f, "probeA 2d->3");
		health("B");
		TEST_END(1);
	}
	if (want(47)) {
		TEST_BEGIN(47);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x1000, f.mempa, 0x1000);
		acall(&c, &f, "2sg A+A dup", 32, 4, 24);
		mix_reset(&f, 3, 0x2d, 7); sg2(&f, f.mempa, 0x2000, f.mempa + 0x1000, 0x1000);
		acall(&c, &f, "2sg overlap", 32, 4, 24);
		health("B");
		TEST_END(1);
	}
	if (want(48)) {
		TEST_BEGIN(48);
		health("A");
		mix_reset(&f, 3, 0x2d, 7);
		for (i = 0; i < 32; i++) {
			*(u64 *)(f.sg + i * 16 + 0) = f.mempa;
			*(u64 *)(f.sg + i * 16 + 8) = 0x1000;
		}
		acall(&c, &f, "32sg A", 0x200, 4, 24);
		mix_reset(&f, 3, 0x2d, 7);
		for (i = 0; i < 33; i++) {
			*(u64 *)(f.sg + i * 16 + 0) = f.mempa;
			*(u64 *)(f.sg + i * 16 + 8) = 0x1000;
		}
		acall(&c, &f, "33sg A", 0x210, 4, 24);
		health("B");
		TEST_END(1);
	}
}

/* ============================ phase N4 (T49..T56) ============================== */
static void phaseN4(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 49 || test_id > 56))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(49)) {
		TEST_BEGIN(49);
		health("A");
		mix_reset(&f, 3, 0x2d, 7); *(u64 *)(f.sg + 0) = 0;
		acall(&c, &f, "sg addr=0", 16, 4, 24);
		mix_reset(&f, 3, 0x2d, 7); *(u64 *)(f.sg + 0) = f.mempa + 0x100;
		acall(&c, &f, "sg addr unalign", 16, 4, 24);
		mix_reset(&f, 3, 0x2d, 7); *(u64 *)(f.sg + 8) = 0;
		acall(&c, &f, "sg size=0", 16, 4, 24);
		mix_reset(&f, 3, 0x2d, 7); *(u64 *)(f.sg + 8) = 0x2000;
		acall(&c, &f, "sg size=2000", 16, 4, 24);
		health("B");
		TEST_END(1);
	}
	if (want(50)) {
		TEST_BEGIN(50);
		health("A");
		s3d(&f, 0x2d, 7);
		for (i = 0; i < 62; i++)
			put_dst(&f, i, 0x2d, 7);
		acall(&c, &f, "dst62 all2d", 16, 4, 0x5d0);
		health("B");
		TEST_END(1);
	}
	if (want(51)) {
		TEST_BEGIN(51);
		health("A");
		s3d(&f, 0x2d, 7);
		for (i = 0; i < 16; i++)
			put_dst(&f, i, 0x2d, 7);
		acall(&c, &f, "dst16 all2d", 16, 4, 0x180);
		health("B");
		TEST_END(1);
	}
	if (want(52)) {
		TEST_BEGIN(52);
		health("A");
		s3d(&f, 0x2d, 7);
		*(u32 *)(f.src + 0) = 3;
		acall(&c, &f, "src125 [3,0..]", 16, 0x1f4, 24);
		s3d(&f, 0x2d, 7);
		for (i = 0; i < 125; i++)
			*(u32 *)(f.src + i * 4) = 3;
		acall(&c, &f, "src125 all3", 16, 0x1f4, 24);
		health("B");
		TEST_END(1);
	}
	if (want(54)) {
		TEST_BEGIN(54);
		health("A");
		assign_reset(&f);
		*(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d;
		*(u32 *)(f.dst + 0) = 0x2d;
		acall(&c, &f, "src[3,2d]->2d", 16, 8, 24);
		health("B");
		TEST_END(1);
	}
	if (want(55)) {
		TEST_BEGIN(55);
		health("A");
		assign_reset(&f);
		*(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d;
		*(u32 *)(f.dst + 0) = 3;
		acall(&c, &f, "src[3,2d]->3", 16, 8, 24);
		assign_reset(&f);
		*(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d;
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 3, 7);
		acall(&c, &f, "src[3,2d]->[2d,3]", 16, 8, 48);
		health("B");
		TEST_END(1);
	}
	if (want(56)) {
		TEST_BEGIN(56);
		health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7);
		acall(&c, &f, "3->[2d,31]", 16, 4, 48);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 3, 7);
		acall(&c, &f, "3->[2d,3]", 16, 4, 48);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x2d, 7);
		acall(&c, &f, "3->[2d,2d]", 16, 4, 48);
		health("B");
		TEST_END(1);
	}
}

/* ============================ phase N5 (T57..T69) ============================== */
static void iso_probe(int id, u64 fid, u64 arginfo, struct assign_fx *f)
{
	struct xregs c;

	TEST_BEGIN(id);
	health("A");
	do_smc(&c, fid, arginfo, 0, 0, 0, f->extpa, 0, 0);
	EL2T("T%02d iso %llx a=%llx -> x0=%llx x1=%llx", id, fid, arginfo, c.x[0], c.x[1]);
	do_smc(&c, 0x42000403, 2, 0, 0, 0, 0, 0, 0);
	EL2T("T%02d after -> x0=%llx x1=%llx", id, c.x[0], c.x[1]);
	health("B");
	TEST_END(1);
}

static void phaseN5(void)
{
	struct assign_fx f;

	if (test_id && (test_id < 57 || test_id > 69))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	assign_reset(&f);
	if (want(57)) iso_probe(57, 0x42000c1c, 0x0, &f);
	if (want(58)) iso_probe(58, 0x42001906, 0x1, &f);
	if (want(59)) iso_probe(59, 0x42001901, 0x43, &f);
	if (want(60)) iso_probe(60, 0x42001809, 0x2, &f);
	if (want(61)) iso_probe(61, 0x42001504, 0x0, &f);
	if (want(62)) iso_probe(62, 0x42000c08, 0x4, &f);
	if (want(63)) iso_probe(63, 0x42000c18, 0x84, &f);
	if (want(64)) iso_probe(64, 0x42000c1a, 0x115, &f);
	if (want(65)) iso_probe(65, 0x42000c1d, 0x1, &f);
	if (want(66)) iso_probe(66, 0x42000c1e, 0x4, &f);
	if (want(67)) iso_probe(67, 0x42000601, 0x1, &f);
	if (want(68)) iso_probe(68, 0x42001907, 0x2, &f);
	if (want(69)) {
		TEST_BEGIN(69);
		health("A");
		sweep46(&f);
		health("B");
		TEST_END(1);
	}
}

/* ============================ phase N6 (T70..T77) TOCTOU ======================= */
struct race_ctx {
	struct task_struct *tsk;
	int stop;
	int has_src1;
	int has_ext;
	u32 *src, *dst;
	u64 *ext;
	u32 a_src0, a_src1, a_dst0, a_srclen;
	u32 b_src0, b_src1, b_dst0, b_srclen;
	u64 flips;
};

static void race_apply(struct race_ctx *r, int b)
{
	if (!b) {
		WRITE_ONCE(r->src[0], r->a_src0);
		if (r->has_src1) WRITE_ONCE(r->src[1], r->a_src1);
		WRITE_ONCE(r->dst[0], r->a_dst0);
		if (r->has_ext) WRITE_ONCE(r->ext[0], r->a_srclen);
	} else {
		WRITE_ONCE(r->src[0], r->b_src0);
		if (r->has_src1) WRITE_ONCE(r->src[1], r->b_src1);
		WRITE_ONCE(r->dst[0], r->b_dst0);
		if (r->has_ext) WRITE_ONCE(r->ext[0], r->b_srclen);
	}
	smp_mb();
}

static int race_thread(void *arg)
{
	struct race_ctx *r = arg;
	int b = 1;

	while (!READ_ONCE(r->stop)) {
		race_apply(r, b);
		b ^= 1;
		WRITE_ONCE(r->flips, r->flips + 1);
	}
	race_apply(r, 0);
	return 0;
}

static void race_run(int id, int mode, int iters)
{
	struct assign_fx f;
	struct xregs c;
	struct race_ctx r;
	int i;
	u64 n0 = 0, nm2 = 0, nx = 0, fx0 = 0, fx1 = 0;
	char nm[96];

	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	assign_reset(&f);
	memset(&r, 0, sizeof(r));
	r.src = (u32 *)f.src;
	r.dst = (u32 *)f.dst;
	r.ext = f.ext;
	f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
	r.has_ext = 1;
	r.has_src1 = 1;
	r.a_src0 = 3; r.a_src1 = 0; r.a_dst0 = 0x2d; r.a_srclen = 4;
	r.b_src0 = 0x2d; r.b_src1 = 0; r.b_dst0 = 3; r.b_srclen = 4;
	switch (mode) {
	case 0:
		break;
	case 1:
		r.a_src0 = 3; r.a_src1 = 0; r.b_src0 = 3; r.b_src1 = 0x2d;
		r.a_srclen = 4; r.b_srclen = 8; r.a_dst0 = 0x2d; r.b_dst0 = 3;
		break;
	case 2:
		r.b_src0 = 3; r.b_dst0 = 3;
		break;
	case 3:
		r.b_src0 = 0x2d; r.b_dst0 = 0x2d;
		break;
	case 5:
		r.a_src0 = 3; r.a_src1 = 0; r.b_src0 = 3; r.b_src1 = 0x31;
		r.a_srclen = 4; r.b_srclen = 8; r.a_dst0 = 0x2d; r.b_dst0 = 3;
		break;
	case 6:
		r.a_src0 = 3; r.a_src1 = 0; r.b_src0 = 0x2d; r.b_src1 = 3;
		r.a_srclen = 4; r.b_srclen = 8; r.a_dst0 = 0x2d; r.b_dst0 = 3;
		break;
	}
	race_apply(&r, 0);
	r.tsk = kthread_run(race_thread, &r, "el2race");
	if (IS_ERR(r.tsk)) {
		EL2T("T%02d kthread_run failed", id);
		return;
	}
	for (i = 0; i < iters; i++) {
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		if (c.x[0] == 0)
			n0++;
		else if (c.x[0] == (u64)-2)
			nm2++;
		else {
			if (nx == 0) {
				fx0 = c.x[0];
				fx1 = c.x[1];
			}
			nx++;
		}
		udelay(20);
	}
	WRITE_ONCE(r.stop, 1);
	kthread_stop(r.tsk);
	udelay(100);
	/* ownership probe of page A: src=2d -> dst=3 (clean baseline = 0x10000018) */
	assign_reset(&f);
	*(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3; *(u32 *)(f.dst + 4) = 7;
	assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	snprintf(nm, sizeof nm, "race m%d it=%d ok=%llu e2=%llu ox=%llu flips=%llu", mode,
		 iters, n0, nm2, nx, r.flips);
	EL2T("T%02d %s", id, nm);
	EL2T("T%02d race odd x0=%llx x1=%llx ; probeA 2d->3 x0=%llx x1=%llx", id,
	     fx0, fx1, c.x[0], c.x[1]);
}

static void phaseN6(void)
{
	if (test_id && (test_id < 70 || test_id > 77))
		return;
	if (want(70)) { TEST_BEGIN(70); health("A"); race_run(70, 0, 50); health("B"); TEST_END(1); }
	if (want(71)) { TEST_BEGIN(71); health("A"); race_run(71, 1, 50); health("B"); TEST_END(1); }
	if (want(72)) { TEST_BEGIN(72); health("A"); race_run(72, 2, 50); health("B"); TEST_END(1); }
	if (want(73)) { TEST_BEGIN(73); health("A"); race_run(73, 3, 50); health("B"); TEST_END(1); }
	if (want(74)) { TEST_BEGIN(74); health("A"); race_run(74, 1, 200); health("B"); TEST_END(1); }
	if (want(75)) { TEST_BEGIN(75); health("A"); race_run(75, 0, 200); health("B"); TEST_END(1); }
	if (want(76)) { TEST_BEGIN(76); health("A"); race_run(76, 5, 100); health("B"); TEST_END(1); }
	if (want(77)) { TEST_BEGIN(77); health("A"); race_run(77, 6, 100); health("B"); TEST_END(1); }
}

/* ============================ phase N7 (T78..T84) concurrency ================== */
struct conc_ctx {
	struct task_struct *tsk;
	int mode;
	int iters;
	u64 n_ok, n_m2, n_x, fx0, fx1;
};

static int conc_thread(void *arg)
{
	struct conc_ctx *w = arg;
	struct assign_fx f;
	struct xregs c;
	int i;

	if (assign_setup(&f))
		return 0;
	for (i = 0; i < w->iters; i++) {
		assign_reset(&f);
		if (w->mode == 0) {
			*(u32 *)(f.src + 0) = 0x2d;
			*(u32 *)(f.dst + 0) = 3;
		} else {
			*(u32 *)(f.src + 0) = 3;
			*(u32 *)(f.dst + 0) = 0x2d;
		}
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		if (c.x[0] == 0)
			w->n_ok++;
		else if (c.x[0] == (u64)-2)
			w->n_m2++;
		else {
			if (w->n_x == 0) {
				w->fx0 = c.x[0];
				w->fx1 = c.x[1];
			}
			w->n_x++;
		}
	}
	return 0;
}

static void conc_run(int id, int n0, int n1, int iters)
{
	struct conc_ctx w[4];
	int n = n0 + n1, i;

	if (n > 4)
		n = 4;
	memset(w, 0, sizeof(w));
	for (i = 0; i < n; i++) {
		w[i].mode = (i < n0) ? 0 : 1;
		w[i].iters = iters;
		w[i].tsk = kthread_create(conc_thread, &w[i], "el2conc");
		if (IS_ERR(w[i].tsk)) {
			EL2T("T%02d kthread_create failed", id);
			return;
		}
	}
	for (i = 0; i < n; i++)
		wake_up_process(w[i].tsk);
	for (i = 0; i < n; i++)
		kthread_stop(w[i].tsk);
	for (i = 0; i < n; i++)
		EL2T("T%02d conc m%d ok=%llu e2=%llu x=%llu fx0=%llx fx1=%llx", id,
		     w[i].mode, w[i].n_ok, w[i].n_m2, w[i].n_x, w[i].fx0, w[i].fx1);
	EL2T("T%02d conc done n0=%d n1=%d it=%d", id, n0, n1, iters);
}

static void phaseN7(void)
{
	if (test_id && (test_id < 78 || test_id > 84))
		return;
	if (want(78)) { TEST_BEGIN(78); health("A"); conc_run(78, 2, 0, 60); health("B"); TEST_END(1); }
	if (want(79)) { TEST_BEGIN(79); health("A"); conc_run(79, 1, 1, 60); health("B"); TEST_END(1); }
	if (want(80)) { TEST_BEGIN(80); health("A"); conc_run(80, 0, 2, 60); health("B"); TEST_END(1); }
	if (want(81)) { TEST_BEGIN(81); health("A"); conc_run(81, 2, 2, 40); health("B"); TEST_END(1); }
	if (want(82)) { TEST_BEGIN(82); health("A"); conc_run(82, 0, 1, 60); health("B"); TEST_END(1); }
	if (want(83)) { TEST_BEGIN(83); health("A"); conc_run(83, 1, 1, 150); health("B"); TEST_END(1); }
	if (want(84)) { TEST_BEGIN(84); health("A"); conc_run(84, 0, 4, 40); health("B"); TEST_END(1); }
}

/* ============================ phase N8 (T85..T96) ============================== */
static void phaseN8(void)
{
	struct assign_fx f;
	struct xregs c;
	static const u32 dstv[4] = { 0x2d, 0x31, 0x3a, 0x3d };
	static const u32 sizes[4] = { 0x1000, 0x2000, 0x100, 0x10 };
	int i;
	char nm[48];

	if (test_id && (test_id < 85 || test_id > 96))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(85)) {
		TEST_BEGIN(85);
		health("A");
		one_smc("0403 a=2", 0x42000403, 2, 0, 0, 0, 0);
		one_smc("0403 x2=1", 0x42000403, 2, 1, 0, 0, f.extpa);
		one_smc("0403 x3=1", 0x42000403, 2, 0, 1, 0, f.extpa);
		one_smc("0403 x4=1", 0x42000403, 2, 0, 0, 1, f.extpa);
		one_smc("0403 x5=hyp", 0x42000403, 2, 0, 0, 0, 0x80000000ULL);
		one_smc("0403 x5=ext", 0x42000403, 2, 0, 0, 0, f.extpa);
		health("B");
		TEST_END(1);
	}
	if (want(86)) {
		TEST_BEGIN(86);
		health("A");
		one_smc("0c1d x2=1", 0x42000c1d, 1, 1, 0, 0, f.extpa);
		one_smc("0c1d x3=1", 0x42000c1d, 1, 0, 1, 0, f.extpa);
		one_smc("0c1d x4=1", 0x42000c1d, 1, 0, 0, 1, f.extpa);
		one_smc("0c1d x5=hyp", 0x42000c1d, 1, 0, 0, 0, 0x80000000ULL);
		one_smc("0c1d x5=ext", 0x42000c1d, 1, 0, 0, 0, f.extpa);
		health("B");
		TEST_END(1);
	}
	if (want(87)) {
		TEST_BEGIN(87);
		health("A");
		one_smc("0c1e x2=1", 0x42000c1e, 4, 1, 0, 0, f.extpa);
		one_smc("0c1e x3=1", 0x42000c1e, 4, 0, 1, 0, f.extpa);
		one_smc("0c1e x4=1", 0x42000c1e, 4, 0, 0, 1, f.extpa);
		one_smc("0c1e x5=hyp", 0x42000c1e, 4, 0, 0, 0, 0x80000000ULL);
		one_smc("0c1e x5=ext", 0x42000c1e, 4, 0, 0, 0, f.extpa);
		health("B");
		TEST_END(1);
	}
	if (want(88)) {
		TEST_BEGIN(88);
		health("A");
		one_smc("1907 x2=0", 0x42001907, 2, 0, 0, 0, f.extpa);
		one_smc("1907 x2=1", 0x42001907, 2, 1, 0, 0, f.extpa);
		one_smc("1907 x2=ext", 0x42001907, 2, f.extpa, 0, 0, f.extpa);
		one_smc("1907 x2=hyp", 0x42001907, 2, 0x80000000ULL, 0, 0, f.extpa);
		one_smc("1907 x3=1", 0x42001907, 2, 0, 1, 0, f.extpa);
		one_smc("1907 x5=hyp", 0x42001907, 2, 0, 0, 0, 0x80000000ULL);
		health("B");
		TEST_END(1);
	}
	if (want(89)) {
		TEST_BEGIN(89);
		health("A");
		one_smc("1906 x2=1", 0x42001906, 1, 1, 0, 0, f.extpa);
		one_smc("1906 x2=hyp", 0x42001906, 1, 0x80000000ULL, 0, 0, f.extpa);
		one_smc("1906 x3=1", 0x42001906, 1, 0, 1, 0, f.extpa);
		one_smc("1906 x5=hyp", 0x42001906, 1, 0, 0, 0, 0x80000000ULL);
		one_smc("1906 x5=ext", 0x42001906, 1, 0, 0, 0, f.extpa);
		health("B");
		TEST_END(1);
	}
	if (want(90)) {
		TEST_BEGIN(90);
		health("A");
		one_smc("1901 x2=1", 0x42001901, 0x43, 1, 0, 0, f.extpa);
		one_smc("1901 x2=ext", 0x42001901, 0x43, f.extpa, 0, 0, f.extpa);
		one_smc("1901 x2=hyp", 0x42001901, 0x43, 0x80000000ULL, 0, 0, f.extpa);
		one_smc("1901 x3=1", 0x42001901, 0x43, 0, 1, 0, f.extpa);
		one_smc("1901 x5=hyp", 0x42001901, 0x43, 0, 0, 0, 0x80000000ULL);
		one_smc("1901 x5=ext", 0x42001901, 0x43, 0, 0, 0, f.extpa);
		health("B");
		TEST_END(1);
	}
	if (want(91)) {
		TEST_BEGIN(91);
		health("A");
		s3d(&f, 0x2d, 7);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0x42000c16, 0x2117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d a=2117 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x5117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d a=5117 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x1115, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d a=1115 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x111f, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d a=111f -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 1, 0);
		EL2T("T%02d x6=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B");
		TEST_END(1);
	}
	if (want(92)) {
		static const u64 ep[5] = { 0xdead0000ULL, 0xfffff000ULL, 0x1000ULL, 0ULL, 0 };
		TEST_BEGIN(92);
		health("A");
		s3d(&f, 0x2d, 7);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		for (i = 0; i < 5; i++) {
			u64 x5 = (i == 4) ? f.extpa : ep[i];
			do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, x5, 0, 0);
			snprintf(nm, sizeof nm, "extpa v%llx", x5);
			EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, nm, c.x[0], c.x[1]);
		}
		health("B");
		TEST_END(1);
	}
	if (want(93)) {
		TEST_BEGIN(93);
		health("A");
		for (i = 0; i < 4; i++) {
			s3d(&f, dstv[i], i == 0 ? 0 : 7);
			snprintf(nm, sizeof nm, "3->%x p=%d", dstv[i], i == 0 ? 0 : 7);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(94)) {
		TEST_BEGIN(94);
		health("A");
		for (i = 0; i < 4; i++) {
			s3d(&f, 0x2d, 7);
			*(u64 *)(f.sg + 8) = sizes[i];
			snprintf(nm, sizeof nm, "3->2d sgsz=%x", sizes[i]);
			acall(&c, &f, nm, 16, 4, 24);
		}
		health("B");
		TEST_END(1);
	}
	if (want(95)) {
		TEST_BEGIN(95);
		health("A");
		sweep46(&f);
		health("B");
		TEST_END(1);
	}
	if (want(96)) {
		TEST_BEGIN(96);
		health("A");
		s3d(&f, 0x2d, 7);
		acall(&c, &f, "3->2d", 16, 4, 24);
		probeA(&f, "probeA 2d->3");
		one_smc("0403", 0x42000403, 2, 0, 0, 0, 0);
		health("B");
		TEST_END(1);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set N)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	phaseN1();
	phaseN2();
	phaseN3();
	phaseN4();
	phaseN5();
	phaseN6();
	phaseN7();
	phaseN8();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set N: qhee_hyp_assign deep tests, ownership, races)");
