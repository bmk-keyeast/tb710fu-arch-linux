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
 *                      (set U: safe EL1 PA probes via die notifier (catches injected
 *                       SEA); T1 self-test, T2..29 pre-assign baseline reads,
 *                       T30..36 assign/claim cycles + write, T37..44 transfer chains,
 *                       T45..50 protected assign attempts, T51..57 scans,
 *                       T58..72 write-while-owned/other dst VMIDs, T73..95 EL2 PA
 *                       as SMC args, T96 final.)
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

/* ============================ set U tests ======================================= */
/*
 * Set U: safe EL1 physical-memory probing; no kthreads, no 0c08 leak.
 *
 * Gunyah injects stage-2 faults from HLOS as synchronous external aborts (SEA),
 * which arm64 do_sea() does not fix up via the extable.  This set registers a
 * die notifier and performs single ldr/str instructions with IRQs disabled:
 * on a DIE_OOPS from our own probe task we skip the faulting instruction
 * (regs->pc += 4) and return NOTIFY_STOP, so the probe reports -EFAULT instead
 * of killing the kernel.  T1 self-tests this on 0x824a0000 (pvmfw, not mapped
 * in HLOS stage-2 as proven by set T T24).
 *
 *  T1        own page read (lin) + self-test fault probe on 0x824a0000
 *  T2-T29    baseline reads BEFORE any assign in this boot:
 *            fb, cpusys x8, gsync, trustui, oem, smem, aop, rmtfs, pvmfw, tz,
 *            hyp 0x80000000/0x80001000/0x80017000/0x80048000/0x800ad000/
 *            0x800ff000/0x80100000/0x80200000/0x8024a000/0x80257000/0x80df0000
 *  T30-T36   cycle test per page (cpusys 0x80e00000, 0x80e06000, 0x811ff000,
 *            gsync, trustui, oem, fb): R0 -> assign 3->2d -> ROWN -> claim
 *            2d->3 -> R1 -> write magic -> R2 -> restore -> REST
 *  T37-T44   cpusys 0x80e00000 chains: 3->{31,32,34,35,36,3a}->3 read;
 *            3->2d perm 0xff -> 2d->3; 3->2d->3a->3 read
 *  T45-T50   assign 3->2d attempt + safe read on pvmfw, tz, smem, aop, rmtfs,
 *            hyp 0x80000000
 *  T51-T57   scans: cpusys stride 64K and 4K, fb 1M, gsync 4K, trustui 1M,
 *            oem 1M, hyp 1M (14 pages)
 *  T58-T60   write-while-owned on 0x811ff000 and gsync; chain 3->2d->31->3
 *  T61-T66   hyp 0x80000000 assign 3->{31,32,34,35,36,3a} -> claim back -> read
 *  T67-T72   pvmfw/tz/smem assign via dst 2d/31/3a + safe read
 *  T73-T95   EL2 PA as SMC arguments (ext/dst/src/sg; cpusys first)
 *  T96       final read 0x80e00000 + health + HVC identify
 */
#include <linux/kdebug.h>
#include <linux/notifier.h>
#include <linux/sched.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>

#define NPAGES 16
#define U_MAGIC 0x454c32544d414749ULL	/* "IGAM2LE" */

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

/* ---- safe probe: skip faulting instruction via die notifier ---- */
static struct task_struct *u_ptask;
static volatile int u_phit;

static int u_die_cb(struct notifier_block *nb, unsigned long val, void *data)
{
	struct die_args *args = data;

	if (val != DIE_OOPS || !args || !args->regs)
		return NOTIFY_DONE;
	if (u_ptask != current)
		return NOTIFY_DONE;
	u_phit = 1;
	args->regs->pc += 4;
	return NOTIFY_STOP;
}

static struct notifier_block u_die_nb = {
	.notifier_call = u_die_cb,
};

static noinline long sread64(void *addr, u64 *out)
{
	unsigned long flags;
	u64 v = 0;
	int hit;

	preempt_disable();
	local_irq_save(flags);
	u_ptask = current;
	u_phit = 0;
	barrier();
	asm volatile("ldr %0, [%1]\n" : "=r"(v) : "r"(addr) : "memory");
	barrier();
	hit = u_phit;
	u_ptask = NULL;
	local_irq_restore(flags);
	preempt_enable();
	if (hit)
		return -EFAULT;
	*out = v;
	return 0;
}

static noinline long swrite64(void *addr, u64 val)
{
	unsigned long flags;
	int hit;

	preempt_disable();
	local_irq_save(flags);
	u_ptask = current;
	u_phit = 0;
	barrier();
	asm volatile("str %1, [%0]\n" : : "r"(addr), "r"(val) : "memory");
	barrier();
	hit = u_phit;
	u_ptask = NULL;
	local_irq_restore(flags);
	preempt_enable();
	return hit ? -EFAULT : 0;
}

static noinline long pr64(u64 pa, u64 *out, const char **how)
{
	unsigned long off = (unsigned long)(pa & 0xfff);
	u64 v = 0;
	void *va;
	long r;

	if (off > PAGE_SIZE - 8)
		off = PAGE_SIZE - 8;
	if (pa >= 0x100000000ULL) {
		r = sread64((u8 *)__va(pa & PAGE_MASK) + off, &v);
		if (r == 0) {
			*out = v;
			*how = "lin";
			return 0;
		}
	}
	va = ioremap(pa & PAGE_MASK, PAGE_SIZE);
	if (!va) {
		*out = 0;
		*how = "map-null";
		return -ENOMEM;
	}
	r = sread64((u8 *)va + off, &v);
	iounmap(va);
	if (r == 0) {
		*out = v;
		*how = "iomap";
		return 0;
	}
	*out = 0;
	*how = "fault";
	return -EFAULT;
}

static noinline long prw64(u64 pa, u64 val, const char **how)
{
	unsigned long off = (unsigned long)(pa & 0xfff);
	void *va;
	long r;

	if (off > PAGE_SIZE - 8)
		off = PAGE_SIZE - 8;
	if (pa >= 0x100000000ULL) {
		r = swrite64((u8 *)__va(pa & PAGE_MASK) + off, val);
		if (r == 0) {
			*how = "lin";
			return 0;
		}
	}
	va = ioremap(pa & PAGE_MASK, PAGE_SIZE);
	if (!va) {
		*how = "map-null";
		return -ENOMEM;
	}
	r = swrite64((u8 *)va + off, val);
	iounmap(va);
	*how = (r == 0) ? "iomap" : "fault";
	return r;
}

static void rlog(u64 pa, const char *tag)
{
	u64 v = 0;
	const char *how = "?";
	long r = pr64(pa, &v, &how);

	EL2T("T%02d %s %llx r=%ld how=%s v0=%llx", g_id, tag, pa, r, how, v);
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

static void hop(struct assign_fx *f, struct xregs *c, u64 pa, u32 srcv, u32 dstv,
		u32 perm)
{
	u64 r = adir(f, c, pa, srcv, dstv, perm);

	EL2T("T%02d %x->%x %llx -> x0=%llx x1=%llx", g_id, srcv, dstv, pa,
	     (unsigned long long)r, (unsigned long long)c->x[1]);
}

static void cycle_probe(struct assign_fx *f, struct xregs *c, u64 pa)
{
	u64 v0 = 0, v1 = 0, v2 = 0, v3 = 0, orig;
	const char *h0 = "?", *h1 = "?", *h2 = "?", *h3 = "?", *wh = "?";
	long r0, r1, r2, r3, w;
	u64 x;

	r0 = pr64(pa, &v0, &h0);
	EL2T("T%02d R0 %llx r=%ld how=%s v=%llx", g_id, pa, r0, h0, v0);
	x = adir(f, c, pa, 3, 0x2d, 7);
	EL2T("T%02d AS %llx -> x0=%llx x1=%llx", g_id, pa,
	     (unsigned long long)x, (unsigned long long)c->x[1]);
	r1 = pr64(pa, &v1, &h1);
	EL2T("T%02d ROWN %llx r=%ld how=%s v=%llx", g_id, pa, r1, h1, v1);
	x = adir(f, c, pa, 0x2d, 3, 7);
	EL2T("T%02d CL %llx -> x0=%llx x1=%llx", g_id, pa,
	     (unsigned long long)x, (unsigned long long)c->x[1]);
	r2 = pr64(pa, &v2, &h2);
	EL2T("T%02d R1 %llx r=%ld how=%s v=%llx", g_id, pa, r2, h2, v2);
	orig = (r0 == 0) ? v0 : v2;
	w = prw64(pa, U_MAGIC, &wh);
	r3 = pr64(pa, &v3, &h3);
	EL2T("T%02d W r=%ld how=%s R2 r=%ld how=%s v=%llx", g_id, w, wh, r3, h3,
	     v3);
	w = prw64(pa, orig, &wh);
	EL2T("T%02d REST r=%ld how=%s", g_id, w, wh);
}

static void scan_region(const char *nm, u64 base, u64 size, u64 stride)
{
	u64 off, v = 0, first = 0, firstv = 0;
	const char *how = "?";
	long r;
	int ok = 0, bad = 0, nz = 0;

	for (off = 0; off < size; off += stride) {
		r = pr64(base + off, &v, &how);
		if (r == 0) {
			ok++;
			if (v) {
				nz++;
				if (!first) {
					first = base + off;
					firstv = v;
				}
			}
		} else {
			bad++;
		}
	}
	EL2T("T%02d SCAN %s %llx sz=%llx st=%llx ok=%d bad=%d nz=%d first=%llx v=%llx",
	     g_id, nm, base, size, stride, ok, bad, nz, first, firstv);
}

static const u64 u_base[28] = {
	0xd5100000ULL,
	0x80e00000ULL, 0x80e01000ULL, 0x80e06000ULL, 0x80e065c0ULL,
	0x80e0a000ULL, 0x80e5d000ULL, 0x80e5e000ULL, 0x811ff000ULL,
	0x82600000ULL, 0xf3800000ULL, 0xf7c00000ULL,
	0x81d00000ULL, 0x81c60000ULL, 0xd7c00000ULL, 0x824a0000ULL,
	0xd8000000ULL,
	0x80000000ULL, 0x80001000ULL, 0x80017000ULL, 0x80048000ULL,
	0x800ad000ULL, 0x800ff000ULL, 0x80100000ULL, 0x80200000ULL,
	0x8024a000ULL, 0x80257000ULL, 0x80df0000ULL,
};

static const u64 u_cyc[7] = {
	0x80e00000ULL, 0x80e06000ULL, 0x811ff000ULL, 0x82600000ULL,
	0xf3800000ULL, 0xf7c00000ULL, 0xd5100000ULL,
};

static const u64 u_prot[6] = {
	0x824a0000ULL, 0xd8000000ULL, 0x81d00000ULL, 0x81c60000ULL,
	0xd7c00000ULL, 0x80000000ULL,
};

static const u32 u_hypdst[6] = { 0x31, 0x32, 0x34, 0x35, 0x36, 0x3a };

static void phaseU1(void)
{
	struct page *pg;
	u64 v = 0;
	const char *how = "?";
	long r;
	int i;

	if (test_id && (test_id < 1 || test_id > 29))
		return;
	if (want(1)) {
		TEST_BEGIN(1);
		pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (pg) {
			u8 *p = page_address(pg);

			*(u64 *)p = 0x1122334455667788ULL;
			r = pr64(virt_to_phys(p), &v, &how);
			EL2T("T%02d own pa=%llx r=%ld how=%s v=%llx", g_id,
			     (unsigned long long)virt_to_phys(p), r, how, v);
			__free_page(pg);
		} else {
			EL2T("T%02d alloc failed", g_id);
		}
		r = pr64(0x824a0000ULL, &v, &how);
		EL2T("T%02d SELFTEST pvmfw r=%ld how=%s v=%llx", g_id, r, how, v);
		TEST_END(1);
	}
	for (i = 0; i < 28; i++) {
		int id = 2 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		rlog(u_base[i], "B");
		TEST_END(1);
	}
}

static void phaseU2(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 30 || test_id > 72))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	if (test_id == 0 || (test_id >= 30 && test_id <= 36)) {
		for (i = 0; i < 7; i++) {
			int id = 30 + i;

			if (!want(id))
				continue;
			TEST_BEGIN(id);
			cycle_probe(&f, &c, u_cyc[i]);
			TEST_END(1);
		}
	}
	if (want(37)) {
		TEST_BEGIN(37);
		hop(&f, &c, 0x80e00000ULL, 3, 0x31, 7);
		hop(&f, &c, 0x80e00000ULL, 0x31, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(38)) {
		TEST_BEGIN(38);
		hop(&f, &c, 0x80e00000ULL, 3, 0x32, 7);
		hop(&f, &c, 0x80e00000ULL, 0x32, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(39)) {
		TEST_BEGIN(39);
		hop(&f, &c, 0x80e00000ULL, 3, 0x34, 7);
		hop(&f, &c, 0x80e00000ULL, 0x34, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(40)) {
		TEST_BEGIN(40);
		hop(&f, &c, 0x80e00000ULL, 3, 0x35, 7);
		hop(&f, &c, 0x80e00000ULL, 0x35, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(41)) {
		TEST_BEGIN(41);
		hop(&f, &c, 0x80e00000ULL, 3, 0x36, 7);
		hop(&f, &c, 0x80e00000ULL, 0x36, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(42)) {
		TEST_BEGIN(42);
		hop(&f, &c, 0x80e00000ULL, 3, 0x3a, 7);
		hop(&f, &c, 0x80e00000ULL, 0x3a, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(43)) {
		TEST_BEGIN(43);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 0xff);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (want(44)) {
		TEST_BEGIN(44);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 0x3a, 7);
		hop(&f, &c, 0x80e00000ULL, 0x3a, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (test_id == 0 || (test_id >= 45 && test_id <= 50)) {
		for (i = 0; i < 6; i++) {
			int id = 45 + i;

			if (!want(id))
				continue;
			TEST_BEGIN(id);
			hop(&f, &c, u_prot[i], 3, 0x2d, 7);
			rlog(u_prot[i], "R");
			TEST_END(1);
		}
	}
	if (want(51)) { TEST_BEGIN(51); scan_region("cpusys", 0x80e00000ULL, 0x400000ULL, 0x10000ULL); TEST_END(1); }
	if (want(52)) { TEST_BEGIN(52); scan_region("fb", 0xd5100000ULL, 0x1900000ULL, 0x100000ULL); TEST_END(1); }
	if (want(53)) { TEST_BEGIN(53); scan_region("gsync", 0x82600000ULL, 0x100000ULL, 0x1000ULL); TEST_END(1); }
	if (want(54)) { TEST_BEGIN(54); scan_region("trustui", 0xf3800000ULL, 0x4400000ULL, 0x100000ULL); TEST_END(1); }
	if (want(55)) { TEST_BEGIN(55); scan_region("oem", 0xf7c00000ULL, 0x4c00000ULL, 0x100000ULL); TEST_END(1); }
	if (want(56)) { TEST_BEGIN(56); scan_region("cpusys4k", 0x80e00000ULL, 0x400000ULL, 0x1000ULL); TEST_END(1); }
	if (want(57)) { TEST_BEGIN(57); scan_region("hyp1m", 0x80000000ULL, 0xe00000ULL, 0x100000ULL); TEST_END(1); }
	if (want(58)) {
		u64 pa = 0x811ff000ULL, v0 = 0, v1 = 0, orig;
		const char *how = "?", *wh = "?";
		long r, w;
		u64 x;

		TEST_BEGIN(58);
		r = pr64(pa, &v0, &how);
		orig = v0;
		EL2T("T%02d R0 %llx r=%ld how=%s v=%llx", g_id, pa, r, how, v0);
		x = adir(&f, &c, pa, 3, 0x2d, 7);
		EL2T("T%02d AS -> x0=%llx x1=%llx", g_id, (unsigned long long)x,
		     (unsigned long long)c.x[1]);
		w = prw64(pa, U_MAGIC, &wh);
		EL2T("T%02d WOWN magic -> r=%ld how=%s", g_id, w, wh);
		x = adir(&f, &c, pa, 0x2d, 3, 7);
		EL2T("T%02d CL -> x0=%llx x1=%llx", g_id, (unsigned long long)x,
		     (unsigned long long)c.x[1]);
		r = pr64(pa, &v1, &how);
		EL2T("T%02d R1 r=%ld how=%s v=%llx", g_id, r, how, v1);
		w = prw64(pa, orig, &wh);
		EL2T("T%02d REST r=%ld how=%s", g_id, w, wh);
		TEST_END(1);
	}
	if (want(59)) {
		u64 pa = 0x82600000ULL, v0 = 0, v1 = 0, orig;
		const char *how = "?", *wh = "?";
		long r, w;
		u64 x;

		TEST_BEGIN(59);
		r = pr64(pa, &v0, &how);
		orig = v0;
		EL2T("T%02d R0 %llx r=%ld how=%s v=%llx", g_id, pa, r, how, v0);
		x = adir(&f, &c, pa, 3, 0x2d, 7);
		EL2T("T%02d AS -> x0=%llx x1=%llx", g_id, (unsigned long long)x,
		     (unsigned long long)c.x[1]);
		w = prw64(pa, U_MAGIC, &wh);
		EL2T("T%02d WOWN magic -> r=%ld how=%s", g_id, w, wh);
		x = adir(&f, &c, pa, 0x2d, 3, 7);
		EL2T("T%02d CL -> x0=%llx x1=%llx", g_id, (unsigned long long)x,
		     (unsigned long long)c.x[1]);
		r = pr64(pa, &v1, &how);
		EL2T("T%02d R1 r=%ld how=%s v=%llx", g_id, r, how, v1);
		w = prw64(pa, orig, &wh);
		EL2T("T%02d REST r=%ld how=%s", g_id, w, wh);
		TEST_END(1);
	}
	if (want(60)) {
		TEST_BEGIN(60);
		hop(&f, &c, 0x80e00000ULL, 3, 0x2d, 7);
		hop(&f, &c, 0x80e00000ULL, 0x2d, 0x31, 7);
		hop(&f, &c, 0x80e00000ULL, 0x31, 3, 7);
		rlog(0x80e00000ULL, "R");
		TEST_END(1);
	}
	if (test_id == 0 || (test_id >= 61 && test_id <= 66)) {
		for (i = 0; i < 6; i++) {
			int id = 61 + i;
			u64 x;

			if (!want(id))
				continue;
			TEST_BEGIN(id);
			x = adir(&f, &c, 0x80000000ULL, 3, u_hypdst[i], 7);
			EL2T("T%02d 3->%x hyp -> x0=%llx x1=%llx", g_id,
			     u_hypdst[i], (unsigned long long)x,
			     (unsigned long long)c.x[1]);
			if (x == 0) {
				hop(&f, &c, 0x80000000ULL, u_hypdst[i], 3, 7);
			}
			rlog(0x80000000ULL, "R");
			TEST_END(1);
		}
	}
	if (want(67)) {
		TEST_BEGIN(67);
		hop(&f, &c, 0x824a0000ULL, 3, 0x2d, 7);
		rlog(0x824a0000ULL, "R");
		TEST_END(1);
	}
	if (want(68)) {
		TEST_BEGIN(68);
		hop(&f, &c, 0x824a0000ULL, 3, 0x31, 7);
		rlog(0x824a0000ULL, "R");
		TEST_END(1);
	}
	if (want(69)) {
		TEST_BEGIN(69);
		hop(&f, &c, 0x824a0000ULL, 3, 0x3a, 7);
		rlog(0x824a0000ULL, "R");
		TEST_END(1);
	}
	if (want(70)) {
		TEST_BEGIN(70);
		hop(&f, &c, 0xd8000000ULL, 3, 0x2d, 7);
		rlog(0xd8000000ULL, "R");
		TEST_END(1);
	}
	if (want(71)) {
		TEST_BEGIN(71);
		hop(&f, &c, 0xd8000000ULL, 3, 0x31, 7);
		rlog(0xd8000000ULL, "R");
		TEST_END(1);
	}
	if (want(72)) {
		TEST_BEGIN(72);
		hop(&f, &c, 0x81d00000ULL, 3, 0x2d, 7);
		rlog(0x81d00000ULL, "R");
		TEST_END(1);
	}
}

struct u_arg {
	int kind; /* 0=ext_pa, 1=dst_pa(ext[1]), 2=src_pa, 3=sg_pa */
	u64 v;
	const char *nm;
};

static const struct u_arg u_args[23] = {
	{ 0, 0x80e00000ULL, "ext=80e00000" },
	{ 1, 0x80e00000ULL, "dst=80e00000" },
	{ 2, 0x80e00000ULL, "src=80e00000" },
	{ 3, 0x80e00000ULL, "sg=80e00000" },
	{ 0, 0x80001000ULL, "ext=80001000" },
	{ 0, 0x80010000ULL, "ext=80010000" },
	{ 0, 0x80100000ULL, "ext=80100000" },
	{ 0, 0x80200000ULL, "ext=80200000" },
	{ 0, 0x80250000ULL, "ext=80250000" },
	{ 0, 0x80dff000ULL, "ext=80dff000" },
	{ 0, 0x80017000ULL, "ext=80017000" },
	{ 0, 0x8004b000ULL, "ext=8004b000" },
	{ 0, 0x800ad000ULL, "ext=800ad000" },
	{ 1, 0x80000000ULL, "dst=80000000" },
	{ 1, 0x80001000ULL, "dst=80001000" },
	{ 1, 0x80200000ULL, "dst=80200000" },
	{ 2, 0x80000000ULL, "src=80000000" },
	{ 2, 0x80001000ULL, "src=80001000" },
	{ 2, 0x80200000ULL, "src=80200000" },
	{ 3, 0x80001000ULL, "sg=80001000" },
	{ 3, 0x80200000ULL, "sg=80200000" },
	{ 3, 0x80e065c0ULL, "sg=80e065c0" },
	{ 0, 0x8010a000ULL, "ext=8010a000" },
};

static void arg_probe(struct assign_fx *f, struct xregs *c, const struct u_arg *a)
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

static void phaseU3(void)
{
	struct assign_fx f;
	struct xregs c;
	int i;

	if (test_id && (test_id < 73 || test_id > 96))
		return;
	if (assign_setup(&f)) {
		EL2T("assign_setup failed");
		return;
	}
	for (i = 0; i < 23; i++) {
		int id = 73 + i;

		if (!want(id))
			continue;
		TEST_BEGIN(id);
		arg_probe(&f, &c, &u_args[i]);
		TEST_END(1);
	}
	if (want(96)) {
		TEST_BEGIN(96);
		rlog(0x80e00000ULL, "R");
		do_smc(&c, 0x42000403ULL, 2, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d H -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		hvc_0x6000(&c, 0x5100000000008001ULL, 0, 0, 0, 0, 0, 0, 0);
		EL2T("T%02d HVC id -> x0=%llx x1=%llx", g_id,
		     (unsigned long long)c.x[0], (unsigned long long)c.x[1]);
		TEST_END(1);
	}
}

static int __init el2test_init(void)
{
	EL2T("module load start (linux %u.%u.%u test_id=%d, set U)",
	     (LINUX_VERSION_CODE >> 16) & 0xff, (LINUX_VERSION_CODE >> 8) & 0xff,
	     LINUX_VERSION_CODE & 0xff, test_id);
	if (test_id < 0 || test_id > 96) {
		EL2T("invalid test_id=%d", test_id);
		return -EINVAL;
	}
	register_die_notifier(&u_die_nb);
	state_init();
	phaseU1();
	phaseU2();
	phaseU3();
	unregister_die_notifier(&u_die_nb);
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
MODULE_DESCRIPTION("EL1->EL2 interface probe (set U: safe EL1 PA probing via die notifier + assign/claim effects + EL2 PA arg probes)");
