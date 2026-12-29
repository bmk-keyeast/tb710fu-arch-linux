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
 *                      (set S: ctx leak measurement + fast SMC (bit31) bypass probe.
 *                       T1 baseline, T2 leak (0c08#1/health/3->2d/0c08#2/health),
 *                       T3 normal vs fast assign after leak, T4..10 fast handlers,
 *                       T11..14 fast multi-dst/transfers/edges, T15..36 fast reserved
 *                       single + 3SG claim, T37..58 fast specials/perms/dst variants,
 *                       T59..62 fast 0c1e/0c1d/0c1c/args, T63..78 fast persistence/shapes,
 *                       T79..94 fast EL2 PA single probes, T95 final, T96 normal
 *                       ext_pa=0x8024aa54 known-hang last.)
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

/* ============================ set S tests ======================================= */
/*
 * Set S: ctx leak + fast SMC (bit31) bypass probe, no kthreads (set R T71 hit a
 * module kthread_stop use-after-free). Leak measurement is T2 (first real test).
 *
 *  T1        baseline health + 3->2d/revert
 *  T2        leak: 0c08#1 -> health -> 3->2d -> 0c08#2 -> health x2
 *  T3        after leak: normal vs fast 0c16 3->2d / 2d->3
 *  T4-T10    fast SMC handlers (0403, 0601, 0c1c/1d/1e, 0c18/0c08, 1504/1802/1803,
 *            1901/1906/1907/0c1a/0c1f, stubs, HVC, unknown fids, errors, arginfo)
 *  T11-T14   fast multi-dst / multi-src / 3d / 2a / transfer matrix / edges
 *  T15-T25   fast single reserved region x 11 + claim
 *  T26-T36   fast 3SG [mem0,X,mem1] x 11 + probes/claim
 *  T37-T42   fast specials (dup, [trustui,oem], [trustui,hyp,oem], multi-dst)
 *  T43-T58   fast perm / dst variants / 3SG perm variants
 *  T59-T62   fast 0c1e/0c1d/0c1c args
 *  T63-T66   fast persistent transfers on fresh pages
 *  T67-T74   fast shapes
 *  T75-T78   fast health + transfers
 *  T79-T95   fast EL2 PA single probes (ext, dst, src, sg) + zero-arg errors
 *  T96       normal ext_pa=0x8024aa54 (known hang) last
 */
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

static void fast_call(struct xregs *c, struct assign_fx *f, u64 sg_pa, u64 sg_len,
		      u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len)
{
	f->ext[0] = src_len;
	f->ext[1] = dst_pa;
	f->ext[2] = dst_len;
	f->ext[3] = 0;
	do_smc(c, 0xC2000c16ULL, 0x1117, sg_pa, sg_len, src_pa, f->extpa, 0, 0);
}

static void fcall(struct xregs *c, struct assign_fx *f, const char *what,
		  u64 sg_len, u64 src_len, u64 dst_len)
{
	fast_call(c, f, f->sgpa, sg_len, f->srcpa, src_len, f->dstpa, dst_len);
	EL2T("T%02d %s -> x0=%llx x1=%llx", g_id, what, c->x[0], c->x[1]);
}

static void health(const char *tag, u64 fid)
{
	struct xregs c;

	do_smc(&c, fid, 2, 0, 0, 0, 0, 0, 0);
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
		 u32 srcv, u32 dstv, u32 perm, int fast)
{
	assign_reset(f);
	*(u64 *)(f->sg + 0) = f->mempa[p];
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = perm;
	if (fast)
		fast_call(c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
	else
		assign_call(c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
	EL2T("T%02d %s%s -> x0=%llx x1=%llx", g_id, fast ? "F " : "N ", what,
	     c->x[0], c->x[1]);
}

static const u64 rstab[11][2] = {
	{ 0x80000000ULL, 0x1000ULL }, { 0x80e00000ULL, 0x1000ULL }, { 0x824a0000ULL, 0x1000ULL },
	{ 0x81d00000ULL, 0x1000ULL }, { 0x82600000ULL, 0x1000ULL }, { 0x81c60000ULL, 0x1000ULL },
	{ 0xd8000000ULL, 0x1000ULL }, { 0xf3800000ULL, 0x1000ULL }, { 0xf7c00000ULL, 0x1000ULL },
	{ 0xd7c00000ULL, 0x1000ULL }, { 0xd5100000ULL, 0x1000ULL },
};
static const char *const rname[11] = {
	"hyp", "cpusys", "pvmfw", "smem", "gsync", "aop", "tz", "trustui", "oem", "rmtfs", "fb"
};

static void claim_f(struct assign_fx *f, struct xregs *c, const char *what,
		    u64 base, u64 size, u32 srcv, u32 dstv)
{
	assign_reset(f);
	*(u64 *)(f->sg + 0) = base;
	*(u64 *)(f->sg + 8) = size;
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = 7;
	fast_call(c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
	EL2T("T%02d F %s -> x0=%llx x1=%llx", g_id, what, c->x[0], c->x[1]);
}

static void s3d_setup_f(struct assign_fx *f);

static void phaseS1(void)
{
	struct assign_fx f;
	struct xregs c;
	char nm[64];
	int i;

	if (test_id && (test_id < 1 || test_id > 14))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(1)) {
		TEST_BEGIN(1); health("A", 0x42000403);
		dir1(&f, &c, "3->2d p0", 0, 3, 0x2d, 7, 0);
		dir1(&f, &c, "2d->3 p0", 0, 0x2d, 3, 7, 0);
		health("B", 0x42000403); TEST_END(1);
	}
	if (want(2)) {
		TEST_BEGIN(2); health("A", 0x42000403);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0x42000c08, 4, 0, 0, 0, f.extpa, 0, 0);
		EL2T("T%02d 0c08#1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("H1", 0x42000403);
		dir1(&f, &c, "after#1 3->2d p0", 0, 3, 0x2d, 7, 0);
		do_smc(&c, 0x42000c08, 4, 0, 0, 0, f.extpa, 0, 0);
		EL2T("T%02d 0c08#2 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("H2", 0x42000403);
		health("H3", 0x42000403);
		TEST_END(1);
	}
	if (want(3)) {
		TEST_BEGIN(3); health("A", 0x42000403);
		one_smc("normal 0403 a2", 0x42000403, 2, 0, 0, 0, 0);
		dir1(&f, &c, "3->2d p1", 1, 3, 0x2d, 7, 0);
		dir1(&f, &c, "3->2d p1", 1, 3, 0x2d, 7, 1);
		dir1(&f, &c, "2d->3 p1", 1, 0x2d, 3, 7, 1);
		health("B", 0x42000403);
		health("Bf", 0xC2000403ULL);
		TEST_END(1);
	}
	if (want(4)) {
		TEST_BEGIN(4); health("A", 0xC2000403ULL);
		one_smc("F 0403 a2", 0xC2000403ULL, 2, 0, 0, 0, 0);
		one_smc("F 0601 a1", 0xC2000601ULL, 1, 0, 0, 0, 0);
		one_smc("F 0c1c a0", 0xC2000c1cULL, 0, 0, 0, 0, f.extpa);
		one_smc("F 0c1d a1", 0xC2000c1dULL, 1, 0, 0, 0, f.extpa);
		one_smc("F 0c1e a4", 0xC2000c1eULL, 4, 0, 0, 0, f.extpa);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(5)) {
		TEST_BEGIN(5); health("A", 0xC2000403ULL);
		one_smc("F 0c18 a84", 0xC2000c18ULL, 0x84, 0, 0, 0, f.extpa);
		one_smc("F 0c08 a4", 0xC2000c08ULL, 4, 0, 0, 0, f.extpa);
		one_smc("F 1504 a0", 0xC2001504ULL, 0, 0, 0, 0, f.extpa);
		one_smc("F 1802 a2", 0xC2001802ULL, 2, 0, 0, 0, f.extpa);
		one_smc("F 1803 a3", 0xC2001803ULL, 3, 0, 0, 0, f.extpa);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(6)) {
		TEST_BEGIN(6); health("A", 0xC2000403ULL);
		one_smc("F 1901 a43", 0xC2001901ULL, 0x43, 0, 0, 0, f.extpa);
		one_smc("F 1906 a1", 0xC2001906ULL, 1, 0, 0, 0, f.extpa);
		one_smc("F 1907 a2", 0xC2001907ULL, 2, 0, 0, 0, f.extpa);
		one_smc("F 0c1a a115", 0xC2000c1aULL, 0x115, 0, 0, 0, f.extpa);
		one_smc("F 0c1f a1", 0xC2000c1fULL, 1, 0, 0, 0, f.extpa);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(7)) {
		TEST_BEGIN(7); health("A", 0xC2000403ULL);
		one_smc("F 0c0f a1", 0xC2000c0fULL, 1, 0, 0, 0, f.extpa);
		one_smc("F 0c17 a225", 0xC2000c17ULL, 0x225, 0, 0, 0, f.extpa);
		one_smc("F 0c19 a5", 0xC2000c19ULL, 5, 0, 0, 0, f.extpa);
		one_smc("F 0c26 a22", 0xC2000c26ULL, 0x22, 0, 0, 0, f.extpa);
		one_smc("F 0a02 a22", 0xC2000a02ULL, 0x22, 0, 0, 0, f.extpa);
		one_smc("F 1506 a22200a", 0xC2001506ULL, 0x22200a, 0, 0, 0, f.extpa);
		one_smc("F 2201 a4", 0xC2002201ULL, 4, 0, 0, 0, f.extpa);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(8)) {
		TEST_BEGIN(8); health("A", 0xC2000403ULL);
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d hvc 6000 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		hvc_0x6001(&c, 0, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d hvc 6001 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		one_smc("F 4200ffff", 0xC200ffffULL, 0, 0, 0, 0, f.extpa);
		one_smc("F 80000000", 0x80000000ULL, 0, 0, 0, 0, f.extpa);
		one_smc("F 02000000", 0x02000000ULL, 0, 0, 0, 0, f.extpa);
		one_smc("N 0403 a2", 0x42000403ULL, 2, 0, 0, 0, 0);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(9)) {
		TEST_BEGIN(9); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, 0, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F sgpa0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 0, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F sglen0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, 0, f.extpa, 0, 0);
		EL2T("T%02d F srcpa0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 1;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F ext3=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		f.ext[3] = 0; f.ext[1] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F ext1=0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		f.ext[1] = f.dstpa; *(u32 *)(f.dst + 4) = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F perm0 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(10)) {
		TEST_BEGIN(10); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x2117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F arginfo2117 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1116, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F arginfo1116 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		do_smc(&c, 0xC2000c16ULL, 0x1110, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		EL2T("T%02d F arginfo1110 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24; f.ext[3] = 0;
		do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 1, 1);
		EL2T("T%02d F x6reg=1 x7reg=1 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(11)) {
		TEST_BEGIN(11); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		*(u64 *)(f.sg + 0) = f.mempa[0];
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7);
		fcall(&c, &f, "multi-dst [2d,31]", 16, 4, 48);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "probe 31->3 p0", 0, 0x31, 3, 7, 1);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		*(u64 *)(f.sg + 0) = f.mempa[1];
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7); put_dst(&f, 2, 0x32, 7);
		fcall(&c, &f, "multi-dst [2d,31,32]", 16, 4, 72);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(12)) {
		TEST_BEGIN(12); health("A", 0xC2000403ULL);
		dir1(&f, &c, "3->2d p0", 0, 3, 0x2d, 7, 1);
		dir1(&f, &c, "2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "3->2d p0 dup", 0, 3, 0x2d, 7, 1);
		dir1(&f, &c, "3->3d p1", 1, 3, 0x3d, 7, 1);
		dir1(&f, &c, "3d->3 p1", 1, 0x3d, 3, 7, 1);
		dir1(&f, &c, "3->2a p2", 2, 3, 0x2a, 7, 1);
		dir1(&f, &c, "2a->3 p2", 2, 0x2a, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(13)) {
		static const u32 vm[5] = { 0x31, 0x32, 0x34, 0x35, 0x3a };
		TEST_BEGIN(13); health("A", 0xC2000403ULL);
		for (i = 0; i < 5; i++) {
			snprintf(nm, sizeof nm, "3->%x p7", vm[i]);
			dir1(&f, &c, nm, i, 3, vm[i], 7, 1);
			dir1(&f, &c, "revert->3", i, vm[i], 3, 7, 1);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(14)) {
		static const u32 dv[9] = { 0x0, 0x1, 0x2, 0x4, 0x5, 0x3e, 0x36, 0x37, 0x2b };
		TEST_BEGIN(14); health("A", 0xC2000403ULL);
		for (i = 0; i < 9; i++) {
			snprintf(nm, sizeof nm, "3->%x p7", dv[i]);
			dir1(&f, &c, nm, i, 3, dv[i], 7, 1);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
}

static void phaseS2(void)
{
	struct assign_fx f;
	struct xregs c;
	char nm[64];
	int t;

	if (test_id && (test_id < 15 || test_id > 36))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	/* T15..T25: single reserved region */
	for (t = 0; t < 11; t++) {
		int id = 15 + t;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A", 0xC2000403ULL);
		snprintf(nm, sizeof nm, "single %s", rname[t]);
		claim_f(&f, &c, nm, rstab[t][0], rstab[t][1], 3, 0x2d);
		if (c.x[0] == 0) {
			snprintf(nm, sizeof nm, "claim 2d->3 %s", rname[t]);
			claim_f(&f, &c, nm, rstab[t][0], rstab[t][1], 0x2d, 3);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	/* T26..T36: 3SG [mem0, X, mem1] */
	for (t = 0; t < 11; t++) {
		int id = 26 + t;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = rstab[t][0]; *(u64 *)(f.sg + 24) = rstab[t][1];
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		snprintf(nm, sizeof nm, "3sg mem0+%s+mem1", rname[t]);
		fcall(&c, &f, nm, 48, 4, 24);
		if (c.x[0] == 0) {
			dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
			dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7, 1);
			snprintf(nm, sizeof nm, "claim 2d->3 %s", rname[t]);
			claim_f(&f, &c, nm, rstab[t][0], rstab[t][1], 0x2d, 3);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
}

static void phaseS3(void)
{
	struct assign_fx f;
	struct xregs c;
	static const u32 perms[4] = { 4, 0xff, 0, 8 };
	static const struct { int r; u32 dst; } dtab[6] = {
		{ 7, 0x31 }, { 7, 0x2a }, { 8, 0x3d }, { 0, 0x31 }, { 3, 2 }, { 5, 2 },
	};
	int i;
	char nm[64];

	if (test_id && (test_id < 37 || test_id > 78))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (want(37)) {
		TEST_BEGIN(37); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[1]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[0]; *(u64 *)(f.sg + 40) = 0x1000;
		fcall(&c, &f, "3sg [m0,m1,m0]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(38)) {
		TEST_BEGIN(38); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[0]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		fcall(&c, &f, "3sg [m0,m0,m1]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(39)) {
		TEST_BEGIN(39); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = 0xf3800000ULL; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0xf7c00000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		fcall(&c, &f, "2sg [trustui,oem]", 32, 4, 24);
		claim_f(&f, &c, "claim trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		claim_f(&f, &c, "claim oem", 0xf7c00000ULL, 0x1000, 0x2d, 3);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(40)) {
		TEST_BEGIN(40); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = 0xf3800000ULL; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0x80000000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = 0xf7c00000ULL; *(u64 *)(f.sg + 40) = 0x1000;
		fcall(&c, &f, "3sg [trustui,hyp,oem]", 48, 4, 24);
		claim_f(&f, &c, "claim trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		claim_f(&f, &c, "claim oem", 0xf7c00000ULL, 0x1000, 0x2d, 3);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(41)) {
		TEST_BEGIN(41); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7);
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0xf3800000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		fcall(&c, &f, "3sg [m0,trustui,m1]->[2d,31]", 48, 4, 48);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		claim_f(&f, &c, "claim trustui", 0xf3800000ULL, 0x1000, 0x2d, 3);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(42)) {
		TEST_BEGIN(42); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x31; *(u32 *)(f.dst + 4) = 7;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = 0xf3800000ULL; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
		fcall(&c, &f, "3sg [m0,trustui,m1]->31", 48, 4, 24);
		dir1(&f, &c, "probe 31->3 p0", 0, 0x31, 3, 7, 1);
		claim_f(&f, &c, "claim 31->3 trustui", 0xf3800000ULL, 0x1000, 0x31, 3);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	/* T43..T46 fast perms on ordinary page */
	for (i = 0; i < 4; i++) {
		int id = 43 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A", 0xC2000403ULL);
		snprintf(nm, sizeof nm, "p=%u 3->2d", perms[i]);
		dir1(&f, &c, nm, i, 3, 0x2d, perms[i], 1);
		if (c.x[0] == 0)
			dir1(&f, &c, "revert 2d->3", i, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	/* T47..T52 fast single reserved dst variants */
	for (i = 0; i < 6; i++) {
		int id = 47 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A", 0xC2000403ULL);
		snprintf(nm, sizeof nm, "single %s dst=%x", rname[dtab[i].r], dtab[i].dst);
		claim_f(&f, &c, nm, rstab[dtab[i].r][0], rstab[dtab[i].r][1], 3, dtab[i].dst);
		if (c.x[0] == 0) {
			snprintf(nm, sizeof nm, "claim %x->3 %s", dtab[i].dst, rname[dtab[i].r]);
			claim_f(&f, &c, nm, rstab[dtab[i].r][0], rstab[dtab[i].r][1], dtab[i].dst, 3);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	/* T53..T58 fast 3SG perm variants */
	{
		static const struct { int r; u32 perm; } ptab[6] = {
			{ 7, 4 }, { 7, 0xff }, { 8, 4 }, { 0, 7 }, { 1, 0xff }, { 6, 0xff },
		};
		for (i = 0; i < 6; i++) {
			int id = 53 + i;

			if (!want(id))
				continue;
			TEST_BEGIN(id); health("A", 0xC2000403ULL);
			assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
			*(u32 *)(f.dst + 4) = ptab[i].perm;
			*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
			*(u64 *)(f.sg + 16) = rstab[ptab[i].r][0]; *(u64 *)(f.sg + 24) = rstab[ptab[i].r][1];
			*(u64 *)(f.sg + 32) = f.mempa[1]; *(u64 *)(f.sg + 40) = 0x1000;
			snprintf(nm, sizeof nm, "3sg mem0+%s+mem1 p=%x", rname[ptab[i].r], ptab[i].perm);
			fcall(&c, &f, nm, 48, 4, 24);
			claim_f(&f, &c, "claim 2d->3 X", rstab[ptab[i].r][0], rstab[ptab[i].r][1], 0x2d, 3);
			health("B", 0xC2000403ULL); TEST_END(1);
		}
	}
	if (want(59)) {
		TEST_BEGIN(59); health("A", 0xC2000403ULL);
		one_smc("F 0c1e a4 x5=ext", 0xC2000c1eULL, 4, 0, 0, 0, f.extpa);
		one_smc("F 0c1d a1 x5=ext", 0xC2000c1dULL, 1, 0, 0, 0, f.extpa);
		one_smc("F 0c1c a0 x5=ext", 0xC2000c1cULL, 0, 0, 0, 0, f.extpa);
		one_smc("F 0c1c a0 x2=1", 0xC2000c1cULL, 0, 1, 0, 0, f.extpa);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(60)) {
		TEST_BEGIN(60); health("A", 0xC2000403ULL);
		one_smc("F 0601 a1 x2=1", 0xC2000601ULL, 1, 1, 0, 0, 0);
		one_smc("F 0403 a2 x2=1", 0xC2000403ULL, 2, 1, 0, 0, 0);
		one_smc("F 0403 a2 x3=1", 0xC2000403ULL, 2, 0, 1, 0, 0);
		one_smc("F 1504 a0 x2=1", 0xC2001504ULL, 0, 1, 0, 0, 0);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(61)) {
		TEST_BEGIN(61); health("A", 0xC2000403ULL);
		one_smc("N 0601 a1", 0x42000601ULL, 1, 0, 0, 0, 0);
		one_smc("N 0c1d a1", 0x42000c1dULL, 1, 0, 0, 0, f.extpa);
		one_smc("N 0c1e a4", 0x42000c1eULL, 4, 0, 0, 0, f.extpa);
		one_smc("N 0c1c a0", 0x42000c1cULL, 0, 0, 0, 0, f.extpa);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(62)) {
		TEST_BEGIN(62); health("A", 0xC2000403ULL);
		one_smc("F 0c16 a=1117 x5=ext", 0xC2000c16ULL, 0x1117, 0, 0, 0, f.extpa);
		one_smc("F 0c16 a=1117 all0", 0xC2000c16ULL, 0x1117, 0, 0, 0, 0);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(63)) {
		TEST_BEGIN(63); health("A", 0xC2000403ULL);
		dir1(&f, &c, "3->2d p0", 0, 3, 0x2d, 7, 1);
		dir1(&f, &c, "2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "3->2d p0 again", 0, 3, 0x2d, 7, 1);
		dir1(&f, &c, "3->2d p1", 1, 3, 0x2d, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(64)) {
		TEST_BEGIN(64); health("A", 0xC2000403ULL);
		dir1(&f, &c, "3->31 p0", 0, 3, 0x31, 7, 1);
		dir1(&f, &c, "31->3 p0", 0, 0x31, 3, 7, 1);
		dir1(&f, &c, "3->2d p1", 1, 3, 0x2d, 7, 1);
		dir1(&f, &c, "2d->31 p1", 1, 0x2d, 0x31, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(65)) {
		TEST_BEGIN(65); health("A", 0xC2000403ULL);
		dir1(&f, &c, "3->2d p0", 0, 3, 0x2d, 7, 1);
		dir1(&f, &c, "2d->3 p0", 0, 0x2d, 3, 7, 1);
		health("M", 0x42000403);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(66)) {
		TEST_BEGIN(66); health("A", 0xC2000403ULL);
		for (i = 0; i < 6; i++)
			dir1(&f, &c, "3->2d loop", i, 3, 0x2d, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(67)) {
		TEST_BEGIN(67); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		put_dst(&f, 0, 0x2d, 7); put_dst(&f, 1, 0x31, 7);
		fcall(&c, &f, "multi-dst [2d,31] p0", 16, 4, 48);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "probe 31->3 p0", 0, 0x31, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(68)) {
		TEST_BEGIN(68); health("A", 0xC2000403ULL);
		s3d_setup_f(&f);
		for (i = 0; i < 16; i++) put_dst(&f, i, 0x2d, 7);
		fcall(&c, &f, "dst16 all2d", 16, 4, 0x180);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(69)) {
		TEST_BEGIN(69); health("A", 0xC2000403ULL);
		s3d_setup_f(&f);
		for (i = 0; i < 62; i++) put_dst(&f, i, 0x2d, 7);
		fcall(&c, &f, "dst62 all2d", 16, 4, 0x5d0);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(70)) {
		TEST_BEGIN(70); health("A", 0xC2000403ULL);
		s3d_setup_f(&f);
		for (i = 0; i < 33; i++) {
			*(u64 *)(f.sg + i * 16 + 0) = f.mempa[0];
			*(u64 *)(f.sg + i * 16 + 8) = 0x1000;
		}
		fcall(&c, &f, "33sg", 0x210, 4, 24);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(71)) {
		TEST_BEGIN(71); health("A", 0xC2000403ULL);
		s3d_setup_f(&f); *(u64 *)(f.sg + 0) = 0;
		fcall(&c, &f, "sg addr=0", 16, 4, 24);
		s3d_setup_f(&f); *(u64 *)(f.sg + 0) = f.mempa[0] + 0x100;
		fcall(&c, &f, "sg addr unalign", 16, 4, 24);
		s3d_setup_f(&f); *(u64 *)(f.sg + 8) = 0;
		fcall(&c, &f, "sg size=0", 16, 4, 24);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(72)) {
		TEST_BEGIN(72); health("A", 0xC2000403ULL);
		s3d_setup_f(&f);
		for (i = 0; i < 32; i++) {
			*(u64 *)(f.sg + i * 16 + 0) = f.mempa[0];
			*(u64 *)(f.sg + i * 16 + 8) = 0x1000;
		}
		fcall(&c, &f, "32sg", 0x200, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(73)) {
		TEST_BEGIN(73); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[0]; *(u64 *)(f.sg + 24) = 0x1000;
		fcall(&c, &f, "2sg dup", 32, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(74)) {
		TEST_BEGIN(74); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d; *(u32 *)(f.dst + 0) = 0x2d;
		fcall(&c, &f, "src[3,2d]->2d", 16, 8, 24);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(75)) {
		TEST_BEGIN(75); health("A", 0xC2000403ULL);
		health("1", 0xC2000403ULL);
		health("2", 0xC2000403ULL);
		health("3", 0xC2000403ULL);
		health("4", 0xC2000403ULL);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(76)) {
		TEST_BEGIN(76); health("A", 0xC2000403ULL);
		for (i = 0; i < 4; i++) {
			dir1(&f, &c, "3->2d", i, 3, 0x2d, 7, 1);
			dir1(&f, &c, "2d->3", i, 0x2d, 3, 7, 1);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(77)) {
		TEST_BEGIN(77); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d; *(u32 *)(f.dst + 0) = 3;
		fcall(&c, &f, "src[3,2d]->3", 16, 8, 24);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d; *(u32 *)(f.dst + 0) = 0x2d;
		fcall(&c, &f, "src[3,2d]->2d", 16, 8, 24);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(78)) {
		TEST_BEGIN(78); health("A", 0xC2000403ULL);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		*(u64 *)(f.sg + 0) = f.mempa[0]; *(u64 *)(f.sg + 8) = 0x1000;
		*(u64 *)(f.sg + 16) = f.mempa[1]; *(u64 *)(f.sg + 24) = 0x1000;
		*(u64 *)(f.sg + 32) = f.mempa[2]; *(u64 *)(f.sg + 40) = 0x1000;
		fcall(&c, &f, "3sg [m0,m1,m2]", 48, 4, 24);
		dir1(&f, &c, "probe 2d->3 p0", 0, 0x2d, 3, 7, 1);
		dir1(&f, &c, "probe 2d->3 p1", 1, 0x2d, 3, 7, 1);
		dir1(&f, &c, "probe 2d->3 p2", 2, 0x2d, 3, 7, 1);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
}

/* s3d setup for fast calls */
static void s3d_setup_f(struct assign_fx *f)
{
	assign_reset(f);
	*(u32 *)(f->src + 0) = 3;
	*(u32 *)(f->dst + 0) = 0x2d;
	*(u32 *)(f->dst + 4) = 7;
}

static void phaseS4(void)
{
	struct assign_fx f;
	struct xregs c;
	static const u64 pa[16] = {
		0x80000000ULL, 0x8024aa54ULL, 0x80249e88ULL, 0x0ULL,
		0x80000000ULL, 0x8024aa54ULL, 0x80249e88ULL, 0x0ULL,
		0x80000000ULL, 0x8024aa54ULL, 0x0ULL, 0x1000ULL,
		0x80000000ULL, 0x8024aa54ULL, 0x0ULL, 0x1000ULL,
	};
	/* T79..T90: ext(0-3), dst(4-7), src(8-11), sg(12-15) via fast */
	int t;

	if (test_id && (test_id < 79 || test_id > 96))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (t = 0; t < 16; t++) {
		int id = 79 + t;
		u64 v = pa[t];

		if (!want(id))
			continue;
		TEST_BEGIN(id); health("A", 0xC2000403ULL);
		s3d_setup_f(&f);
		if (t < 4) {
			do_smc(&c, 0xC2000c16ULL, 0x1117, f.sgpa, 16, f.srcpa, v, 0, 0);
			EL2T("T%02d F extpa=%llx -> x0=%llx x1=%llx", g_id, v, c.x[0], c.x[1]);
		} else if (t < 8) {
			fast_call(&c, &f, f.sgpa, 16, f.srcpa, 4, v, 24);
			EL2T("T%02d F dstpa=%llx -> x0=%llx x1=%llx", g_id, v, c.x[0], c.x[1]);
		} else if (t < 12) {
			fast_call(&c, &f, f.sgpa, 16, v, 4, f.dstpa, 24);
			EL2T("T%02d F srcpa=%llx -> x0=%llx x1=%llx", g_id, v, c.x[0], c.x[1]);
		} else {
			fast_call(&c, &f, v, 16, f.srcpa, 4, f.dstpa, 24);
			EL2T("T%02d F sgpa=%llx -> x0=%llx x1=%llx", g_id, v, c.x[0], c.x[1]);
		}
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(95)) {
		TEST_BEGIN(95); health("A", 0xC2000403ULL);
		dir1(&f, &c, "final 3->2d p8", 8, 3, 0x2d, 7, 1);
		dir1(&f, &c, "final 2d->3 p8", 8, 0x2d, 3, 7, 1);
		one_smc("N 0403 a2", 0x42000403ULL, 2, 0, 0, 0, 0);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
	if (want(96)) {
		TEST_BEGIN(96); health("A", 0xC2000403ULL);
		s3d_setup_f(&f);
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, 0x8024aa54ULL, 0, 0);
		EL2T("T%02d N extpa=8024aa54 -> x0=%llx x1=%llx", g_id, c.x[0], c.x[1]);
		health("B", 0xC2000403ULL); TEST_END(1);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set S)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	phaseS1();
	phaseS2();
	phaseS3();
	phaseS4();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set S: ctx leak measurement + fast SMC bit31 bypass probes)");
