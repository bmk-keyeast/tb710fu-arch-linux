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
 *                      (set L: 1..10 HVC basic, 11..44 assign src/dst matrix,
 *                       45..61 SG shapes, 62..71 sequences/overlap, 72..91 HVC extra+sweeps,
 *                       92..96 length limits + SMC misc.  Focus: qhee_hyp_assign
 *                       prevalidation state-4 accepts (src has allowed VMID && dst has HLOS 3);
 *                       src kept = 3 in set K so every assign was rejected at 0x80048e60.)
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

/* ============================ set L tests ======================================= */

/* ---- assign harness --------------------------------------------------------------- */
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

static void assign_reset(struct assign_fx *f)
{
	memset(f->sg, 0, PAGE_SIZE);
	memset(f->src, 0, PAGE_SIZE);
	memset(f->dst, 0, PAGE_SIZE);
	*(u64 *)(f->sg + 0) = f->mempa;
	*(u64 *)(f->sg + 8) = 0x1000;
	*(u32 *)(f->src + 0) = 0x2d;
	*(u32 *)(f->dst + 0) = 3;
	*(u32 *)(f->dst + 4) = 7;
}

static void assign_call(struct xregs *c, u64 sg_pa, u64 sg_len, u64 src_pa,
			u64 src_len, u64 dst_pa, u64 dst_len)
{
	do_smc(c, 0x02000c16, sg_pa, sg_len, src_pa, src_len, dst_pa, dst_len, 0);
}

static void assign_go(int id, const char *what, struct assign_fx *f,
		      u64 sg_len, u64 src_len, u64 dst_len)
{
	struct xregs c;

	TEST_BEGIN(id);
	assign_call(&c, f->sgpa, sg_len, f->srcpa, src_len, f->dstpa, dst_len);
	dump(what, &c);
	TEST_END(1);
}

static void put_dst(struct assign_fx *f, int i, u32 vmid, u32 perm)
{
	*(u32 *)(f->dst + i * 24 + 0) = vmid;
	*(u32 *)(f->dst + i * 24 + 4) = perm;
}

static void fill_sg(struct assign_fx *f, int n, u64 addr, u64 size)
{
	int i;

	for (i = 0; i < n; i++) {
		*(u64 *)(f->sg + i * 16 + 0) = addr;
		*(u64 *)(f->sg + i * 16 + 8) = size;
	}
}

/* ---- phase L1: HVC basic probes (1..10) ------------------------------------------- */
static void phaseL_hvc_basic(void)
{
	struct xregs c;

	if (test_id && (test_id < 1 || test_id > 10))
		return;

	if (want(1)) { TEST_BEGIN(1); hvc_0x6000(&c, 0,0,0,0,0,0,0,0); dump("hvc 6000 identify zero", &c); TEST_END(1); }
	if (want(2)) { TEST_BEGIN(2); hvc_0x6000(&c, 1,2,3,4,5,6,7,8); dump("hvc 6000 identify args 1..7", &c); TEST_END(1); }
	if (want(3)) { TEST_BEGIN(3); hvc_0x603b(&c, 0,0,0,0,0,0,0,0); dump("hvc 603b yield 0,0", &c); TEST_END(1); }
	if (want(4)) { TEST_BEGIN(4); hvc_0x603b(&c, 1,0,0,0,0,0,0,0); dump("hvc 603b yield 1,0", &c); TEST_END(1); }
	if (want(5)) { TEST_BEGIN(5); hvc_0x603b(&c, 1,1,0,0,0,0,0,0); dump("hvc 603b yield 1,1", &c); TEST_END(1); }
	if (want(6)) { TEST_BEGIN(6); hvc_0x603b(&c, 1,2,0,0,0,0,0,0); dump("hvc 603b yield 1,2", &c); TEST_END(1); }
	if (want(7)) { TEST_BEGIN(7); hvc_0x603b(&c, 1,3,0,0,0,0,0,0); dump("hvc 603b yield 1,3", &c); TEST_END(1); }
	if (want(8)) { TEST_BEGIN(8); hvc_0x603b(&c, 1,0xffffffffULL,0,0,0,0,0,0); dump("hvc 603b yield 1,-1", &c); TEST_END(1); }
	if (want(9)) { TEST_BEGIN(9); hvc_0x603f(&c, 1,2,0,0,0,0,0,0); dump("hvc 603f trace 1,2", &c); TEST_END(1); }
	if (want(10)) { TEST_BEGIN(10); hvc_0x603f(&c, 0,0,0,0,0,0,0,0); dump("hvc 603f trace 0,0", &c); TEST_END(1); }
}

/* ---- phase L2: assign src/dst matrix (11..44) ------------------------------------- */
static void phaseL_assign_matrix(void)
{
	struct assign_fx f;

	if (test_id && (test_id < 11 || test_id > 44))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(11)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; assign_go(11, "assign src=2d dst=3", &f, 16, 4, 24); }
	if (want(12)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x31; assign_go(12, "assign src=31 dst=3", &f, 16, 4, 24); }
	if (want(13)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x32; assign_go(13, "assign src=32 dst=3", &f, 16, 4, 24); }
	if (want(14)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x34; assign_go(14, "assign src=34 dst=3", &f, 16, 4, 24); }
	if (want(15)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x35; assign_go(15, "assign src=35 dst=3", &f, 16, 4, 24); }
	if (want(16)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3a; assign_go(16, "assign src=3a dst=3", &f, 16, 4, 24); }
	if (want(17)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3d; assign_go(17, "assign src=3d dst=3", &f, 16, 4, 24); }
	if (want(18)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x36; assign_go(18, "assign src=36 dst=3", &f, 16, 4, 24); }
	if (want(19)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x37; assign_go(19, "assign src=37 dst=3", &f, 16, 4, 24); }
	if (want(20)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3e; assign_go(20, "assign src=3e dst=3", &f, 16, 4, 24); }
	if (want(21)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x0c; assign_go(21, "assign src=0c dst=3", &f, 16, 4, 24); }
	if (want(22)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3b; assign_go(22, "assign src=3b dst=3", &f, 16, 4, 24); }
	if (want(23)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x1f; assign_go(23, "assign src=1f dst=3", &f, 16, 4, 24); }
	if (want(24)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x39; assign_go(24, "assign src=39 dst=3", &f, 16, 4, 24); }
	if (want(25)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x40; assign_go(25, "assign src=40 dst=3", &f, 16, 4, 24); }
	if (want(26)) { assign_reset(&f); *(u32 *)(f.src + 0) = 3;    assign_go(26, "assign src=3 dst=3", &f, 16, 4, 24); }
	if (want(27)) { assign_reset(&f); *(u32 *)(f.src + 0) = 2;    assign_go(27, "assign src=2 dst=3", &f, 16, 4, 24); }
	if (want(28)) { assign_reset(&f); *(u32 *)(f.dst + 0) = 0x40; assign_go(28, "assign src=2d dst=40", &f, 16, 4, 24); }
	if (want(29)) { assign_reset(&f); *(u32 *)(f.dst + 0) = 0x31; assign_go(29, "assign src=2d dst=31", &f, 16, 4, 24); }
	if (want(30)) { assign_reset(&f); *(u32 *)(f.dst + 0) = 0x2d; assign_go(30, "assign src=2d dst=2d", &f, 16, 4, 24); }
	if (want(31)) { assign_reset(&f); *(u32 *)(f.dst + 4) = 4; assign_go(31, "assign src=2d dst=3 perm=4", &f, 16, 4, 24); }
	if (want(32)) { assign_reset(&f); *(u32 *)(f.dst + 4) = 2; assign_go(32, "assign src=2d dst=3 perm=2", &f, 16, 4, 24); }
	if (want(33)) { assign_reset(&f); *(u32 *)(f.dst + 4) = 0; assign_go(33, "assign src=2d dst=3 perm=0", &f, 16, 4, 24); }
	if (want(34)) {
		assign_reset(&f);
		*(u32 *)(f.dst + 4) = 0xff;
		*(u64 *)(f.dst + 8) = 0xdeadbeefcafebabeULL;
		*(u64 *)(f.dst + 16) = 0x1122334455667788ULL;
		assign_go(34, "assign src=2d dst=3 perm=ff ctx odd", &f, 16, 4, 24);
	}
	if (want(35)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x31; assign_go(35, "assign src=[2d,31] dst=3", &f, 16, 8, 24); }
	if (want(36)) { assign_reset(&f); *(u32 *)(f.src + 4) = 3;    assign_go(36, "assign src=[2d,3] dst=3", &f, 16, 8, 24); }
	if (want(37)) { assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d; assign_go(37, "assign src=[3,2d] dst=3", &f, 16, 8, 24); }
	if (want(38)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x3e; assign_go(38, "assign src=[2d,3e] dst=3", &f, 16, 8, 24); }
	if (want(39)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x3d; assign_go(39, "assign src=[2d,3d] dst=3", &f, 16, 8, 24); }
	if (want(40)) { assign_reset(&f); put_dst(&f, 1, 0x40, 7); assign_go(40, "assign src=2d dst=[3,40]", &f, 16, 4, 48); }
	if (want(41)) { assign_reset(&f); put_dst(&f, 1, 3, 7);    assign_go(41, "assign src=2d dst=[3,3]", &f, 16, 4, 48); }
	if (want(42)) { assign_reset(&f); put_dst(&f, 1, 0x3e, 7); assign_go(42, "assign src=2d dst=[3,3e]", &f, 16, 4, 48); }
	if (want(43)) { assign_reset(&f); put_dst(&f, 1, 2, 7);    assign_go(43, "assign src=2d dst=[3,2]", &f, 16, 4, 48); }
	if (want(44)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x2d; assign_go(44, "assign src=[2d,2d] dst=3", &f, 16, 8, 24); }
}

/* ---- phase L3: SG shapes (45..61) ------------------------------------------------- */
static void phaseL_sg_shapes(void)
{
	struct assign_fx f;

	if (test_id && (test_id < 45 || test_id > 61))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(45)) { assign_reset(&f); fill_sg(&f, 2, f.mempa, 0x1000);  assign_go(45, "assign 2 sg", &f, 32, 4, 24); }
	if (want(46)) { assign_reset(&f); fill_sg(&f, 4, f.mempa, 0x1000);  assign_go(46, "assign 4 sg", &f, 64, 4, 24); }
	if (want(47)) { assign_reset(&f); fill_sg(&f, 32, f.mempa, 0x1000); assign_go(47, "assign 32 sg", &f, 0x200, 4, 24); }
	if (want(48)) { assign_reset(&f); fill_sg(&f, 33, f.mempa, 0x1000); assign_go(48, "assign 33 sg", &f, 0x210, 4, 24); }
	if (want(49)) { assign_reset(&f); fill_sg(&f, 31, f.mempa, 0x1000); assign_go(49, "assign 31 sg", &f, 0x1f0, 4, 24); }
	if (want(50)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x2000ULL;       assign_go(50, "assign sg size=2000", &f, 16, 4, 24); }
	if (want(51)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x10000000ULL;   assign_go(51, "assign sg size=10000000", &f, 16, 4, 24); }
	if (want(52)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x100000000ULL;  assign_go(52, "assign sg size=100000000", &f, 16, 4, 24); }
	if (want(53)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0xfffff000ULL;   assign_go(53, "assign sg size=fffff000", &f, 16, 4, 24); }
	if (want(54)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x7ffff000ULL;   assign_go(54, "assign sg size=7ffff000", &f, 16, 4, 24); }
	if (want(55)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0;               assign_go(55, "assign sg size=0", &f, 16, 4, 24); }
	if (want(56)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0;               assign_go(56, "assign sg addr=0", &f, 16, 4, 24); }
	if (want(57)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.mempa + 0x100; assign_go(57, "assign sg addr=mem+100", &f, 16, 4, 24); }
	if (want(58)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.mempa + 0x80;  assign_go(58, "assign sg addr=mem+80", &f, 16, 4, 24); }
	if (want(59)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0x80000000ULL;   assign_go(59, "assign sg addr=80000000", &f, 16, 4, 24); }
	if (want(60)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0xfffff000ULL; *(u64 *)(f.sg + 8) = 0x2000ULL; assign_go(60, "assign sg addr=fffff000 size=2000", &f, 16, 4, 24); }
	if (want(61)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0xfffff000ULL; *(u64 *)(f.sg + 8) = 0x1000ULL; assign_go(61, "assign sg addr=fffff000 size=1000", &f, 16, 4, 24); }
}

/* ---- phase L4: state machine / sequences / overlap (62..71) ----------------------- */
static void phaseL_sequences(void)
{
	struct assign_fx f;
	struct xregs c;

	if (test_id && (test_id < 62 || test_id > 71))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(62)) {
		TEST_BEGIN(62);
		assign_reset(&f);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=2d dst=3", &c);
		TEST_END(1);
	}
	if (want(63)) {
		TEST_BEGIN(63);
		assign_reset(&f);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=2d dst=3", &c);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call3 src=2d dst=3", &c);
		TEST_END(1);
	}
	if (want(64)) {
		TEST_BEGIN(64);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3;
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=3 dst=3", &c);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d;
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=2d dst=3", &c);
		TEST_END(1);
	}
	if (want(65)) {
		TEST_BEGIN(65);
		assign_reset(&f);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=3 dst=2d", &c);
		TEST_END(1);
	}
	if (want(66)) {
		TEST_BEGIN(66);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x3e;
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=3e dst=3", &c);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=3e dst=3", &c);
		TEST_END(1);
	}
	if (want(67)) {
		TEST_BEGIN(67);
		assign_reset(&f);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x40;
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=40 dst=3", &c);
		TEST_END(1);
	}
	if (want(68)) {
		TEST_BEGIN(68);
		assign_reset(&f);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=2d dst=3", &c);
		do_smc(&c, 0x02000c1c, 0, 0, 0, 0, 0, 0, 0);
		dump("smc c1c zero", &c);
		TEST_END(1);
	}
	if (want(69)) {
		TEST_BEGIN(69);
		do_smc(&c, 0x02000c1c, 0, 0, 0, 0, 0, 0, 0);
		dump("smc c1c zero", &c);
		assign_reset(&f);
		assign_call(&c, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=2d dst=3", &c);
		TEST_END(1);
	}
	if (want(70)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.srcpa; assign_go(70, "assign target=src page", &f, 16, 4, 24); }
	if (want(71)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.dstpa; assign_go(71, "assign target=dst page", &f, 16, 4, 24); }
}

/* ---- HVC sweep table -------------------------------------------------------------- */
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

static void hvc_sweep_args(int id, const char *tag, u64 a0, u64 a1, u64 a2, u64 a3)
{
	struct xregs c;
	unsigned int i;

	TEST_BEGIN(id);
	for (i = 0; i < ARRAY_SIZE(hvc_sweep_tab); i++) {
		hvc_sweep_tab[i].fn(&c, a0, a1, a2, a3, 0, 0, 0, 0);
		if (c.x[0] != 1 || c.x[1] || c.x[2] || c.x[3])
			EL2T("T%02d sweep[%s] hvc 0x%02x -> x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx",
			     id, tag, hvc_sweep_tab[i].idx, c.x[0], c.x[1], c.x[2], c.x[3], c.x[4], c.x[5]);
	}
	dump("hvc sweep done", &c);
	TEST_END(1);
}

/* ---- phase L5: extra HVC probes (72..91) ------------------------------------------ */
static void phaseL_hvc_extra(void)
{
	struct xregs c;

	if (test_id && (test_id < 72 || test_id > 91))
		return;

	if (want(72)) { TEST_BEGIN(72); hvc_0x6001(&c, 0,0,1,0,0,0,0,0); dump("hvc 6001 x2=1", &c); TEST_END(1); }
	if (want(73)) { TEST_BEGIN(73); hvc_0x6001(&c, 0,0,0,0,0,0,0,0); dump("hvc 6001 zero", &c); TEST_END(1); }
	if (want(74)) { TEST_BEGIN(74); hvc_0x6002(&c, 0,0,1,0,0,0,0,0); dump("hvc 6002 x2=1", &c); TEST_END(1); }
	if (want(75)) { TEST_BEGIN(75); hvc_0x6003(&c, 0,0,1,0,0,0,0,0); dump("hvc 6003 x2=1", &c); TEST_END(1); }
	if (want(76)) { TEST_BEGIN(76); hvc_0x6004(&c, 0,0,1,0,0,0,0,0); dump("hvc 6004 x2=1", &c); TEST_END(1); }
	if (want(77)) { TEST_BEGIN(77); hvc_0x6005(&c, 0,0,1,0,0,0,0,0); dump("hvc 6005 x2=1", &c); TEST_END(1); }
	if (want(78)) { TEST_BEGIN(78); hvc_0x6006(&c, 0,0,1,0,0,0,0,0); dump("hvc 6006 x2=1", &c); TEST_END(1); }
	if (want(79)) { TEST_BEGIN(79); hvc_0x6007(&c, 0,0,1,0,0,0,0,0); dump("hvc 6007 x2=1", &c); TEST_END(1); }
	if (want(80)) { TEST_BEGIN(80); hvc_0x600a(&c, 0,0,1,0,0,0,0,0); dump("hvc 600a x2=1", &c); TEST_END(1); }
	if (want(81)) { TEST_BEGIN(81); hvc_0x600b(&c, 0,0,1,0,0,0,0,0); dump("hvc 600b x2=1", &c); TEST_END(1); }
	if (want(82)) { TEST_BEGIN(82); hvc_0x605a(&c, 0,0,1,0,0,0,0,0); dump("hvc 605a x2=1", &c); TEST_END(1); }
	if (want(83)) { TEST_BEGIN(83); hvc_0x605b(&c, 0,0,1,0,0,0,0,0); dump("hvc 605b x2=1", &c); TEST_END(1); }
	if (want(84)) { TEST_BEGIN(84); hvc_0x6061(&c, 0,0,1,0,0,0,0,0); dump("hvc 6061 x2=1", &c); TEST_END(1); }
	if (want(85)) { TEST_BEGIN(85); hvc_0x600e(&c, 1,0,0,0,0,0,0,0); dump("hvc 600e x0=1", &c); TEST_END(1); }
	if (want(86)) { TEST_BEGIN(86); hvc_0x600f(&c, 1,0,0,0,0,0,0,0); dump("hvc 600f x0=1", &c); TEST_END(1); }
	if (want(87)) { TEST_BEGIN(87); hvc_0x6024(&c, 1,0,0,0,0,0,0,0); dump("hvc 6024 x0=1", &c); TEST_END(1); }
	if (want(88)) { TEST_BEGIN(88); hvc_0x6036(&c, 1,0,0,0,0,0,0,0); dump("hvc 6036 x0=1", &c); TEST_END(1); }
	if (want(89)) { TEST_BEGIN(89); hvc_0x6037(&c, 1,0,0,0,0,0,0,0); dump("hvc 6037 x0=1", &c); TEST_END(1); }
	if (want(90)) hvc_sweep_args(90, "1,2,3,4", 1, 2, 3, 4);
	if (want(91)) hvc_sweep_args(91, "ffff,1", 0xffff, 1, 0, 0);
}

/* ---- phase L6: length limits + SMC misc (92..96) ---------------------------------- */
static void phaseL_limits(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 92 || test_id > 96))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(92)) { assign_reset(&f); assign_go(92, "assign src_len=1f4", &f, 16, 0x1f4, 24); }
	if (want(93)) { assign_reset(&f); assign_go(93, "assign src_len=1f8", &f, 16, 0x1f8, 24); }
	if (want(94)) {
		assign_reset(&f);
		for (i = 0; i < 62; i++) put_dst(&f, i, 3, 7);
		assign_go(94, "assign dst_len=5d0 (62 entries)", &f, 16, 4, 0x5d0);
	}
	if (want(95)) {
		assign_reset(&f);
		for (i = 0; i < 63; i++) put_dst(&f, i, 3, 7);
		assign_go(95, "assign dst_len=5e8 (63 entries)", &f, 16, 4, 0x5e8);
	}
	if (want(96)) {
		TEST_BEGIN(96);
		do_smc(&c, 0x02000c1c, 0, 0, 0, 0, 0, 0, 0);
		dump("smc 0x02000c1c zero", &c);
		do_smc(&c, 0x02001801, 0, 0, 0, 0, 0, 0, 0);
		dump("smc 0x02001801 zero", &c);
		do_smc(&c, 0x02001901, 0, 0, 0, 0, 0, 0, 0);
		dump("smc 0x02001901 zero", &c);
		do_smc(&c, 0x02001906, 0, 0, 0, 0, 0, 0, 0);
		dump("smc 0x02001906 zero", &c);
		TEST_END(1);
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
		phaseL_hvc_basic();
		phaseL_assign_matrix();
		phaseL_sg_shapes();
		phaseL_sequences();
		phaseL_hvc_extra();
		phaseL_limits();
		state_paint(PH_DONE, 0xff);
		EL2T("module load end (test_id=0)");
		return 0;
	}
	phaseL_hvc_basic();
	phaseL_assign_matrix();
	phaseL_sg_shapes();
	phaseL_sequences();
	phaseL_hvc_extra();
	phaseL_limits();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set L: qhee_hyp_assign positive direction + HVC follow-up)");
