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
 *                      (set W: 1506 SMMU paravirt attach ABI probes. T1 health,
 *                       T2 HVC, T3-T6 SID scan 0..0xffff (op0), T7 SMMU/TBU base
 *                       keys, T8 safe-SID attach, T9 EL2-PA mapping-check gate,
 *                       T93 final health, T94-T96 op4 ALL_S1_BYPASS ubwcp/kgsl/apps.)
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

/* ============================ set W tests ======================================= */
/*
 * Set W: QHEE 0x02001506 (SVC_SMMU_PROGRAM cmd 6) SMMU paravirt syscall probes
 * with the real ABI recovered from qcom-scm.ko (sm8650):
 *   qcom_scm_paravirt_smmu_attach(sid, asid, ste_pa, ste_size, cd_pa, cd_size)
 *   qcom_scm_paravirt_tlb_inv(asid, sid) -> op 2
 *   qcom_scm_paravirt_smmu_detach(sid)   -> op 1
 * SMC layout: fid=0x42001506, x1=0x22200a (10 args), x2=args[0] (op),
 * x3=args[1] (sid), x4=args[2] (asid), x5=phys(ctx[0..6]=args[3..9]).
 * Attach args: [0]=0, [1]=sid, [2]=asid, [3]=0, [4]=ste_pa, [5]=ste_size,
 * [6]=cd_pa, [7]=cd_size, [8]=[9]=0. Handler result status -> guest x1.
 *
 * T1  health 0403
 * T2  HVC 0x6000 identify
 * T3-T6  op0 SID scan 0..0xffff in 0x4000 chunks (ste/cd=0 so handler stops
 *        before SMMU programming; x1=4 table miss, 1 device lookup fail,
 *        3 device ok then null-buffer check)
 * T7  op0 with SMMU/TBU base addresses as key (if table keyed by address)
 * T8  safe SIDs {0x540 sdhci-disabled, 0x400 iommu-test, 0x7 kgsl-test}:
 *     null check, then attach with owned pages if any hits
 * T9  first SID hit in 0..0x1fff: attach with EL2 PA (0x80000000/0x80002000)
 *     and owned-ste + EL2-cd (must fail mapping check before any SMMU write)
 * T93 final health + 2201(0,0) + HVC identify
 * T94 op4 (ALL_S1_BYPASS) arg1=0x179a0000 (ubwcp-smmu base)
 * T95 op4 arg1=0x3da0000  (kgsl-smmu base)
 * T96 op4 arg1=0x15000000 (apps-smmu base)   [last: may reprogram SMMU]
 */
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/sched.h>

static void w_log(struct xregs *c, const char *tag, u64 a0, u64 a1, u64 a2, u64 a3)
{
	EL2T("T%02d %s a=%llx,%llx,%llx,%llx -> x0=%llx x1=%llx x2=%llx x3=%llx",
	     g_id, tag, a0, a1, a2, a3,
	     (unsigned long long)c->x[0], (unsigned long long)c->x[1],
	     (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
}

struct wseg { u32 s, e, st; };

static void w_scan_sid(u32 lo, u32 hi)
{
	struct xregs c;
	struct page *pg;
	u64 *ctx;
	u64 pa;
	u32 sid, hits = 0, nseg = 0, nfirst = 0;
	u32 first_sid[4], first_st[4];
	struct wseg seg[4];
	bool open = false;
	u32 seg_s = 0, seg_e = 0, seg_st = 0;

	pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pg) {
		EL2T("T%02d alloc_page failed", g_id);
		return;
	}
	ctx = page_address(pg);
	__builtin_memset(ctx, 0, PAGE_SIZE);
	pa = virt_to_phys(ctx);
	for (sid = lo; ; sid++) {
		u32 st;

		do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, sid, 0, pa, 0, 0);
		st = (u32)c.x[1];
		if (st != 4) {
			hits++;
			if (nfirst < 4) {
				first_sid[nfirst] = sid;
				first_st[nfirst] = st;
				nfirst++;
			}
			if (!open) {
				open = true;
				seg_s = sid;
				seg_st = st;
			} else if (seg_st != st) {
				if (nseg < 4) {
					seg[nseg].s = seg_s;
					seg[nseg].e = sid - 1;
					seg[nseg].st = seg_st;
					nseg++;
				}
				seg_s = sid;
				seg_st = st;
			}
			seg_e = sid;
		} else if (open) {
			if (nseg < 4) {
				seg[nseg].s = seg_s;
				seg[nseg].e = seg_e;
				seg[nseg].st = seg_st;
				nseg++;
			}
			open = false;
		}
		if (sid == hi)
			break;
		if ((sid & 0xfff) == 0xfff)
			cond_resched();
	}
	if (open && nseg < 4) {
		seg[nseg].s = seg_s;
		seg[nseg].e = seg_e;
		seg[nseg].st = seg_st;
		nseg++;
	}
	EL2T("T%02d scan %04x..%04x hits=%u segs=%u", g_id, lo, hi, hits, nseg);
	{
		int i;

		for (i = 0; i < nfirst; i++)
			EL2T("T%02d hit sid=%x st=%x", g_id, first_sid[i], first_st[i]);
		for (i = 0; i < nseg; i++)
			EL2T("T%02d seg %x..%x st=%x", g_id, seg[i].s, seg[i].e, seg[i].st);
	}
	__free_page(pg);
}

static void phaseW1(void)
{
	struct xregs c;
	struct page *pg = NULL;
	u64 *ctx;
	u64 pa;
	int i;

	if (test_id && (test_id < 1 || test_id > 9))
		return;

	if (want(1)) {
		TEST_BEGIN(1);
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d health -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(2)) {
		TEST_BEGIN(2);
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d HVC 6000 -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(3)) { TEST_BEGIN(3); w_scan_sid(0x0000, 0x3fff); TEST_END(1); }
	if (want(4)) { TEST_BEGIN(4); w_scan_sid(0x4000, 0x7fff); TEST_END(1); }
	if (want(5)) { TEST_BEGIN(5); w_scan_sid(0x8000, 0xbfff); TEST_END(1); }
	if (want(6)) { TEST_BEGIN(6); w_scan_sid(0xc000, 0xffff); TEST_END(1); }
	if (want(7)) {
		static const u64 keys[8] = {
			0x15000000ULL, 0x3da0000ULL, 0x179a0000ULL, 0x151fe000ULL,
			0x3de6000ULL, 0x179e8000ULL, 0xdeadbeefULL, 0xffffffffULL
		};

		TEST_BEGIN(7);
		pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (pg) {
			ctx = page_address(pg);
			__builtin_memset(ctx, 0, PAGE_SIZE);
			pa = virt_to_phys(ctx);
			for (i = 0; i < 8; i++) {
				do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, keys[i], 0, pa, 0, 0);
				EL2T("T%02d key=%llx -> x0=%llx x1=%llx", g_id,
				     (unsigned long long)keys[i],
				     (unsigned long long)c.x[0],
				     (unsigned long long)c.x[1]);
			}
			__free_page(pg);
			pg = NULL;
		}
		TEST_END(1);
	}
	if (want(8)) {
		static const u32 sids[3] = { 0x540, 0x400, 0x7 };
		struct page *pctx = NULL, *pst = NULL, *pcd = NULL;
		u64 *ct, *stp, *cdp;
		u64 hit_sid = ~0ULL;
		int hit = -1;

		TEST_BEGIN(8);
		pctx = alloc_page(GFP_KERNEL | __GFP_ZERO);
		pst = alloc_page(GFP_KERNEL | __GFP_ZERO);
		pcd = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!pctx || !pst || !pcd) {
			EL2T("T%02d alloc fail", g_id);
			goto t8_end;
		}
		ct = page_address(pctx);
		stp = page_address(pst);
		cdp = page_address(pcd);
		__builtin_memset(ct, 0, PAGE_SIZE);
		__builtin_memset(stp, 0, PAGE_SIZE);
		__builtin_memset(cdp, 0, PAGE_SIZE);
		pa = virt_to_phys(ct);
		for (i = 0; i < 3; i++) {
			do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, sids[i], 0, pa, 0, 0);
			EL2T("T%02d chk sid=%x -> x0=%llx x1=%llx", g_id, sids[i],
			     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
			if (c.x[1] != 4 && hit < 0) {
				hit = i;
				hit_sid = sids[i];
			}
		}
		if (hit >= 0) {
			ct[0] = 0;
			ct[1] = virt_to_phys(stp);
			ct[2] = 0x40;
			ct[3] = virt_to_phys(cdp);
			ct[4] = 0x40;
			ct[5] = 0;
			ct[6] = 0;
			state_paint(PH_PRE, g_id);
			dsb(sy);
			do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, hit_sid, 0x1234,
			       virt_to_phys(ct), 0, 0);
			EL2T("T%02d attach sid=%llx -> x0=%llx x1=%llx x2=%llx x3=%llx", g_id,
			     (unsigned long long)hit_sid, (unsigned long long)c.x[0],
			     (unsigned long long)c.x[1], (unsigned long long)c.x[2],
			     (unsigned long long)c.x[3]);
			EL2T("T%02d ste=%llx,%llx cd=%llx,%llx", g_id,
			     (unsigned long long)stp[0], (unsigned long long)stp[1],
			     (unsigned long long)cdp[0], (unsigned long long)cdp[1]);
		} else {
			EL2T("T%02d no safe sid hit", g_id);
		}
t8_end:
		if (pctx) __free_page(pctx);
		if (pst) __free_page(pst);
		if (pcd) __free_page(pcd);
		TEST_END(1);
	}
	if (want(9)) {
		struct page *pctx = NULL, *pst = NULL;
		u64 *ct, *stp;
		u64 pa2;
		u32 sid;
		int found = 0;

		TEST_BEGIN(9);
		pctx = alloc_page(GFP_KERNEL | __GFP_ZERO);
		pst = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!pctx || !pst) {
			EL2T("T%02d alloc fail", g_id);
			goto t9_end;
		}
		ct = page_address(pctx);
		stp = page_address(pst);
		__builtin_memset(ct, 0, PAGE_SIZE);
		__builtin_memset(stp, 0, PAGE_SIZE);
		pa = virt_to_phys(ct);
		pa2 = virt_to_phys(stp);
		for (sid = 0; sid <= 0x1fff; sid++) {
			do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, sid, 0, pa, 0, 0);
			if (c.x[1] != 4) {
				found = 1;
				break;
			}
		}
		if (found) {
			EL2T("T%02d first sid=%x st=%llx", g_id, sid,
			     (unsigned long long)c.x[1]);
			ct[0] = 0;
			ct[1] = 0x80000000ULL;
			ct[2] = 0x40;
			ct[3] = 0x80002000ULL;
			ct[4] = 0x40;
			state_paint(PH_PRE, g_id);
			dsb(sy);
			do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, sid, 0x1234, pa, 0, 0);
			EL2T("T%02d el2pa ste/cd -> x0=%llx x1=%llx", g_id,
			     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
			ct[1] = pa2;
			ct[2] = 0x40;
			ct[3] = 0x80002000ULL;
			ct[4] = 0x40;
			state_paint(PH_PRE, g_id);
			dsb(sy);
			do_smc(&c, 0x42001506ULL, 0x22200aULL, 0, sid, 0x1234, pa, 0, 0);
			EL2T("T%02d ownste/el2cd -> x0=%llx x1=%llx", g_id,
			     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		} else {
			EL2T("T%02d no hit 0..1fff", g_id);
		}
t9_end:
		if (pctx) __free_page(pctx);
		if (pst) __free_page(pst);
		TEST_END(1);
	}
}

static void phaseW2(void)
{
	struct xregs c;
	struct page *pg = NULL;
	u64 *ctx;
	u64 pa;

	if (test_id && (test_id < 93 || test_id > 96))
		return;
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
	if (!want(94) && !want(95) && !want(96))
		return;
	pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pg) {
		EL2T("T%02d alloc fail", g_id);
		return;
	}
	ctx = page_address(pg);
	__builtin_memset(ctx, 0, PAGE_SIZE);
	pa = virt_to_phys(ctx);
	if (want(94)) {
		TEST_BEGIN(94);
		do_smc(&c, 0x42001506ULL, 0x22200aULL, 4, 0x179a0000ULL, 0, pa, 0, 0);
		EL2T("T%02d op4 base=179a0000 -> x0=%llx x1=%llx x2=%llx x3=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1],
		     (unsigned long long)c.x[2], (unsigned long long)c.x[3]);
		TEST_END(1);
	}
	if (want(95)) {
		TEST_BEGIN(95);
		do_smc(&c, 0x42001506ULL, 0x22200aULL, 4, 0x3da0000ULL, 0, pa, 0, 0);
		EL2T("T%02d op4 base=3da0000 -> x0=%llx x1=%llx x2=%llx x3=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1],
		     (unsigned long long)c.x[2], (unsigned long long)c.x[3]);
		TEST_END(1);
	}
	if (want(96)) {
		TEST_BEGIN(96);
		do_smc(&c, 0x42001506ULL, 0x22200aULL, 4, 0x15000000ULL, 0, pa, 0, 0);
		EL2T("T%02d op4 base=15000000 -> x0=%llx x1=%llx x2=%llx x3=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1],
		     (unsigned long long)c.x[2], (unsigned long long)c.x[3]);
		TEST_END(1);
	}
	__free_page(pg);
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set W)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	phaseW1();
	phaseW2();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set W: 1506 SMMU paravirt attach ABI)");
