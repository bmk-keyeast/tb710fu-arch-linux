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
 *                      (set T: EL1 PA accessibility probes, no kthreads/leak.
 *                       T1 own page, T2 fb, T3..14 claim(3->2d->3)+read+write,
 *                       T15..23 direct reads, T24..48 assign-or-read other regions,
 *                       T49..54 owned-by-2d read then claim+read, T55 write persist,
 *                       T56..71 transfer chains, T72..91 EL2 PA as SMC args,
 *                       T92..96 final reads/sanity.)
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

/* ============================ set T tests ======================================= */
/*
 * Set T: EL1 physical-memory accessibility probes (no kthreads, no 0c08 leak).
 *
 *  T1        own RAM page sanity (alloc_page + virt_to_phys + probe_read16)
 *  T2        framebuffer 0xd5100000 direct read
 *  T3-T14    assign(3->2d) -> claim(2d->3) -> read -> same-value write:
 *            cpusys/QHEE LOAD2 pages x8, gsync, trustui, oem, fb
 *  T15-T23   direct read without any assign: cpusys x6, gsync, trustui, oem
 *  T24-T48   assign(3->2d) attempt on non-HLOS regions; on success claim+read+write,
 *            on failure direct read: pvmfw, tz, smem, aop, rmtfs + hyp LOAD0 x8,
 *            gap x5, LOAD1 data x7
 *  T49-T54   assign 3->2d then read (owned by 2d), claim 2d->3 then read:
 *            cpusys x2, gsync, trustui, oem, fb
 *  T55       write-persistence test on 0x811ff000 (claim, magic write, read, restore)
 *  T56-T61   cpusys 3->X->3 X={31,32,34,35,36,3a} then read
 *  T62-T65   cpusys perm/chain variants (perm 0xff; 2d->3a; 2d->31; 2d->3d)
 *  T66-T71   other chains/read: gsync, trustui, oem, oem->3a, gsync->3d, cpusys x3
 *  T72-T91   EL2 PA as SMC argument probes (ext/dst/src/sg = hyp pages)
 *  T92-T96   final reads / sanity
 */
#include <linux/uaccess.h>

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

static void assign_call(struct xregs *c, struct assign_fx *f, u64 sg_pa, u64 sg_len,
			u64 src_pa, u64 src_len, u64 dst_pa, u64 dst_len)
{
	f->ext[0] = src_len;
	f->ext[1] = dst_pa;
	f->ext[2] = dst_len;
	f->ext[3] = 0;
	do_smc(c, 0x42000c16ULL, 0x1117ULL, sg_pa, sg_len, src_pa, f->extpa, 0, 0);
}

static noinline long probe_read16(u64 pa, u64 *v0, u64 *v1, const char **how)
{
	u64 b[2] = { 0, 0 };
	unsigned long off = (unsigned long)(pa & 0xfff);
	void *lin = __va(pa & PAGE_MASK);
	void *va;
	long r;

	if (off > PAGE_SIZE - 16)
		off = PAGE_SIZE - 16;
	r = copy_from_kernel_nofault(b, (u8 *)lin + off, sizeof(b));
	if (r == 0) {
		*v0 = b[0];
		*v1 = b[1];
		*how = "lin";
		return 0;
	}
	va = ioremap(pa & PAGE_MASK, PAGE_SIZE);
	if (!va) {
		*v0 = b[0];
		*v1 = b[1];
		*how = "map-null";
		return -ENOMEM;
	}
	r = copy_from_kernel_nofault(b, (u8 *)va + off, sizeof(b));
	iounmap(va);
	*v0 = b[0];
	*v1 = b[1];
	*how = "iomap";
	return r;
}

static noinline long probe_write8(u64 pa, u64 val)
{
	unsigned long off = (unsigned long)(pa & 0xfff);
	void *lin = __va(pa & PAGE_MASK);
	void *va;
	u64 v = val;

	if (off > PAGE_SIZE - 8)
		off = PAGE_SIZE - 8;
	pagefault_disable();
	__put_kernel_nofault((u8 *)lin + off, &v, u64, lin_fault);
	pagefault_enable();
	return 0;
lin_fault:
	pagefault_enable();
	va = ioremap(pa & PAGE_MASK, PAGE_SIZE);
	if (!va)
		return -ENOMEM;
	pagefault_disable();
	__put_kernel_nofault((u8 *)va + off, &v, u64, map_fault);
	pagefault_enable();
	iounmap(va);
	return 0;
map_fault:
	pagefault_enable();
	iounmap(va);
	return -EFAULT;
}

static u64 adir(struct assign_fx *f, struct xregs *c, u64 pa, u32 srcv, u32 dstv,
		u32 perm)
{
	assign_reset(f);
	*(u64 *)(f->sg + 0) = pa;
	*(u64 *)(f->sg + 8) = 0x1000;
	*(u32 *)(f->src + 0) = srcv;
	*(u32 *)(f->dst + 0) = dstv;
	*(u32 *)(f->dst + 4) = perm;
	assign_call(c, f, f->sgpa, 16, f->srcpa, 4, f->dstpa, 24);
	return c->x[0];
}

static void read_log(u64 pa, const char *tag)
{
	u64 v0, v1;
	const char *how = "?";
	long r;

	r = probe_read16(pa, &v0, &v1, &how);
	EL2T("T%02d %s %llx r=%ld how=%s v0=%llx v1=%llx", g_id, tag, pa, r, how,
	     v0, v1);
}

static void claim_probe(struct assign_fx *f, struct xregs *c, u64 pa)
{
	u64 v0, v1, r;
	const char *how = "?";
	long w;

	EL2T("T%02d AS %llx -> x0=%llx x1=%llx", g_id, pa,
	     (unsigned long long)adir(f, c, pa, 3, 0x2d, 7),
	     (unsigned long long)c->x[1]);
	if (c->x[0] != 0) {
		read_log(pa, "RD");
		return;
	}
	r = adir(f, c, pa, 0x2d, 3, 7);
	EL2T("T%02d CL %llx -> x0=%llx x1=%llx", g_id, pa,
	     (unsigned long long)r, (unsigned long long)c->x[1]);
	if (c->x[0] != 0)
		return;
	r = probe_read16(pa, &v0, &v1, &how);
	EL2T("T%02d R %llx r=%ld how=%s v0=%llx v1=%llx", g_id, pa, (long)r, how,
	     v0, v1);
	if (r == 0) {
		w = probe_write8(pa, v0);
		EL2T("T%02d W %llx r=%ld", g_id, pa, w);
	}
}

static void owned_probe(struct assign_fx *f, struct xregs *c, u64 pa)
{
	u64 v0, v1;
	const char *how = "?";
	long r;

	r = adir(f, c, pa, 3, 0x2d, 7);
	EL2T("T%02d AS %llx -> x0=%llx x1=%llx", g_id, pa,
	     (unsigned long long)r, (unsigned long long)c->x[1]);
	if (c->x[0] != 0) {
		read_log(pa, "RD");
		return;
	}
	r = probe_read16(pa, &v0, &v1, &how);
	EL2T("T%02d ROWN %llx r=%ld how=%s v0=%llx v1=%llx", g_id, pa, r, how,
	     v0, v1);
	r = adir(f, c, pa, 0x2d, 3, 7);
	EL2T("T%02d CL %llx -> x0=%llx x1=%llx", g_id, pa,
	     (unsigned long long)r, (unsigned long long)c->x[1]);
	if (c->x[0] == 0) {
		r = probe_read16(pa, &v0, &v1, &how);
		EL2T("T%02d R %llx r=%ld how=%s v0=%llx v1=%llx", g_id, pa, r,
		     how, v0, v1);
	}
}

static void hop(struct assign_fx *f, struct xregs *c, u64 pa, u32 srcv, u32 dstv,
		u32 perm)
{
	u64 r = adir(f, c, pa, srcv, dstv, perm);

	EL2T("T%02d %x->%x %llx -> x0=%llx x1=%llx", g_id, srcv, dstv, pa,
	     (unsigned long long)r, (unsigned long long)c->x[1]);
}

static void chain_probe(struct assign_fx *f, struct xregs *c, u64 pa, u32 mid)
{
	hop(f, c, pa, 3, mid, 7);
	hop(f, c, pa, mid, 3, 7);
	read_log(pa, "R");
}

static const u64 t_claim1[12] = {
	0x80e00000ULL, 0x80e01000ULL, 0x80e06000ULL, 0x80e065c0ULL,
	0x80e0a000ULL, 0x80e5d000ULL, 0x80e5e000ULL, 0x811ff000ULL,
	0x82600000ULL, 0xf3800000ULL, 0xf7c00000ULL, 0xd5100000ULL,
};

static const u64 t_direct[9] = {
	0x80e00000ULL, 0x80e01000ULL, 0x80e06000ULL, 0x80e065c0ULL,
	0x80e0a000ULL, 0x80e5d000ULL, 0x82600000ULL, 0xf3800000ULL,
	0xf7c00000ULL,
};

static const u64 t_other[25] = {
	0x824a0000ULL, 0xd8000000ULL, 0x81d00000ULL, 0x81c60000ULL,
	0xd7c00000ULL, 0x80000000ULL, 0x80001000ULL, 0x80017000ULL,
	0x80048000ULL, 0x8004b000ULL, 0x800a2000ULL, 0x800ad000ULL,
	0x800ff000ULL, 0x80100000ULL, 0x80109000ULL, 0x8010a000ULL,
	0x8010b000ULL, 0x801ff000ULL, 0x80200000ULL, 0x80210000ULL,
	0x80240000ULL, 0x8024a000ULL, 0x80250000ULL, 0x80257000ULL,
	0x80258000ULL,
};

static const u64 t_owned[6] = {
	0x80e00000ULL, 0x80e06000ULL, 0x82600000ULL, 0xf3800000ULL,
	0xf7c00000ULL, 0xd5100000ULL,
};

static void phaseT1(void)
{
	struct assign_fx f;
	struct xregs c;
	u64 v0, v1;
	const char *how = "?";
	long r;
	int i;

	if (test_id && (test_id < 1 || test_id > 23))
		return;
	if (want(1)) {
		struct page *pg = alloc_page(GFP_KERNEL | __GFP_ZERO);

		TEST_BEGIN(1);
		if (pg) {
			u8 *p = page_address(pg);

			*(u64 *)p = 0x1122334455667788ULL;
			r = probe_read16(virt_to_phys(p), &v0, &v1, &how);
			EL2T("T%02d own pa=%llx r=%ld how=%s v0=%llx v1=%llx mem=%llx",
			     g_id, (unsigned long long)virt_to_phys(p), r, how, v0,
			     v1, *(u64 *)p);
			__free_page(pg);
		} else {
			EL2T("T%02d alloc failed", g_id);
		}
		TEST_END(1);
	}
	if (want(2)) {
		TEST_BEGIN(2);
		read_log(0xd5100000ULL, "FB");
		TEST_END(1);
	}
	if (test_id == 0 || (test_id >= 3 && test_id <= 14)) {
		if (assign_setup(&f)) {
			EL2T("assign_setup failed");
		} else {
			for (i = 0; i < 12; i++) {
				int id = 3 + i;

				if (!want(id))
					continue;
				TEST_BEGIN(id);
				claim_probe(&f, &c, t_claim1[i]);
				TEST_END(1);
			}
		}
	}
	if (test_id == 0 || (test_id >= 15 && test_id <= 23)) {
		for (i = 0; i < 9; i++) {
			int id = 15 + i;

			if (!want(id))
				continue;
			TEST_BEGIN(id);
			read_log(t_direct[i], "D");
			TEST_END(1);
		}
	}
}

static void phaseT2(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 24 || test_id > 71))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (test_id == 0 || (test_id >= 24 && test_id <= 48)) {
		for (i = 0; i < 25; i++) {
			int id = 24 + i;

			if (!want(id))
				continue;
			TEST_BEGIN(id);
			claim_probe(&f, &c, t_other[i]);
			TEST_END(1);
		}
	}
	if (test_id == 0 || (test_id >= 49 && test_id <= 54)) {
		for (i = 0; i < 6; i++) {
			int id = 49 + i;

			if (!want(id))
				continue;
			TEST_BEGIN(id);
			owned_probe(&f, &c, t_owned[i]);
			TEST_END(1);
		}
	}
	if (want(55)) {
		u64 v0, v1, w0;
		const char *how = "?";
		long r1, r2, r3, w;

		TEST_BEGIN(55);
		hop(&f, &c, 0x811ff000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x811ff000ULL, 0x2d, 3, 7);
		if (c.x[0] == 0) {
			r1 = probe_read16(0x811ff000ULL, &v0, &v1, &how);
			EL2T("T%02d R0 r=%ld how=%s v0=%llx v1=%llx", g_id, r1,
			     how, v0, v1);
			w = probe_write8(0x811ff000ULL, 0x454c32544d414749ULL);
			r2 = probe_read16(0x811ff000ULL, &w0, &v1, &how);
			EL2T("T%02d WR r=%ld RR r=%ld how=%s v0=%llx", g_id, w,
			     r2, how, w0);
			w = probe_write8(0x811ff000ULL, v0);
			r3 = probe_read16(0x811ff000ULL, &w0, &v1, &how);
			EL2T("T%02d REST r=%ld RR r=%ld how=%s v0=%llx", g_id, w,
			     r3, how, w0);
		}
		TEST_END(1);
	}
	if (want(56)) { TEST_BEGIN(56); chain_probe(&f, &c, 0x80e00000ULL, 0x31); TEST_END(1); }
	if (want(57)) { TEST_BEGIN(57); chain_probe(&f, &c, 0x80e00000ULL, 0x32); TEST_END(1); }
	if (want(58)) { TEST_BEGIN(58); chain_probe(&f, &c, 0x80e00000ULL, 0x34); TEST_END(1); }
	if (want(59)) { TEST_BEGIN(59); chain_probe(&f, &c, 0x80e00000ULL, 0x35); TEST_END(1); }
	if (want(60)) { TEST_BEGIN(60); chain_probe(&f, &c, 0x80e00000ULL, 0x36); TEST_END(1); }
	if (want(61)) { TEST_BEGIN(61); chain_probe(&f, &c, 0x80e00000ULL, 0x3a); TEST_END(1); }
	if (want(62)) {
		TEST_BEGIN(62);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 0xff);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 3, 7);
		read_log(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(63)) {
		TEST_BEGIN(63);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 0x3a, 7);
		hop(&f, &c, 0x80e00000ULL, 0x3a, 3, 7);
		read_log(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(64)) {
		TEST_BEGIN(64);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 0x31, 7);
		hop(&f, &c, 0x80e00000ULL, 0x31, 3, 7);
		read_log(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(65)) {
		TEST_BEGIN(65);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 0x3d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x3d, 3, 7);
		read_log(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(66)) { TEST_BEGIN(66); chain_probe(&f, &c, 0x82600000ULL, 0x2d); TEST_END(1); }
	if (want(67)) { TEST_BEGIN(67); chain_probe(&f, &c, 0xf3800000ULL, 0x2d); TEST_END(1); }
	if (want(68)) { TEST_BEGIN(68); chain_probe(&f, &c, 0xf7c00000ULL, 0x2d); TEST_END(1); }
	if (want(69)) { TEST_BEGIN(69); chain_probe(&f, &c, 0xf7c00000ULL, 0x3a); TEST_END(1); }
	if (want(70)) { TEST_BEGIN(70); chain_probe(&f, &c, 0x82600000ULL, 0x3d); TEST_END(1); }
	if (want(71)) {
		TEST_BEGIN(71);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 3, 7);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 3, 7);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 3, 7);
		read_log(0x80e00000ULL, "R");
		TEST_END(1);
	}
}

struct t_arg {
	int kind; /* 0=ext_pa, 1=dst_pa(ext[1]), 2=src_pa, 3=sg_pa */
	u64 v;
	const char *nm;
};

static const struct t_arg t_args[20] = {
	{ 0, 0x80001000ULL, "ext=80001000" },
	{ 0, 0x80100000ULL, "ext=80100000" },
	{ 0, 0x80200000ULL, "ext=80200000" },
	{ 0, 0x80250000ULL, "ext=80250000" },
	{ 0, 0x80e00000ULL, "ext=80e00000" },
	{ 0, 0x80dff000ULL, "ext=80dff000" },
	{ 1, 0x80000000ULL, "dst=80000000" },
	{ 1, 0x80001000ULL, "dst=80001000" },
	{ 1, 0x80200000ULL, "dst=80200000" },
	{ 1, 0x80e00000ULL, "dst=80e00000" },
	{ 2, 0x80000000ULL, "src=80000000" },
	{ 2, 0x80001000ULL, "src=80001000" },
	{ 2, 0x80200000ULL, "src=80200000" },
	{ 2, 0x80e00000ULL, "src=80e00000" },
	{ 3, 0x80001000ULL, "sg=80001000" },
	{ 3, 0x80200000ULL, "sg=80200000" },
	{ 3, 0x80e00000ULL, "sg=80e00000" },
	{ 0, 0x80017000ULL, "ext=80017000" },
	{ 0, 0x8004b000ULL, "ext=8004b000" },
	{ 0, 0x800ad000ULL, "ext=800ad000" },
};

static void arg_probe(struct assign_fx *f, struct xregs *c, const struct t_arg *a)
{
	u64 sg = f->sgpa, src = f->srcpa, ext = f->extpa;

	assign_reset(f);
	*(u64 *)(f->sg + 0) = f->mempa[0];
	*(u64 *)(f->sg + 8) = 0x1000;
	*(u32 *)(f->src + 0) = 3;
	*(u32 *)(f->dst + 0) = 0x2d;
	*(u32 *)(f->dst + 4) = 7;
	f->ext[0] = 4;
	f->ext[1] = f->dstpa;
	f->ext[2] = 24;
	f->ext[3] = 0;
	if (a->kind == 0)
		ext = a->v;
	else if (a->kind == 1)
		f->ext[1] = a->v;
	else if (a->kind == 2)
		src = a->v;
	else
		sg = a->v;
	do_smc(c, 0x42000c16ULL, 0x1117ULL, sg, 16, src, ext, 0, 0);
	EL2T("T%02d ARG %s -> x0=%llx x1=%llx", g_id, a->nm,
	     (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
}

static void phaseT3(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 72 || test_id > 96))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (i = 0; i < 20; i++) {
		int id = 72 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		arg_probe(&f, &c, &t_args[i]);
		TEST_END(1);
	}
	if (want(92)) {
		TEST_BEGIN(92);
		read_log(0x80e00000ULL, "R");
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d H -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(93)) {
		TEST_BEGIN(93);
		read_log(0x8024a000ULL, "R");
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d H -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
	if (want(94)) {
		TEST_BEGIN(94);
		hop(&f, &c, f.mempa[0], 3, 0x2d, 7);
		hop(&f, &c, f.mempa[0], 0x2d, 3, 7);
		read_log(f.mempa[0], "R");
		TEST_END(1);
	}
	if (want(95)) {
		TEST_BEGIN(95);
		claim_probe(&f, &c, 0x80e06000ULL);
		TEST_END(1);
	}
	if (want(96)) {
		TEST_BEGIN(96);
		read_log(0x80e00000ULL, "R");
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d HVC id -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d H -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set T)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	state_init();
	phaseT1();
	phaseT2();
	phaseT3();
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set T: EL1 PA accessibility + claim read/write + EL2 PA args)");
