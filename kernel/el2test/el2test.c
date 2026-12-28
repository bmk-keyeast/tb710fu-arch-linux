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
 *                      (set M: real Qualcomm SCM ABI for qhee_hyp_assign 0x02000c16:
 *                       x0=0x42000c16 (std/SMC64/owner SIP), x1=arginfo 0x1117,
 *                       x2=sg_pa x3=sg_len x4=src_pa x5=ext_pa->[src_sz,dst_pa,dst_len,0].
 *                       1..34 src/dst/perm matrix, 35..64 SG shapes+limits,
 *                       65..80 ABI errors/sequences, 81..94 proper-ABI SMC probes,
 *                       95..96 full qhee SMC sweep + post-sweep assign.)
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


/* ============================ set M tests ======================================= */
/*
 * Set M uses the REAL Qualcomm SCM calling convention for SMC 0x02000c16:
 *   x0 = 0x42000c16 (std call | SMC64 | owner SIP | svc 0x0c | cmd 0x16)
 *   x1 = arginfo    = 0x1117 = QCOM_SCM_ARGS(7, RO, VAL, RO, VAL, RO, VAL, VAL)
 *   x2 = args[0]    = mem_region (sglist physical address)
 *   x3 = args[1]    = mem_region_sz (sglist length)
 *   x4 = args[2]    = src (src vmid array phys)
 *   x5 = args_phys  = phys of extended args buffer:
 *                     [0]=src_sz [1]=dest [2]=dest_sz [3]=args[6]=0
 * EL2 qhee dispatcher 0x800862fc enforces x1 == table arginfo (else -5/-10) and
 * decodes args[3..6] from the x5 buffer.
 */

/* ---- assign harness --------------------------------------------------------------- */
struct assign_fx {
	struct page *pg_sg, *pg_src, *pg_dst, *pg_mem, *pg_ext;
	u8 *sg, *src, *dst;
	u64 *ext;
	u64 sgpa, srcpa, dstpa, mempa, extpa;
};

static int assign_setup(struct assign_fx *f)
{
	memset(f, 0, sizeof(*f));
	f->pg_sg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_src = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_dst = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_mem = alloc_page(GFP_KERNEL | __GFP_ZERO);
	f->pg_ext = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!f->pg_sg || !f->pg_src || !f->pg_dst || !f->pg_mem || !f->pg_ext)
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

static void assign_call(struct xregs *c, struct assign_fx *f, u64 sg_pa, u64 sg_len,
			u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len)
{
	f->ext[0] = src_len;
	f->ext[1] = dst_pa;
	f->ext[2] = dst_len;
	f->ext[3] = 0;
	do_smc(c, 0x42000c16, 0x1117, sg_pa, sg_len, src_pa, f->extpa, 0, 0);
}

static void assign_go(int id, const char *what, struct assign_fx *f,
		      u64 sg_len, u64 src_len, u64 dst_len)
{
	struct xregs c;

	TEST_BEGIN(id);
	assign_call(&c, f, f->sgpa, sg_len, f->srcpa, src_len, f->dstpa, dst_len);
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

/* ---- phase M1: src/dst matrix with real ABI (1..34) ------------------------------- */
static void phaseM_matrix(void)
{
	struct assign_fx f;

	if (test_id && (test_id < 1 || test_id > 34))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(1))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x2d; assign_go(1,  "assign src=2d dst=3", &f, 16, 4, 24); }
	if (want(2))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x31; assign_go(2,  "assign src=31 dst=3", &f, 16, 4, 24); }
	if (want(3))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x32; assign_go(3,  "assign src=32 dst=3", &f, 16, 4, 24); }
	if (want(4))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x34; assign_go(4,  "assign src=34 dst=3", &f, 16, 4, 24); }
	if (want(5))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x35; assign_go(5,  "assign src=35 dst=3", &f, 16, 4, 24); }
	if (want(6))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3a; assign_go(6,  "assign src=3a dst=3", &f, 16, 4, 24); }
	if (want(7))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3d; assign_go(7,  "assign src=3d dst=3", &f, 16, 4, 24); }
	if (want(8))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x36; assign_go(8,  "assign src=36 dst=3", &f, 16, 4, 24); }
	if (want(9))  { assign_reset(&f); *(u32 *)(f.src + 0) = 0x37; assign_go(9,  "assign src=37 dst=3", &f, 16, 4, 24); }
	if (want(10)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3e; assign_go(10, "assign src=3e dst=3", &f, 16, 4, 24); }
	if (want(11)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x0c; assign_go(11, "assign src=0c dst=3", &f, 16, 4, 24); }
	if (want(12)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x3b; assign_go(12, "assign src=3b dst=3", &f, 16, 4, 24); }
	if (want(13)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x1f; assign_go(13, "assign src=1f dst=3", &f, 16, 4, 24); }
	if (want(14)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x39; assign_go(14, "assign src=39 dst=3", &f, 16, 4, 24); }
	if (want(15)) { assign_reset(&f); *(u32 *)(f.src + 0) = 0x40; assign_go(15, "assign src=40 dst=3", &f, 16, 4, 24); }
	if (want(16)) { assign_reset(&f); *(u32 *)(f.src + 0) = 3;    assign_go(16, "assign src=3 dst=3", &f, 16, 4, 24); }
	if (want(17)) { assign_reset(&f); *(u32 *)(f.src + 0) = 2;    assign_go(17, "assign src=2 dst=3", &f, 16, 4, 24); }
	if (want(18)) { assign_reset(&f); *(u32 *)(f.dst + 0) = 0x40; assign_go(18, "assign src=2d dst=40", &f, 16, 4, 24); }
	if (want(19)) { assign_reset(&f); *(u32 *)(f.dst + 0) = 0x31; assign_go(19, "assign src=2d dst=31", &f, 16, 4, 24); }
	if (want(20)) { assign_reset(&f); *(u32 *)(f.dst + 0) = 0x2d; assign_go(20, "assign src=2d dst=2d", &f, 16, 4, 24); }
	if (want(21)) { assign_reset(&f); *(u32 *)(f.dst + 4) = 4; assign_go(21, "assign src=2d dst=3 perm=4", &f, 16, 4, 24); }
	if (want(22)) { assign_reset(&f); *(u32 *)(f.dst + 4) = 2; assign_go(22, "assign src=2d dst=3 perm=2", &f, 16, 4, 24); }
	if (want(23)) { assign_reset(&f); *(u32 *)(f.dst + 4) = 0; assign_go(23, "assign src=2d dst=3 perm=0", &f, 16, 4, 24); }
	if (want(24)) {
		assign_reset(&f);
		*(u32 *)(f.dst + 4) = 0xff;
		*(u64 *)(f.dst + 8) = 0xdeadbeefcafebabeULL;
		*(u64 *)(f.dst + 16) = 0x1122334455667788ULL;
		assign_go(24, "assign src=2d dst=3 perm=ff ctx odd", &f, 16, 4, 24);
	}
	if (want(25)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x31; assign_go(25, "assign src=[2d,31] dst=3", &f, 16, 8, 24); }
	if (want(26)) { assign_reset(&f); *(u32 *)(f.src + 4) = 3;    assign_go(26, "assign src=[2d,3] dst=3", &f, 16, 8, 24); }
	if (want(27)) { assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.src + 4) = 0x2d; assign_go(27, "assign src=[3,2d] dst=3", &f, 16, 8, 24); }
	if (want(28)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x3e; assign_go(28, "assign src=[2d,3e] dst=3", &f, 16, 8, 24); }
	if (want(29)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x3d; assign_go(29, "assign src=[2d,3d] dst=3", &f, 16, 8, 24); }
	if (want(30)) { assign_reset(&f); put_dst(&f, 1, 0x40, 7); assign_go(30, "assign src=2d dst=[3,40]", &f, 16, 4, 48); }
	if (want(31)) { assign_reset(&f); put_dst(&f, 1, 3, 7);    assign_go(31, "assign src=2d dst=[3,3]", &f, 16, 4, 48); }
	if (want(32)) { assign_reset(&f); put_dst(&f, 1, 0x3e, 7); assign_go(32, "assign src=2d dst=[3,3e]", &f, 16, 4, 48); }
	if (want(33)) { assign_reset(&f); put_dst(&f, 1, 2, 7);    assign_go(33, "assign src=2d dst=[3,2]", &f, 16, 4, 48); }
	if (want(34)) { assign_reset(&f); *(u32 *)(f.src + 4) = 0x2d; assign_go(34, "assign src=[2d,2d] dst=3", &f, 16, 8, 24); }
}

/* ---- phase M2: SG shapes + limits with real ABI (35..64) -------------------------- */
static void phaseM_sg_limits(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 35 || test_id > 64))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(35)) { assign_reset(&f); fill_sg(&f, 2, f.mempa, 0x1000);  assign_go(35, "assign 2 sg", &f, 32, 4, 24); }
	if (want(36)) { assign_reset(&f); fill_sg(&f, 4, f.mempa, 0x1000);  assign_go(36, "assign 4 sg", &f, 64, 4, 24); }
	if (want(37)) { assign_reset(&f); fill_sg(&f, 32, f.mempa, 0x1000); assign_go(37, "assign 32 sg", &f, 0x200, 4, 24); }
	if (want(38)) { assign_reset(&f); fill_sg(&f, 33, f.mempa, 0x1000); assign_go(38, "assign 33 sg", &f, 0x210, 4, 24); }
	if (want(39)) { assign_reset(&f); fill_sg(&f, 31, f.mempa, 0x1000); assign_go(39, "assign 31 sg", &f, 0x1f0, 4, 24); }
	if (want(40)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x2000ULL;      assign_go(40, "assign sg size=2000", &f, 16, 4, 24); }
	if (want(41)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x10000000ULL;  assign_go(41, "assign sg size=10000000", &f, 16, 4, 24); }
	if (want(42)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x100000000ULL; assign_go(42, "assign sg size=100000000", &f, 16, 4, 24); }
	if (want(43)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0xfffff000ULL;  assign_go(43, "assign sg size=fffff000", &f, 16, 4, 24); }
	if (want(44)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0x7ffff000ULL;  assign_go(44, "assign sg size=7ffff000", &f, 16, 4, 24); }
	if (want(45)) { assign_reset(&f); *(u64 *)(f.sg + 8) = 0;              assign_go(45, "assign sg size=0", &f, 16, 4, 24); }
	if (want(46)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0;              assign_go(46, "assign sg addr=0", &f, 16, 4, 24); }
	if (want(47)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.mempa + 0x100; assign_go(47, "assign sg addr=mem+100", &f, 16, 4, 24); }
	if (want(48)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.mempa + 0x80;  assign_go(48, "assign sg addr=mem+80", &f, 16, 4, 24); }
	if (want(49)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0x80000000ULL;   assign_go(49, "assign sg addr=80000000", &f, 16, 4, 24); }
	if (want(50)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0xfffff000ULL; *(u64 *)(f.sg + 8) = 0x2000ULL; assign_go(50, "assign sg addr=fffff000 size=2000", &f, 16, 4, 24); }
	if (want(51)) { assign_reset(&f); *(u64 *)(f.sg + 0) = 0xfffff000ULL; *(u64 *)(f.sg + 8) = 0x1000ULL; assign_go(51, "assign sg addr=fffff000 size=1000", &f, 16, 4, 24); }
	if (want(52)) { assign_reset(&f); assign_go(52, "assign src_len=1f4", &f, 16, 0x1f4, 24); }
	if (want(53)) { assign_reset(&f); assign_go(53, "assign src_len=1f8", &f, 16, 0x1f8, 24); }
	if (want(54)) {
		assign_reset(&f);
		for (i = 0; i < 62; i++) put_dst(&f, i, 3, 7);
		assign_go(54, "assign dst_len=5d0 (62 entries)", &f, 16, 4, 0x5d0);
	}
	if (want(55)) {
		assign_reset(&f);
		for (i = 0; i < 63; i++) put_dst(&f, i, 3, 7);
		assign_go(55, "assign dst_len=5e8 (63 entries)", &f, 16, 4, 0x5e8);
	}
	if (want(56)) {
		assign_reset(&f);
		for (i = 0; i < 16; i++) put_dst(&f, i, 3, 7);
		assign_go(56, "assign dst_len=180 (16 entries)", &f, 16, 4, 0x180);
	}
	if (want(57)) { assign_reset(&f); TEST_BEGIN(57); assign_call(&c, &f, f.sgpa, 16, f.srcpa, 0, f.dstpa, 24); dump("assign src_len=0", &c); TEST_END(1); }
	if (want(58)) { assign_reset(&f); TEST_BEGIN(58); assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 0); dump("assign dst_len=0", &c); TEST_END(1); }
	if (want(59)) { assign_reset(&f); TEST_BEGIN(59); assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 25); dump("assign dst_len=25", &c); TEST_END(1); }
	if (want(60)) { assign_reset(&f); TEST_BEGIN(60); assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, 0, 24); dump("assign dst_pa=0", &c); TEST_END(1); }
	if (want(61)) { assign_reset(&f); TEST_BEGIN(61); assign_call(&c, &f, f.sgpa, 16, 0, 4, f.dstpa, 24); dump("assign src_pa=0", &c); TEST_END(1); }
	if (want(62)) { assign_reset(&f); TEST_BEGIN(62); assign_call(&c, &f, f.sgpa, 17, f.srcpa, 4, f.dstpa, 24); dump("assign sg_len=17", &c); TEST_END(1); }
	if (want(63)) { assign_reset(&f); TEST_BEGIN(63); assign_call(&c, &f, f.sgpa, 0, f.srcpa, 4, f.dstpa, 24); dump("assign sg_len=0", &c); TEST_END(1); }
	if (want(64)) { assign_reset(&f); TEST_BEGIN(64); assign_call(&c, &f, 0, 16, f.srcpa, 4, f.dstpa, 24); dump("assign sg_pa=0", &c); TEST_END(1); }
}

/* ---- phase M3: ABI errors / sequences / overlap (65..80) -------------------------- */
static void phaseM_abi_seq(void)
{
	struct assign_fx f;
	struct xregs c;

	if (test_id && (test_id < 65 || test_id > 80))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }

	if (want(65)) {
		TEST_BEGIN(65);
		assign_reset(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24;
		do_smc(&c, 0x42000c16, 0x1117, f.sgpa, 16, f.srcpa, 0, 0, 0);
		dump("assign ext_pa=0 (x5=0)", &c);
		TEST_END(1);
	}
	if (want(66)) {
		TEST_BEGIN(66);
		assign_reset(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24;
		do_smc(&c, 0x42000c16, 0x1116, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		dump("assign arginfo=1116", &c);
		TEST_END(1);
	}
	if (want(67)) {
		TEST_BEGIN(67);
		assign_reset(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24;
		do_smc(&c, 0x42000c16, 0x1110, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		dump("assign arginfo=1110", &c);
		TEST_END(1);
	}
	if (want(68)) {
		TEST_BEGIN(68);
		assign_reset(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24;
		do_smc(&c, 0x02000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		dump("assign fid=02000c16 (smc32 bits)", &c);
		TEST_END(1);
	}
	if (want(69)) {
		TEST_BEGIN(69);
		assign_reset(&f);
		f.ext[0] = 4; f.ext[1] = f.dstpa; f.ext[2] = 24;
		do_smc(&c, 0xC2000c16, 0x1117, f.sgpa, 16, f.srcpa, f.extpa, 0, 0);
		dump("assign fid=C2000c16 (fast)", &c);
		TEST_END(1);
	}
	if (want(70)) {
		TEST_BEGIN(70);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=2d dst=3", &c);
		TEST_END(1);
	}
	if (want(71)) {
		TEST_BEGIN(71);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 3;
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=3 dst=3", &c);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=2d dst=3", &c);
		TEST_END(1);
	}
	if (want(72)) {
		TEST_BEGIN(72);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_reset(&f); *(u32 *)(f.src + 0) = 3; *(u32 *)(f.dst + 0) = 0x2d;
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=3 dst=2d", &c);
		TEST_END(1);
	}
	if (want(73)) {
		TEST_BEGIN(73);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x3e;
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=3e dst=3", &c);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=3e dst=3", &c);
		TEST_END(1);
	}
	if (want(74)) {
		TEST_BEGIN(74);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call1 src=2d dst=3", &c);
		assign_reset(&f); *(u32 *)(f.src + 0) = 0x40;
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("call2 src=40 dst=3", &c);
		TEST_END(1);
	}
	if (want(75)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.srcpa; assign_go(75, "assign target=src page", &f, 16, 4, 24); }
	if (want(76)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.dstpa; assign_go(76, "assign target=dst page", &f, 16, 4, 24); }
	if (want(77)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.sgpa;  assign_go(77, "assign target=sg page", &f, 16, 4, 24); }
	if (want(78)) { assign_reset(&f); *(u64 *)(f.sg + 0) = f.mempa; *(u64 *)(f.sg + 8) = 0x2000ULL; *(u64 *)(f.sg + 16) = f.mempa; *(u64 *)(f.sg + 24) = 0x1000ULL; assign_go(78, "assign 2 sg (2000+1000)", &f, 32, 4, 24); }
	if (want(79)) {
		TEST_BEGIN(79);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=2d dst=3", &c);
		do_smc(&c, 0x42000c1c, 0, 0, 0, 0, 0, 0, 0);
		dump("smc 42000c1c arginfo0", &c);
		TEST_END(1);
	}
	if (want(80)) {
		TEST_BEGIN(80);
		do_smc(&c, 0x42000c1c, 0, 0, 0, 0, 0, 0, 0);
		dump("smc 42000c1c arginfo0", &c);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("assign src=2d dst=3", &c);
		TEST_END(1);
	}
}

/* ---- phase M4: proper-ABI SMC probes (81..94) ------------------------------------- */
static void phaseM_smc_probes(void)
{
	struct assign_fx f;
	struct xregs c;

	if (test_id && (test_id < 81 || test_id > 94))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }
	memset(f.ext, 0, PAGE_SIZE);

	if (want(81)) { TEST_BEGIN(81); do_smc(&c, 0x42000c1d, 0x1, 0,0,0, f.extpa, 0,0); dump("smc 42000c1d arginfo=1", &c); TEST_END(1); }
	if (want(82)) { TEST_BEGIN(82); do_smc(&c, 0x42000c1e, 0x4, 0,0,0, f.extpa, 0,0); dump("smc 42000c1e arginfo=4", &c); TEST_END(1); }
	if (want(83)) { TEST_BEGIN(83); do_smc(&c, 0x42000c1a, 0x115, 0,0,0, f.extpa, 0,0); dump("smc 42000c1a arginfo=115", &c); TEST_END(1); }
	if (want(84)) { TEST_BEGIN(84); do_smc(&c, 0x42000403, 0x2, 0,0,0, f.extpa, 0,0); dump("smc 42000403 arginfo=2", &c); TEST_END(1); }
	if (want(85)) { TEST_BEGIN(85); do_smc(&c, 0x42000601, 0x1, 0,0,0, f.extpa, 0,0); dump("smc 42000601 arginfo=1", &c); TEST_END(1); }
	if (want(86)) { TEST_BEGIN(86); do_smc(&c, 0x42001504, 0x0, 0,0,0, f.extpa, 0,0); dump("smc 42001504 arginfo=0", &c); TEST_END(1); }
	if (want(87)) { TEST_BEGIN(87); do_smc(&c, 0x42000c08, 0x4, 0,0,0, f.extpa, 0,0); dump("smc 42000c08 arginfo=4", &c); TEST_END(1); }
	if (want(88)) { TEST_BEGIN(88); do_smc(&c, 0x42000c18, 0x84, 0,0,0, f.extpa, 0,0); dump("smc 42000c18 arginfo=84", &c); TEST_END(1); }
	if (want(89)) { TEST_BEGIN(89); do_smc(&c, 0x42001802, 0x2, 0,0,0, f.extpa, 0,0); dump("smc 42001802 arginfo=2", &c); TEST_END(1); }
	if (want(90)) { TEST_BEGIN(90); do_smc(&c, 0x42001803, 0x3, 0,0,0, f.extpa, 0,0); dump("smc 42001803 arginfo=3", &c); TEST_END(1); }
	if (want(91)) { TEST_BEGIN(91); do_smc(&c, 0x42001809, 0x2, 0,0,0, f.extpa, 0,0); dump("smc 42001809 arginfo=2", &c); TEST_END(1); }
	if (want(92)) { TEST_BEGIN(92); do_smc(&c, 0x42001906, 0x1, 0,0,0, f.extpa, 0,0); dump("smc 42001906 arginfo=1", &c); TEST_END(1); }
	if (want(93)) { TEST_BEGIN(93); do_smc(&c, 0x42001901, 0x43, 0,0,0, f.extpa, 0,0); dump("smc 42001901 arginfo=43", &c); TEST_END(1); }
	if (want(94)) { TEST_BEGIN(94); do_smc(&c, 0x42001907, 0x2, 0,0,0, f.extpa, 0,0); dump("smc 42001907 arginfo=2", &c); TEST_END(1); }
}

/* ---- phase M5: proper-ABI full qhee SMC sweep (95..96) ---------------------------- */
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

static void phaseM_sweep(void)
{
	struct assign_fx f;
	struct xregs c;
	unsigned int i;

	if (test_id && (test_id < 95 || test_id > 96))
		return;
	if (assign_setup(&f)) { EL2T("assign_setup failed"); return; }
	memset(f.ext, 0, PAGE_SIZE);

	if (want(95)) {
		TEST_BEGIN(95);
		for (i = 0; i < ARRAY_SIZE(smc_tab); i++) {
			do_smc(&c, 0x40000000ULL | smc_tab[i].id, smc_tab[i].arginfo,
			       0, 0, 0, f.extpa, 0, 0);
			EL2T("T95 smc 0x%08x arginfo=%#x -> x0=%llx x1=%llx x2=%llx x3=%llx",
			     smc_tab[i].id, smc_tab[i].arginfo, c.x[0], c.x[1], c.x[2], c.x[3]);
		}
		TEST_END(1);
	}
	if (want(96)) {
		/* assign again after full sweep to detect state side effects */
		TEST_BEGIN(96);
		assign_reset(&f);
		assign_call(&c, &f, f.sgpa, 16, f.srcpa, 4, f.dstpa, 24);
		dump("post-sweep assign src=2d dst=3", &c);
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
		phaseM_matrix();
		phaseM_sg_limits();
		phaseM_abi_seq();
		phaseM_smc_probes();
		phaseM_sweep();
		state_paint(PH_DONE, 0xff);
		EL2T("module load end (test_id=0)");
		return 0;
	}
	phaseM_matrix();
	phaseM_sg_limits();
	phaseM_abi_seq();
	phaseM_smc_probes();
	phaseM_sweep();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set M: qcom SCM arginfo ABI + qhee_hyp_assign)");
