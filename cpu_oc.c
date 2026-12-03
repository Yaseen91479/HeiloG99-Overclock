// SPDX-License-Identifier: GPL-2.0
/*
 * cpu_oc - experimental CPU max-frequency raise for MT6789 (Helio G99), Galaxy A07.
 * Default is dry-run (apply=0): it only prints what it finds to dmesg.
 *
 * Params:
 *   apply=1          really change things (default 0 = dump only)
 *   little_khz=N     new max for policy0 (CPU0..5)   e.g. 2100000
 *   big_khz=N        new max for policy6 (CPU6..7)   e.g. 2300000
 *   little_dv=N      extra voltage for the raised little row, unit = 10 uV
 *                    (625 = 6.25 mV step, 5000 = +50 mV). 0 = unchanged.
 *   big_dv=N         same for the big cluster
 *   test_cpu=N       voltage test: which cluster (0 = little, 6 = big)
 *   test_mhz=N       voltage test: LUT row to change, must be BELOW the stock max
 *                    (e.g. 725). Needs apply=1
 *   test_dv=N        voltage test: extra voltage for that row, unit = 10 uV
 *                    (5000 = +50 mV, max 6250). Restored when the module is removed
 *   dump_pa=N        read-only: print the non-zero 32-byte lines of a physical range
 *   dump_len=N       length of that range in bytes (max 0x40000)
 *   poke_pa=A,B      write one byte at up to 2 physical addresses INSIDE the mcupm
 *   poke_val=X,Y     SRAM (0x0c540000..0x0c55ffff) with the values X,Y (0..255).
 *                    Needs apply=1. The old bytes are restored when the module is removed
 *   a_get/a_put/a_qos  kernel symbol addresses, filled in by the loader
 *
 * LUT row format (32 bit):
 *   bits 11:0   frequency in MHz
 *   bits 28:12  voltage, unit 10 uV (step 625 = 6.25 mV)
 *   bits 31:29  posdiv (not touched)
 */
#define pr_fmt(fmt) "cpu_oc: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/cpufreq.h>
#include <linux/pm_qos.h>
#include <linux/plist.h>
#include <linux/io.h>
#include <linux/workqueue.h>

#define LUT_ROWS	32
#define LUT_SIZE	0x120
#define LUT_FREQ_MASK	0xfffU		/* MHz in bits 11:0 */
#define LUT_VOLT_SHIFT	12
#define LUT_VOLT_MASK	0x1ffffU	/* bits 28:12, unit 10 uV */
#define VOLT_STEP	625		/* 6.25 mV */
#define MAX_DV		10000		/* safety: at most +100 mV (unit 10 uV) */
#define MAX_VOLT	95000		/* safety: never above 950 mV (unit 10 uV) */
#define MAX_TEST_DV	6250		/* voltage test: at most +62.5 mV */
#define MAX_DUMP	0x40000		/* dump: at most 256 KiB */
#define SRAM_BASE	0x0c540000UL	/* mcupm SRAM, AP view */
#define SRAM_SIZE	0x20000UL
#define MAX_REQ		16
#define MAX_STEP_KHZ	800000		/* safety: refuse bigger jumps */

static bool apply;
static ulong little_khz, big_khz, little_dv, big_dv;
static ulong test_cpu, test_mhz, test_dv;
static ulong dump_pa, dump_len;
static ulong poke_pa[2], poke_val[2];
static int npoke_pa, npoke_val;
static ulong a_get, a_put, a_qos, a_addn, a_remn;
static uint resets;		/* how many times something lowered a request back */
module_param(resets, uint, 0444);
module_param(apply, bool, 0444);
module_param(little_khz, ulong, 0444);
module_param(big_khz, ulong, 0444);
module_param(little_dv, ulong, 0444);
module_param(big_dv, ulong, 0444);
module_param(test_cpu, ulong, 0444);
module_param(test_mhz, ulong, 0444);
module_param(test_dv, ulong, 0444);
module_param(dump_pa, ulong, 0444);
module_param(dump_len, ulong, 0444);
module_param_array(poke_pa, ulong, &npoke_pa, 0444);
module_param_array(poke_val, ulong, &npoke_val, 0444);
module_param(a_get, ulong, 0444);
module_param(a_put, ulong, 0444);
module_param(a_qos, ulong, 0444);
module_param(a_addn, ulong, 0444);
module_param(a_remn, ulong, 0444);

static struct cpufreq_policy *(*p_get)(unsigned int cpu);
static void (*p_put)(struct cpufreq_policy *policy);
static int (*p_qos)(struct freq_qos_request *req, s32 value);
static int (*p_addn)(struct freq_constraints *qos, enum freq_qos_req_type type,
		     struct notifier_block *nb);
static int (*p_remn)(struct freq_constraints *qos, enum freq_qos_req_type type,
		     struct notifier_block *nb);

struct dom {
	int cpu;
	phys_addr_t lut_pa;
	ulong *new_khz;
	ulong *dv;
	struct cpufreq_policy *pol;
	struct cpufreq_frequency_table *ent;
	void __iomem *lut;
	unsigned int old_khz;
	int lut_row;
	u32 lut_orig;
	int tst_row;		/* voltage-test row, -1 = none */
	u32 tst_orig;
	bool applied;
	bool nb_on;
	struct notifier_block nb;
};

static struct dom doms[2] = {
	{ .cpu = 0, .lut_pa = 0x11bc10, .new_khz = &little_khz, .dv = &little_dv, .lut_row = -1, .tst_row = -1 },
	{ .cpu = 6, .lut_pa = 0x11bd30, .new_khz = &big_khz,    .dv = &big_dv,    .lut_row = -1, .tst_row = -1 },
};

/* Read-only physical range dump: only lines with at least one non-zero word. */
static void do_dump(void)
{
	void __iomem *p;
	ulong len = dump_len, off;

	if (!dump_pa || !len)
		return;
	if (len > MAX_DUMP)
		len = MAX_DUMP;
	p = ioremap(dump_pa, len);
	if (!p) {
		pr_err("dump: ioremap(%lx, %lx) failed\n", dump_pa, len);
		return;
	}
	for (off = 0; off + 32 <= len; off += 32) {
		u32 w[8];
		int i, nz = 0;

		for (i = 0; i < 8; i++) {
			w[i] = readl(p + off + i * 4);
			if (w[i])
				nz = 1;
		}
		if (nz)
			pr_info("dump %08lx: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				dump_pa + off, w[0], w[1], w[2], w[3],
				w[4], w[5], w[6], w[7]);
	}
	iounmap(p);
	pr_info("dump: done, %lx bytes at %lx\n", len, dump_pa);
}

/* Byte poke inside the mcupm SRAM, done as a 32-bit read-modify-write. */
static void __iomem *sram_map;
static u8 poke_old[2];
static bool poke_on[2];

static u8 poke8(ulong off, u8 val)
{
	ulong wo = off & ~3UL;
	u32 sh = (off & 3) * 8;
	u32 w = readl(sram_map + wo);
	u8 old = (w >> sh) & 0xff;

	w = (w & ~(0xffU << sh)) | ((u32)val << sh);
	writel(w, sram_map + wo);
	return old;
}

static void do_poke(void)
{
	int i;

	if (!apply)
		return;
	for (i = 0; i < 2; i++) {
		if (!poke_pa[i])
			continue;
		if (poke_pa[i] < SRAM_BASE || poke_pa[i] >= SRAM_BASE + SRAM_SIZE ||
		    poke_val[i] > 0xff) {
			pr_err("poke %d: refused pa=%lx val=%lu\n",
			       i, poke_pa[i], poke_val[i]);
			continue;
		}
		if (!sram_map) {
			sram_map = ioremap(SRAM_BASE, SRAM_SIZE);
			if (!sram_map) {
				pr_err("poke: ioremap failed\n");
				return;
			}
		}
		poke_old[i] = poke8(poke_pa[i] - SRAM_BASE, poke_val[i]);
		poke_on[i] = true;
		pr_info("poke %d: %lx %u -> %lu\n",
			i, poke_pa[i], poke_old[i], poke_val[i]);
	}
}

static void undo_poke(void)
{
	int i;

	for (i = 1; i >= 0; i--)
		if (poke_on[i]) {
			poke8(poke_pa[i] - SRAM_BASE, poke_old[i]);
			pr_info("poke %d: restored to %u\n", i, poke_old[i]);
			poke_on[i] = false;
		}
	if (sram_map) {
		iounmap(sram_map);
		sram_map = NULL;
	}
}

/* NOTE: walks the QoS list without the (private) pm_qos lock. Racy but short. */
static int collect(struct cpufreq_policy *p, s32 prio,
		   struct freq_qos_request **out, bool dump)
{
	struct freq_qos_request *r;
	int n = 0;

	plist_for_each_entry(r, &p->constraints.max_freq.list, pnode) {
		if (dump)
			pr_info("  qos max req %px prio=%d\n", r, r->pnode.prio);
		if (r->pnode.prio == prio && n < MAX_REQ)
			out[n++] = r;
	}
	return n;
}

static int retarget(struct cpufreq_policy *p, s32 from, s32 to,
		    bool skip_user, bool quiet)
{
	struct freq_qos_request *reqs[MAX_REQ];
	int i, done = 0, n = collect(p, from, reqs, false);

	for (i = 0; i < n; i++) {
		int ret;

		if (skip_user && reqs[i] == p->max_freq_req)
			continue;
		ret = p_qos(reqs[i], to);
		done++;
		if (!quiet)
			pr_info("  qos %px %d -> %d (ret=%d)\n", reqs[i], from, to, ret);
	}
	return done;
}

static struct work_struct fix_work;

/* Whoever lowers a request back to the stock max (the power HAL through
 * powerhal_cpu_ctrl) is not touched; we only react when the effective max
 * changes. No polling: the notifier only queues a tiny work item. */
static void fix_fn(struct work_struct *w)
{
	int i;

	for (i = 0; i < 2; i++)
		if (doms[i].applied &&
		    retarget(doms[i].pol, doms[i].old_khz, *doms[i].new_khz,
			     true, true))
			resets++;
}

static int oc_notify(struct notifier_block *nb, unsigned long val, void *data)
{
	schedule_work(&fix_work);
	return NOTIFY_OK;
}

/* Voltage test: raise the voltage of one stock LUT row (below the stock max)
 * to see whether the LUT really drives the regulator. Restored on exit. */
static void test_row(struct dom *d)
{
	ulong dv = roundup(test_dv, (ulong)VOLT_STEP);
	int i;

	if (!dv || dv > MAX_TEST_DV) {
		pr_err("cpu%d: test_dv=%lu refused (1..%d)\n",
		       d->cpu, test_dv, MAX_TEST_DV);
		return;
	}
	if (test_mhz * 1000 >= d->old_khz) {
		pr_err("cpu%d: test_mhz=%lu must be below the stock max (%u kHz)\n",
		       d->cpu, test_mhz, d->old_khz);
		return;
	}
	for (i = 0; i < LUT_ROWS; i++) {
		u32 v = readl(d->lut + i * 4);

		if ((v & LUT_FREQ_MASK) == test_mhz) {
			u32 volt = (v >> LUT_VOLT_SHIFT) & LUT_VOLT_MASK;
			u32 nv;

			if (volt + dv > MAX_VOLT) {
				pr_err("cpu%d: test row volt %u + %lu is above the limit\n",
				       d->cpu, volt, dv);
				return;
			}
			nv = (v & ~(LUT_VOLT_MASK << LUT_VOLT_SHIFT)) |
			     ((volt + dv) << LUT_VOLT_SHIFT);
			d->tst_row = i;
			d->tst_orig = v;
			writel(nv, d->lut + i * 4);
			pr_info("cpu%d: test row %d (%lu MHz) %08x -> %08x (volt %u -> %lu)\n",
				d->cpu, i, test_mhz, v, nv, volt, volt + dv);
			return;
		}
	}
	pr_err("cpu%d: no LUT row with %lu MHz\n", d->cpu, test_mhz);
}

static int dom_setup(struct dom *d)
{
	struct cpufreq_policy *p = p_get(d->cpu);
	struct cpufreq_frequency_table *pos;
	struct freq_qos_request *tmp[MAX_REQ];
	ulong newk = *d->new_khz;
	int i;

	if (!p) {
		pr_err("cpu%d: no policy\n", d->cpu);
		return -ENODEV;
	}
	d->pol = p;
	d->old_khz = p->cpuinfo.max_freq;
	pr_info("cpu%d: cpuinfo max=%u cur max=%u\n", d->cpu, d->old_khz, p->max);

	for (pos = p->freq_table; pos->frequency != CPUFREQ_TABLE_END; pos++) {
		pr_info("  table %u\n", pos->frequency);
		if (!d->ent && pos->frequency == d->old_khz)
			d->ent = pos;
	}

	d->lut = ioremap(d->lut_pa, LUT_SIZE);
	if (d->lut) {
		for (i = 0; i < LUT_ROWS; i++)
			pr_info("  lut[%d]=%08x f=%uMHz\n", i,
				readl(d->lut + i * 4),
				readl(d->lut + i * 4) & LUT_FREQ_MASK);
	}
	collect(p, d->old_khz, tmp, true);

	if (apply && test_mhz && d->cpu == (int)test_cpu && d->lut)
		test_row(d);

	if (!apply || !newk)
		return 0;
	if (newk <= d->old_khz || newk > d->old_khz + MAX_STEP_KHZ || !d->ent) {
		pr_err("cpu%d: refusing new=%lu old=%u ent=%px\n",
		       d->cpu, newk, d->old_khz, d->ent);
		return 0;
	}

	if (d->lut) {
		for (i = 0; i < LUT_ROWS; i++) {
			u32 v = readl(d->lut + i * 4);

			if ((v & LUT_FREQ_MASK) == d->old_khz / 1000) {
				u32 nv = (v & ~LUT_FREQ_MASK) | (newk / 1000);
				u32 volt = (v >> LUT_VOLT_SHIFT) & LUT_VOLT_MASK;
				/* 625 is not a power of 2: use roundup(), not round_up() */
				ulong dv = roundup(*d->dv, (ulong)VOLT_STEP);

				if (dv > MAX_DV || (dv && volt + dv > MAX_VOLT)) {
					pr_err("cpu%d: refusing dv=%lu (row volt=%u)\n",
					       d->cpu, dv, volt);
					return 0;
				}
				if (dv)
					nv = (nv & ~(LUT_VOLT_MASK << LUT_VOLT_SHIFT)) |
					     ((volt + dv) << LUT_VOLT_SHIFT);
				d->lut_row = i;
				d->lut_orig = v;
				/* freq + volt in one 32-bit write */
				writel(nv, d->lut + i * 4);
				pr_info("cpu%d: lut row %d %08x -> %08x (volt %u -> %lu)\n",
					d->cpu, i, v, nv, volt, volt + dv);
				break;
			}
		}
	}
	d->ent->frequency = newk;
	p->cpuinfo.max_freq = newk;
	retarget(p, d->old_khz, newk, false, false);
	d->applied = true;
	if (p_addn && p_remn) {
		d->nb.notifier_call = oc_notify;
		if (!p_addn(&p->constraints, FREQ_QOS_MAX, &d->nb))
			d->nb_on = true;
	}
	pr_info("cpu%d: applied %u -> %lu kHz (lut row %d)\n",
		d->cpu, d->old_khz, newk, d->lut_row);
	return 0;
}

static void dom_restore(struct dom *d)
{
	if (!d->pol)
		return;
	if (d->applied) {
		retarget(d->pol, *d->new_khz, d->old_khz, false, false);
		d->ent->frequency = d->old_khz;
		d->pol->cpuinfo.max_freq = d->old_khz;
		if (d->lut && d->lut_row >= 0)
			writel(d->lut_orig, d->lut + d->lut_row * 4);
	}
	if (d->lut && d->tst_row >= 0)
		writel(d->tst_orig, d->lut + d->tst_row * 4);
	if (d->lut)
		iounmap(d->lut);
	p_put(d->pol);
}

static int __init oc_init(void)
{
	int i;

	if (!a_get || !a_put || !a_qos) {
		pr_err("symbol addresses missing, use the loader\n");
		return -EINVAL;
	}
	p_get = (void *)a_get;
	p_put = (void *)a_put;
	p_qos = (void *)a_qos;
	if (a_addn && a_remn) {
		p_addn = (void *)a_addn;
		p_remn = (void *)a_remn;
	}
	INIT_WORK(&fix_work, fix_fn);

	pr_info("apply=%d little=%lu big=%lu little_dv=%lu big_dv=%lu test_cpu=%lu test_mhz=%lu test_dv=%lu dump_pa=%lx dump_len=%lx\n",
		apply, little_khz, big_khz, little_dv, big_dv,
		test_cpu, test_mhz, test_dv, dump_pa, dump_len);
	do_dump();
	do_poke();
	for (i = 0; i < 2; i++)
		dom_setup(&doms[i]);
	return 0;
}

static void __exit oc_exit(void)
{
	int i;

	for (i = 0; i < 2; i++)
		if (doms[i].nb_on) {
			p_remn(&doms[i].pol->constraints, FREQ_QOS_MAX, &doms[i].nb);
			doms[i].nb_on = false;
		}
	cancel_work_sync(&fix_work);
	for (i = 1; i >= 0; i--)
		dom_restore(&doms[i]);
	undo_poke();
	pr_info("restored (requests lowered back %u times)\n", resets);
}

module_init(oc_init);
module_exit(oc_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("experimental MT6789 cpu max freq raise (dry-run by default)");
