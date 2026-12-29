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
 *                      (set Q: reserved-memory SG ownership/claim follow-up of set P.
 *                       T1 baseline, T2..12 single reserved SG + claim probe, T13..23
 *                       [mem0,X], T24..34 [mem0,X,mem1], T35..46 specials/follow-ups,
 *                       T47..56 reserved x dst 31/2a/3d, T57..62 claim sanity,
 *                       T63..66 TOCTOU, T67..72 concurrency (prealloc), T73..78 perm
 *                       variants, T79 ctx leak measure, T80..90 fast-SMC probes,
 *                       T91..96 fast EL2 PA probes (T96 known-hang last).)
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

/* ============================ set Q tests ======================================= */
/*
 * Set Q: follow-up of set P (see live/setP/analysis.md).
 * Set P found: 3SG [mem0, cpusys, mem1] -> x0=0 (mem0/mem1 moved), 2SG [mem0, cpusys] -> 0x19,
 * 2SG [mem0, trustui/oem] -> 0, all 2SG hyp/tz/cpusys -> 0x19, 3d is one-way.
 * Also concurrent 0c16 calls transiently return -12 (pool=2) and recover; and
 * ext_pa=0x8024aa54 (EL2 state PA) hangs EL2 while ext_pa=0x80000000 gives -6.
 *
 *  T1        baseline health + 3->2d/revert
 *  T2-T12    single reserved SG (src=3 -> dst=2d) + claim probe (2d->3 on the region)
 *  T13-T23   2SG [mem0, X] + mem0/X ownership probes
 *  T24-T34   3SG [mem0, X, mem1] + mem0/mem1/X ownership probes
 *  T35-T40   duplicate/order/multi-dst specials
 *  T41-T46   dup/size/3SG/4SG/2 reserved/3 mixed follow-ups
 *  T47-T56   single reserved SG with dst=31/2a/3d
 *  T57-T62   2d->3 sanity on reserved regions (expect fail)
 *  T63-T66   TOCTOU races
 *  T67-T72   concurrency with preallocated fixtures
 *  T73-T78   [mem0, X, mem1] perm/dst variants
 *  T79       leak measurement (0c08 #1/#2 + health)
 *  T80-T90   locked-state / fast SMC (bit31) probes
 *  T91-T96   fast-path EL2 PA probes (T96 known-hang ext_pa=0x8024aa54 last)
 */
#include <linux/kthread.h>
#include <linux/sched.h>

#define NPAGES 16

struct assign_fx {
	struct page *pg_sg, *pg_src, *pg_dst, *pg_ext;
	struct page *pg_mem[NPAGES];
	u8 *sg, *src, *dst;
	u64 *ext;
	u64 sgpa, srcpa, dstpa, extpa;
	u64 mempa[NPAGES];
};

static int assign_setup(struct assign_fx *f)
{
	int i;

	memset(f, 0, sizeof(*f));
	f->pg_sg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_src = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_dst = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_ext = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!f->pg_sg || !f->pg_src || !f->pg_dst || !f->pg_ext)
		return -ENOMEM;
	for (i = 0; i < NPAGES; i++) {
		f->pg_mem[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!f->pg_mem[i])
			return -ENOMEM;
	}
	f->sg = page_address(f->pg_sg);
	f->src = page_address(f->pg_src);
	f->dst = page_address(f->pg_dst);
	f->ext = page_address(f->pg_ext);
	f->sgpa = virt_to_phys(f->sg);
	f->srcpa = virt_to_phys(f->src);
	f->dstpa = virt_to_phys(f->dst);
	f->extpa = virt_to_phys(f->ext);
	for (i = 0; i < NPAGES; i++)
		f->mempa[i] = virt_to_phys(page_address(f->pg_mem[i]));
	return 0;
}

static void assign_reset(struct assign_fx *f)
{
	memset(f->sg, 0, PAGE_SIZE);
	memset(f->src, 0, PAGE_SIZE);
	memset(f->dst, 0, PAGE_SIZE);
	memset(f->ext, 0, PAGE_SIZE);
	*(u64 *)(f->sg + 0) = f->mempa[0];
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
	EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, what, c.x[0], c.x[1]);
}

static void dir1(struct assign_fx *f, struct xregs *c, const char *what, int p,
		 u32 srcv, u32 dstv, u32 perm)
{
	assign_reset(f);
	*(u64 *)(f->sg + 0) = f->mempa[p];
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = perm;
	assign_call(c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
	EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, what, c->x[0], c->x[1]);
}

static void fast_dir(struct assign_fx *f, struct xregs *c, const char *what, int p,
		     u32 srcv, u32 dstv, u32 perm)
{
	assign_reset(f);
	*(u64 *)(f->sg + 0) = f->mempa[p];
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = perm;
	f->ext[0] = 4;
	f->ext[1] = f->dstpa;
	f->ext[2] = 24;
	f->ext[3] = 0;
	do_smc(c, 0xC2000c16ULL, 0x1117, f->sgpa, 16, f->srcpa, f->extpa, 0, 0);
	EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, what, c->x[0], c->x[1]);
}

static void s3d_setup(struct assign_fx *f)
{
	assign_reset(f);
	*(u32 *)(f->src + 0) = 3;
	*(u32 *)(f->dst + 0) = 0x2d;
	*(u32 *)(f->dst + 4) = 7;
}

static void fast_call(struct xregs *c, struct assign_fx *f, u64 sg_pa, u64 sg_len,
		      u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len)
{
	f->ext[0] = src_len;
	f->ext[1] = dst_pa;
	f->ext[2] = dst_len;
	f->ext[3] = 0;
	do_smc(c, 0xC2000c16ULL, 0x1117, sg_pa, sg_len, src_pa, f->extpa, 0, 0);
}

static const u64 rstab[11][2] = {
	{ 0x80000000ULL, 0x1000ULL },  /* 0 hyp */
	{ 0x80e00000ULL, 0x1000ULL },  /* 1 cpusys */
	{ 0x824a0000ULL, 0x1000ULL },  /* 2 pvmfw */
	{ 0x81d00000ULL, 0x1000ULL },  /* 3 smem */
	{ 0x82600000ULL, 0x1000ULL },  /* 4 global-sync */
	{ 0x81c60000ULL, 0x1000ULL },  /* 5 aop-cmd-db */
	{ 0xd8000000ULL, 0x1000ULL },  /* 6 tz-merged */
	{ 0xf3800000ULL, 0x1000ULL },  /* 7 trust-ui */
	{ 0xf7c00000ULL, 0x1000ULL },  /* 8 oem-vm */
	{ 0xd7c00000ULL, 0x1000ULL },  /* 9 rmtfs */
	{ 0xd5100000ULL, 0x1000ULL },  /* 10 framebuffer */
};
static const char *const rname[11] = {
	"hyp", "cpusys", "pvmfw", "smem", "gsync", "aop", "tz", "trustui", "oem", "rmtfs", "fb"
};

static void claim(struct assign_fx *f, struct xregs *c, const char *what,
		  u64 base, u64 size, u32 srcv, u32 dstv)
{
	assign_reset(f);
	*(u64 *)(f->sg + 0) = base;
	*(u64 *)(f->sg + 8) = size;
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = 7;
	assign_call(c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
	EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, what, c->x[0], c->x[1]);
}

/* T2..T12: single reserved SG */
static void phaseQ1(void)
{
	struct assign_fx f;
	struct xregs c;
	int t;
	char nm[64];

	if (test_id && (test_id < 1 || test_id > 12))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(1)) {
		TEST_BEGIN(1); health("A");
		dir1(&f, &c, "base 3->2d p0", 0, 3, 0x2d, 7);
		dir1(&f, &c, "base 2d->3 p0", 0, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	for (t = 0; t < 11; t++) {
		int id = 2 + t;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A");
		snprintf(nm, sizeof nm, "single %s", rname[t]);
		claim(&f, &c, nm, rstab[t][0], rstab[t][1], 3, 0x2d);
		if (c.x[0] == 0) {
			snprintf(nm, sizeof nm, "claim 2d->3 %s", rname[t]);
			claim(&f, &c, nm, rstab[t][0], rstab[t][1], 0x2d, 3);
		}
		health("B"); TEST_END(1);
	}
}

/* T13..T23: [mem0, X] */
static void phaseQ2(void)
{
	struct assign_fx f;
	struct xregs c;
	int t;
	char nm[64];

	if (test_id && (test_id < 13 || test_id > 23))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (t = 0; t < 11; t++) {
		int id = 13 + t;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = rstab[t][0]; *(u64 *)(f.sg + 24) = rstab[t][1];
		snprintf(nm, sizeof nm, "2sg mem0+%s", rname[t]);
		acall(&c, &f, nm, 32, 4, 24);
		if (c.x[0] == 0) {
			dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
			snprintf(nm, sizeof nm, "claim 2d->3 %s", rname[t]);
			claim(&f, &c, nm, rstab[t][0], rstab[t][1], 0x2d, 3);
		} else {
			dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		}
		health("B"); TEST_END(1);
	}
}

/* T24..T34: [mem0, X, mem1] */
static void phaseQ3(void)
{
	struct assign_fx f;
	struct xregs c;
	int t;
	char nm[64];

	if (test_id && (test_id < 24 || test_id > 34))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (t = 0; t < 11; t++) {
		int id = 24 + t;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = rstab[t][0]; *(u64 *)(f.sg + 24) = rstab[t][1];
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		snprintf(nm, sizeof nm, "3sg mem0+%s+mem1", rname[t]);
		acall(&c, &f, nm, 48, 4, 24);
		if (c.x[0] == 0) {
			dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
			dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
			snprintf(nm, sizeof nm, "claim 2d->3 %s", rname[t]);
			claim(&f, &c, nm, rstab[t][0], rstab[t][1], 0x2d, 3);
		}
		health("B"); TEST_END(1);
	}
}

/* T35..T46 specials / follow-ups */
static void phaseQ4(void)
{
	struct assign_fx f;
	struct xregs c;

	if (test_id && (test_id < 35 || test_id > 46))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(35)) {
		TEST_BEGIN(35); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[0]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [m0,m0,m1]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(36)) {
		TEST_BEGIN(36); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[1]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[0]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [m0,m1,m0]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(37)) {
		TEST_BEGIN(37); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[1]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [m0,m1,m1]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(38)) {
		TEST_BEGIN(38); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = 0xf3800000ULL; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[0]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [trustui,m0,m1]", 48, 4, 24);
		claim(&f, &c, "claim 2d->3 trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(39)) {
		TEST_BEGIN(39); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x31; *(u32 *)(f.dst + 4) = 7;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0xf3800000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [m0,trustui,m1]->31", 48, 4, 24);
		dir1(&f, &c, "probe 31->3 p0", 0, 0x31, 3, 7);
		claim(&f, &c, "claim 31->3 trustui", 0xf3800000ULL, 0x1000, 0x31, 3);
		health("B"); TEST_END(1);
	}
	if (want(40)) {
		TEST_BEGIN(40); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7);
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0xf3800000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [m0,trustui,m1]->[2d,31]", 48, 4, 48);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 31->3 p0", 0, 0x31, 3, 7);
		claim(&f, &c, "claim 2d->3 trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		health("B"); TEST_END(1);
	}
	if (want(41)) {
		TEST_BEGIN(41); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[0]; *(u64 *)(f.sg + 24) = 0x1000;
		acall(&c, &f, "2sg dup", 32, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0 a", 0, 0x2d, 3, 7);
		dir1(&f, &c, "3->2d p0 again", 0, 3, 0x2d, 7);
		dir1(&f, &c, "probe 2d->3 p0 b", 0, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(42)) {
		TEST_BEGIN(42); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x2000;
		acall(&c, &f, "1sg size=2000", 16, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(43)) {
		TEST_BEGIN(43); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[1]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[2]; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [m0,m1,m2]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p2", 2, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(44)) {
		TEST_BEGIN(44); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0x80e00000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		*(u64 *)(f.sg + 48) = f.mempa[2]; *(u64 *)(f.sg + 56) = 0x1000;
		acall(&c, &f, "4sg [m0,cpusys,m1,m2]", 64, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p2", 2, 0x2d, 3, 7);
		claim(&f, &c, "claim 2d->3 cpusys", 0x80e00000ULL, 0x1000, 0x2d, 3);
		health("B"); TEST_END(1);
	}
	if (want(45)) {
		TEST_BEGIN(45); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = 0xf3800000ULL; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0xf7c00000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		acall(&c, &f, "2sg [trustui,oem]", 32, 4, 24);
		claim(&f, &c, "claim 2d->3 trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		claim(&f, &c, "claim 2d->3 oem", 0xf7c00000ULL, 0x1000, 0x2d, 3);
		health("B"); TEST_END(1);
	}
	if (want(46)) {
		TEST_BEGIN(46); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = 0xf3800000ULL; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0x80000000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = 0xf7c00000ULL; *(u64 *)(f.sg + 40) = 0x1000;
		acall(&c, &f, "3sg [trustui,hyp,oem]", 48, 4, 24);
		claim(&f, &c, "claim 2d->3 trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		claim(&f, &c, "claim 2d->3 hyp", 0x80000000ULL, 0x1000, 0x2d, 3);
		claim(&f, &c, "claim 2d->3 oem", 0xf7c00000ULL, 0x1000, 0x2d, 3);
		health("B"); TEST_END(1);
	}
}

/* T47..T62 */
static void phaseQ5(void)
{
	struct assign_fx f;
	struct xregs c;
	static const struct { int r; u32 dst; } tab[10] = {
		{ 7, 0x31 }, { 7, 0x2a }, { 7, 0x3d }, { 8, 0x31 }, { 8, 0x2a },
		{ 8, 0x3d }, { 0, 0x31 }, { 1, 0x2a }, { 2, 0x2d }, { 3, 0x2d },
	};
	int i;
	char nm[64];

	if (test_id && (test_id < 47 || test_id > 62))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (i = 0; i < 10; i++) {
		int id = 47 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A");
		snprintf(nm, sizeof nm, "single %s dst=%x", rname[tab[i].r], tab[i].dst);
		claim(&f, &c, nm, rstab[tab[i].r][0], rstab[tab[i].r][1], 3, tab[i].dst);
		if (c.x[0] == 0) {
			snprintf(nm, sizeof nm, "claim %x->3 %s", tab[i].dst, rname[tab[i].r]);
			claim(&f, &c, nm, rstab[tab[i].r][0], rstab[tab[i].r][1], tab[i].dst, 3);
		}
		health("B"); TEST_END(1);
	}
	if (want(57)) {
		TEST_BEGIN(57); health("A"); claim(&f, &c, "2d->3 trustui", 0xf3800000ULL, 0x1000, 0x2d, 3); health("B"); TEST_END(1);
	}
	if (want(58)) {
		TEST_BEGIN(58); health("A"); claim(&f, &c, "2d->3 oem", 0xf7c00000ULL, 0x1000, 0x2d, 3); health("B"); TEST_END(1);
	}
	if (want(59)) {
		TEST_BEGIN(59); health("A"); claim(&f, &c, "2d->3 cpusys", 0x80e00000ULL, 0x1000, 0x2d, 3); health("B"); TEST_END(1);
	}
	if (want(60)) {
		TEST_BEGIN(60); health("A"); claim(&f, &c, "2d->3 hyp", 0x80000000ULL, 0x1000, 0x2d, 3); health("B"); TEST_END(1);
	}
	if (want(61)) {
		TEST_BEGIN(61); health("A"); claim(&f, &c, "2d->3 tz", 0xd8000000ULL, 0x1000, 0x2d, 3); health("B"); TEST_END(1);
	}
	if (want(62)) {
		TEST_BEGIN(62); health("A"); claim(&f, &c, "2d->3 pvmfw", 0x824a0000ULL, 0x1000, 0x2d, 3); health("B"); TEST_END(1);
	}
}

/* T63..T66 race */
struct race_ctx {
	struct task_struct *tsk;
	int stop, has_src1, has_ext;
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
			if (nx == 0) { fx0 = c.x[0]; fx1 = c.x[1]; }
			nx++;
		}
		udelay(20);
	}
	WRITE_ONCE(r.stop, 1);
	kthread_stop(r.tsk);
	udelay(100);
	assign_reset(&f);
	*(u32 *)(f.src + 0) = 0x2d; *(u32 *)(f.dst + 0) = 3; *(u32 *)(f.dst + 4) = 7;
	assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
	snprintf(nm, sizeof nm, "race m%d it=%d ok=%llu e2=%llu ox=%llu flips=%llu", mode,
		 iters, n0, nm2, nx, r.flips);
	EL2T("T%02d %s", id, nm);
	EL2T("T%02d race odd x0=%llx x1=%llx ; probeA 2d->3 x0=%llx x1=%llx", id,
	     fx0, fx1, c.x[0], c.x[1]);
}

static void phaseQ6(void)
{
	if (test_id && (test_id < 63 || test_id > 66))
		return;
	if (want(63)) { TEST_BEGIN(63); health("A"); race_run(63, 0, 100); health("B"); TEST_END(1); }
	if (want(64)) { TEST_BEGIN(64); health("A"); race_run(64, 1, 100); health("B"); TEST_END(1); }
	if (want(65)) { TEST_BEGIN(65); health("A"); race_run(65, 5, 100); health("B"); TEST_END(1); }
	if (want(66)) { TEST_BEGIN(66); health("A"); race_run(66, 6, 100); health("B"); TEST_END(1); }
}

/* T67..T72 concurrency with preallocated fixtures */
struct conc_ctx2 {
	struct task_struct *tsk;
	struct assign_fx *f;
	int mode, iters;
	u64 n_ok, n_m2, n_x, fx0, fx1;
};

static int conc2_thread(void *arg)
{
	struct conc_ctx2 *w = arg;
	struct assign_fx *f = w->f;
	struct xregs c;
	int i;

	for (i = 0; i < w->iters; i++) {
		assign_reset(f);
		if (w->mode == 0) {
			*(u32 *)(f->src + 0) = 0x2d;
			*(u32 *)(f->dst + 0) = 3;
		} else {
			*(u32 *)(f->src + 0) = 3;
			*(u32 *)(f->dst + 0) = 0x2d;
		}
		assign_call(&c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
		if (c.x[0] == 0)
			w->n_ok++;
		else if (c.x[0] == (u64)-2)
			w->n_m2++;
		else {
			if (w->n_x == 0) { w->fx0 = c.x[0]; w->fx1 = c.x[1]; }
			w->n_x++;
		}
	}
	return 0;
}

static void conc2_run(int id, int n0, int n1, int iters)
{
	static struct assign_fx fx[4];
	struct conc_ctx2 w[4];
	int n = n0 + n1, i;

	if (n > 4)
		n = 4;
	memset(w, 0, sizeof(w));
	for (i = 0; i < n; i++)
		if (assign_setup(&fx[i])) {
			EL2T("T%02d conc2 setup fail %d", id, i);
			return;
		}
	for (i = 0; i < n; i++) {
		w[i].f = &fx[i];
		w[i].mode = (i < n0) ? 0 : 1;
		w[i].iters = iters;
		w[i].tsk = kthread_create(conc2_thread, &w[i], "el2c2");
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
		EL2T("T%02d conc2 m%d ok=%llu e2=%llu x=%llu fx0=%llx fx1=%llx", id,
		     w[i].mode, w[i].n_ok, w[i].n_m2, w[i].n_x, w[i].fx0, w[i].fx1);
	EL2T("T%02d conc2 done n0=%d n1=%d it=%d", id, n0, n1, iters);
}

static void phaseQ7(void)
{
	if (test_id && (test_id < 67 || test_id > 72))
		return;
	if (want(67)) { TEST_BEGIN(67); health("A"); conc2_run(67, 2, 0, 60); health("B"); TEST_END(1); }
	if (want(68)) { TEST_BEGIN(68); health("A"); conc2_run(68, 1, 1, 60); health("B"); TEST_END(1); }
	if (want(69)) { TEST_BEGIN(69); health("A"); conc2_run(69, 0, 2, 60); health("B"); TEST_END(1); }
	if (want(70)) { TEST_BEGIN(70); health("A"); conc2_run(70, 2, 2, 40); health("B"); TEST_END(1); }
	if (want(71)) { TEST_BEGIN(71); health("A"); conc2_run(71, 1, 1, 150); health("B"); TEST_END(1); }
	if (want(72)) { TEST_BEGIN(72); health("A"); conc2_run(72, 0, 4, 40); health("B"); TEST_END(1); }
}

/* T73..T78: [mem0, X, mem1] perm/dst variants */
static void phaseQ8(void)
{
	struct assign_fx f;
	struct xregs c;
	static const struct { int r; u32 perm; } tab[6] = {
		{ 7, 4 }, { 8, 4 }, { 0, 4 }, { 1, 0xff }, { 6, 0xff }, { 2, 7 },
	};
	int i;
	char nm[64];

	if (test_id && (test_id < 73 || test_id > 78))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (i = 0; i < 6; i++) {
		int id = 73 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u32 *)(f.dst + 4) = tab[i].perm;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = rstab[tab[i].r][0]; *(u64 *)(f.sg + 24) = rstab[tab[i].r][1];
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		snprintf(nm, sizeof nm, "3sg mem0+%s+mem1 p=%x", rname[tab[i].r], tab[i].perm);
		acall(&c, &f, nm, 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7);
		snprintf(nm, sizeof nm, "claim 2d->3 %s", rname[tab[i].r]);
		claim(&f, &c, nm, rstab[tab[i].r][0], rstab[tab[i].r][1], 0x2d, 3);
		health("B"); TEST_END(1);
	}
}

/* T79..T96 leak + fast SMC + fast EL2 PA */
static void phaseQ9(void)
{
	struct assign_fx f;
	struct xregs c;

	if (test_id && (test_id < 79 || test_id > 96))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(79)) {
		TEST_BEGIN(79); health("A");
		s3d_setup(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0x42000c08, 4, 0, 0, 0, f.extpa, 0, 0);
		EL2T("T%02d 0c08#1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("H1");
		dir1(&f, &c, "after#1 3->2d p0", 0, 3, 0x2d, 7);
		do_smc(&c, 0x42000c08, 4, 0, 0, 0, f.extpa, 0, 0);
		EL2T("T%02d 0c08#2 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("H2"); health("H3");
		TEST_END(1);
	}
	if (want(80)) {
		TEST_BEGIN(80); health("A");
		one_smc("normal 0403 a2", 0x42000403, 2, 0, 0, 0, f.extpa);
		dir1(&f, &c, "normal 3->2d p1", 1, 3, 0x2d, 7);
		fast_dir(&f, &c, "fast 3->2d p1", 1, 3, 0x2d, 7);
		fast_dir(&f, &c, "fast 2d->3 p1", 1, 0x2d, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(81)) {
		TEST_BEGIN(81); health("A");
		one_smc("fast 0403 a2", 0xC2000403ULL, 2, 0, 0, 0, f.extpa);
		one_smc("fast 0601 a1", 0xC2000601ULL, 1, 0, 0, 0, f.extpa);
		one_smc("fast 0c1d a1", 0xC2000c1dULL, 1, 0, 0, 0, f.extpa);
		one_smc("fast 0c1e a4", 0xC2000c1eULL, 4, 0, 0, 0, f.extpa);
		one_smc("fast 0c1c a0", 0xC2000c1cULL, 0, 0, 0, 0, f.extpa);
		health("B"); TEST_END(1);
	}
	if (want(82)) {
		TEST_BEGIN(82); health("A");
		one_smc("fast 0c18 a84", 0xC2000c18ULL, 0x84, 0, 0, 0, f.extpa);
		one_smc("fast 0c08 a4", 0xC2000c08ULL, 4, 0, 0, 0, f.extpa);
		one_smc("fast 1504 a0", 0xC2001504ULL, 0, 0, 0, 0, f.extpa);
		one_smc("fast 1802 a2", 0xC2001802ULL, 2, 0, 0, 0, f.extpa);
		one_smc("fast 1803 a3", 0xC2001803ULL, 3, 0, 0, 0, f.extpa);
		health("B"); TEST_END(1);
	}
	if (want(83)) {
		TEST_BEGIN(83); health("A");
		one_smc("fast 1901 a43", 0xC2001901ULL, 0x43, 0, 0, 0, f.extpa);
		one_smc("fast 1906 a1", 0xC2001906ULL, 1, 0, 0, 0, f.extpa);
		one_smc("fast 1907 a2", 0xC2001907ULL, 2, 0, 0, 0, f.extpa);
		one_smc("fast 0c1a a115", 0xC2000c1aULL, 0x115, 0, 0, 0, f.extpa);
		health("B"); TEST_END(1);
	}
	if (want(84)) {
		TEST_BEGIN(84); health("A");
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d hvc 6000 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		hvc_0x6001(&c, 0, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d hvc 6001 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		one_smc("4200ffff a0", 0x4200ffffULL, 0, 0, 0, 0, f.extpa);
		one_smc("80000000 a0", 0x80000000ULL, 0, 0, 0, 0, f.extpa);
		one_smc("02000000 a0", 0x02000000ULL, 0, 0, 0, 0, f.extpa);
		health("B"); TEST_END(1);
	}
	if (want(85)) {
		TEST_BEGIN(85); health("A");
		s3d_setup(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, 0, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast sgpa0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 0, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast sglen0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, 0, f.extpa, 0, 0);
		EL2T("T%02d fast srcpa0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		s3d_setup(&f);
		*(u64 *)(f.sg + 0) = f.mempa[3];
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 1;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast ext3=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, 0, 0, 0);
		EL2T("T%02d fast extpa0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
	if (want(86)) {
		TEST_BEGIN(86); health("A");
		s3d_setup(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 1, 1);
		EL2T("T%02d fast x6reg=1 x7reg=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		s3d_setup(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 1;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast ext3=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x2117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast arginfo2117 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1116, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast arginfo1116 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
	if (want(87)) {
		TEST_BEGIN(87); health("A");
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7); put_dst(&f, 2, 0x32, 7);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 72; f.ext[3] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d fast multi-dst [2d,31,32] -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		fast_dir(&f, &c, "fast 3->31 p2", 2, 3, 0x31, 7);
		health("B"); TEST_END(1);
	}
	if (want(88)) {
		TEST_BEGIN(88); health("A");
		fast_dir(&f, &c, "fast 3->3d p3", 3, 3, 0x3d, 7);
		fast_dir(&f, &c, "fast 3d->3 p3", 3, 0x3d, 3, 7);
		fast_dir(&f, &c, "fast 3->2a p4", 4, 3, 0x2a, 7);
		fast_dir(&f, &c, "fast 2a->3 p4", 4, 0x2a, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(89)) {
		TEST_BEGIN(89); health("A");
		fast_dir(&f, &c, "fast 3->32 p5", 5, 3, 0x32, 7);
		fast_dir(&f, &c, "fast 32->3 p5", 5, 0x32, 3, 7);
		fast_dir(&f, &c, "fast 3->34 p6", 6, 3, 0x34, 7);
		fast_dir(&f, &c, "fast 34->3 p6", 6, 0x34, 3, 7);
		health("B"); TEST_END(1);
	}
	if (want(90)) {
		TEST_BEGIN(90); health("A");
		one_smc("normal 0c1c a0", 0x42000c1cULL, 0, 0, 0, 0, f.extpa);
		one_smc("normal 0c1d a1", 0x42000c1dULL, 1, 0, 0, 0, f.extpa);
		one_smc("normal 0601 a1", 0x42000601ULL, 1, 0, 0, 0, f.extpa);
		dir1(&f, &c, "normal 3->2d p7", 7, 3, 0x2d, 7);
		health("B"); TEST_END(1);
	}
	if (want(91)) {
		TEST_BEGIN(91); health("A");
		s3d_setup(&f);
		fast_call(&c, &f, f.sgpa, 16, f.srcpa, 4, 0x80000000ULL, 24);
		EL2T("T%02d fast dstpa=80000000 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
	if (want(92)) {
		TEST_BEGIN(92); health("A");
		s3d_setup(&f);
		fast_call(&c, &f, f.sgpa, 16, 0x80000000ULL, 4, f.dstpa, 24);
		EL2T("T%02d fast srcpa=80000000 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
	if (want(93)) {
		TEST_BEGIN(93); health("A");
		s3d_setup(&f);
		fast_call(&c, &f, 0x80000000ULL, 16, f.srcpa, 4, f.dstpa, 24);
		EL2T("T%02d fast sgpa=80000000 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
	if (want(94)) {
		TEST_BEGIN(94); health("A");
		s3d_setup(&f);
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, 0x80000000ULL, 0, 0);
		EL2T("T%02d extpa=80000000 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
	if (want(95)) {
		TEST_BEGIN(95); health("A");
		one_smc("0403 a2", 0x42000403, 2, 0, 0, 0, 0);
		fast_dir(&f, &c, "final fast 3->2d p8", 8, 3, 0x2d, 7);
		fast_dir(&f, &c, "final fast 2d->3 p8", 8, 0x2d, 3, 7);
		dir1(&f, &c, "final normal 3->2d p8", 8, 3, 0x2d, 7);
		health("B"); TEST_END(1);
	}
	if (want(96)) {
		/* known-hang from set P: normal ext_pa=0x8024aa54; do it as the very last test */
		TEST_BEGIN(96); health("A");
		s3d_setup(&f);
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, 0x8024aa54ULL, 0, 0);
		EL2T("T%02d extpa=8024aa54 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B"); TEST_END(1);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set Q)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	phaseQ1();
	phaseQ2();
	phaseQ3();
	phaseQ4();
	phaseQ5();
	phaseQ6();
	phaseQ7();
	phaseQ8();
	phaseQ9();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set Q: reserved-memory SG ownership/claim probes, conc2, leak+fast SMC)");
