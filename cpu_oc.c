// SPDX-License-Identifier: GPL-2.0
/*
 * cpu_oc - experimental CPU max-frequency raise for MT6789 (Helio G99), Galaxy A07.
 * Default is dry-run (apply=0): it only prints what it finds to dmesg.
 *
 * Params (set at load time):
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
 *                    (5000 = +50 mV, max 40000). Restored when the module is removed
 *   dump_pa=N        read-only: print the non-zero 32-byte lines of a physical range
 *   dump_len=N       length of that range in bytes (max 0x40000)
 *   a_*              kernel symbol addresses, filled in by the loader
 *
 * Params (runtime, /sys/module/cpu_oc/parameters/):
 *   pmtest=1         read-only PMIC check through the kernel regmap (look at dmesg)
 *   fast_vp=N        vproc12 voltage code to apply  (uV = 500000 + 6250 * code)
 *   fast_vs=N        vsram_proc12 voltage code      (must be 16..32 codes above vp)
 *   fast_hw=N        code the hardware writes for the top row (43 = 0x2b)
 *   fast_keep=1      keep watching after the first hit (default). The firmware puts the
 *                    stock code back on its own now and then (seen 12-70 s after a write,
 *                    sometimes never), so a one-shot watcher loses the voltage later.
 *                    0 = old one-shot behaviour.
 *   fast_poll_us=N   pause between polls once the first hit happened (0 = none)
 *   fast_hits        read-only: how many times the voltage was (re)applied
 *   fast_polls       read-only: PMIC polls done so far (polls per second = how fast the
 *                    watcher reacts: reaction time is about one poll + two writes)
 *   fast_errs        read-only: PMIC read/write errors seen by the watcher
 *   arm=1            start the watcher: it polls PMIC reg 0x1426 until the hardware writes
 *                    fast_hw, then writes vsram and vproc at once. Arm it, THEN trigger the
 *                    frequency transition (park the cluster BELOW the top row first, so the
 *                    register does not already read fast_hw).
 *   arm=0            stop the watcher
 *   The watcher thread runs at nice -20 (restored when it stops) so normal tasks on its CPU
 *   rarely preempt it.
 *
 * NOTE: little_dv / big_dv only change the LUT voltage field. Tests showed the regulator
 * does not follow it, so the real voltage has to be written through the PMIC (arm=1).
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
#include <linux/device.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/cpumask.h>

struct regmap;

#define LUT_ROWS	32
#define LUT_SIZE	0x120
#define LUT_FREQ_MASK	0xfffU		/* MHz in bits 11:0 */
#define LUT_VOLT_SHIFT	12
#define LUT_VOLT_MASK	0x1ffffU	/* bits 28:12, unit 10 uV */
#define VOLT_STEP	625		/* 6.25 mV */
#define MAX_DV		40000		/* up to +400 mV (64 * 625, unit 10 uV) */
#define MAX_VOLT	130000		/* up to 1300 mV (unit 10 uV) */
#define MAX_TEST_DV	40000		/* voltage test: up to +400 mV (64 * 625) */
#define MAX_DUMP	0x40000		/* dump: at most 256 KiB */
#define MAX_REQ		16
#define MAX_STEP_KHZ	800000		/* safety: refuse bigger jumps */

/* PMIC (MT6366) registers, uV = 500000 + 6250 * code */
#define PM_REG_ID	0x0000
#define PM_CHIP_ID	0x2800
#define PM_REG_VPROC	0x1426		/* vproc12: big cores */
#define PM_REG_VSRAM	0x1bf0		/* vsram_proc12 */
#define MAX_VP_CODE	68		/* 925 mV: raise only with a reason */
#define MAX_VS_CODE	84		/* 1025 mV */
#define VS_MIN_GAP	16		/* vsram must stay >= vproc + 100 mV */
#define VS_MAX_GAP	32		/* ... and <= vproc + 200 mV */

static bool apply;
static ulong little_khz, big_khz, little_dv, big_dv;
static ulong test_cpu, test_mhz, test_dv;
static ulong dump_pa, dump_len;
static ulong a_get, a_put, a_qos, a_addn, a_remn;
static ulong a_bfind, a_pbus, a_dgr, a_rmr, a_rmw, a_putd;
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
module_param(a_get, ulong, 0444);
module_param(a_put, ulong, 0444);
module_param(a_qos, ulong, 0444);
module_param(a_addn, ulong, 0444);
module_param(a_remn, ulong, 0444);
module_param(a_bfind, ulong, 0444);
module_param(a_pbus, ulong, 0444);
module_param(a_dgr, ulong, 0444);
module_param(a_rmr, ulong, 0444);
module_param(a_rmw, ulong, 0444);
module_param(a_putd, ulong, 0444);

static struct cpufreq_policy *(*p_get)(unsigned int cpu);
static void (*p_put)(struct cpufreq_policy *policy);
static int (*p_qos)(struct freq_qos_request *req, s32 value);
static int (*p_addn)(struct freq_constraints *qos, enum freq_qos_req_type type,
		     struct notifier_block *nb);
static int (*p_remn)(struct freq_constraints *qos, enum freq_qos_req_type type,
		     struct notifier_block *nb);
static struct device *(*p_bfind)(const struct bus_type *bus, struct device *start,
				 const char *name);
static struct regmap *(*p_dgr)(struct device *dev, const char *name);
static int (*p_rmr)(struct regmap *map, unsigned int reg, unsigned int *val);
static int (*p_rmw)(struct regmap *map, unsigned int reg, unsigned int val);
static void (*p_putd)(struct device *dev);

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

/* ---------------------------------------------------------------- PMIC --- */

static struct regmap *pm_map;

/* Find the PMIC regmap (the pwrap device owns it) and verify the chip id. */
static int pm_lookup(void)
{
	static const char * const names[] = {
		"10026000.pwrap", "10026000.pwrap:mt6366", "mt-pmic",
	};
	int i;

	if (pm_map)
		return 0;
	if (!p_bfind || !p_dgr || !p_rmr || !p_rmw || !a_pbus) {
		pr_err("pmic: symbols missing, use the loader\n");
		return -ENOSYS;
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		struct device *dev = p_bfind((const struct bus_type *)a_pbus,
					     NULL, names[i]);
		struct regmap *m;
		unsigned int id = 0;

		if (!dev)
			continue;
		m = p_dgr(dev, NULL);
		if (!m && dev->parent)
			m = p_dgr(dev->parent, NULL);
		if (p_putd)
			p_putd(dev);
		if (!m) {
			pr_info("pmic: %s found, no regmap\n", names[i]);
			continue;
		}
		if (p_rmr(m, PM_REG_ID, &id) || id != PM_CHIP_ID) {
			pr_info("pmic: %s regmap has chip id %04x, skipped\n",
				names[i], id);
			continue;
		}
		pm_map = m;
		pr_info("pmic: using the regmap of %s (chip id %04x)\n", names[i], id);
		return 0;
	}
	pr_err("pmic: regmap not found\n");
	return -ENODEV;
}

static int pmtest_set(const char *val, const struct kernel_param *kp)
{
	unsigned int id = 0, vp = 0, vs = 0;
	int r1, r2, r3;

	if (pm_lookup())
		return -ENODEV;
	r1 = p_rmr(pm_map, PM_REG_ID, &id);
	r2 = p_rmr(pm_map, PM_REG_VPROC, &vp);
	r3 = p_rmr(pm_map, PM_REG_VSRAM, &vs);
	pr_info("pmic: test id=%04x(%d) vproc=%02x(%d) vsram=%02x(%d)\n",
		id, r1, vp, r2, vs, r3);
	if (!r1 && !r2 && !r3 && id == PM_CHIP_ID)
		pr_info("pmic: test ok\n");
	return 0;
}
static const struct kernel_param_ops pmtest_ops = { .set = pmtest_set };
module_param_cb(pmtest, &pmtest_ops, NULL, 0200);

/* Fast watcher: wait for the hardware's own voltage write, overwrite it at once,
 * and (fast_keep=1) do it again every time the hardware puts its code back. */
static uint fast_vp, fast_vs, fast_hw = 43;
static uint fast_iters = 200000;	/* polls to wait for the FIRST hardware write */
static uint fast_keep = 1;
static uint fast_poll_us;
static uint fast_hits, fast_errs, fast_polls;
static bool fast_busy, fast_stop;
module_param(fast_vp, uint, 0644);
module_param(fast_vs, uint, 0644);
module_param(fast_hw, uint, 0644);
module_param(fast_iters, uint, 0644);
module_param(fast_keep, uint, 0644);
module_param(fast_poll_us, uint, 0644);
module_param(fast_hits, uint, 0444);
module_param(fast_errs, uint, 0444);
module_param(fast_polls, uint, 0444);

static struct work_struct fast_work;

static bool fast_valid(uint vp, uint vs, uint hw)
{
	return vp >= hw && vp <= MAX_VP_CODE &&
	       vs >= vp + VS_MIN_GAP && vs <= vp + VS_MAX_GAP &&
	       vs <= MAX_VS_CODE;
}

static void fast_fn(struct work_struct *w)
{
	uint v = 0, i, errs = 0, hw = READ_ONCE(fast_hw);
	bool hit = false, bad_logged = false;
	int old_nice = task_nice(current);

	pr_info("fast: running on cpu %d\n", raw_smp_processor_id());
	WRITE_ONCE(fast_hits, 0);
	WRITE_ONCE(fast_errs, 0);
	WRITE_ONCE(fast_polls, 0);
	set_user_nice(current, MIN_NICE);	/* fewer preemptions; restored below */
	for (i = 0; !READ_ONCE(fast_stop); i++) {
		uint vp, vs;

		if (!hit && i >= READ_ONCE(fast_iters))
			break;
		WRITE_ONCE(fast_polls, i);
		if (!(i & 0x3ff))
			cond_resched();
		if (hit && fast_poll_us)
			usleep_range(fast_poll_us, fast_poll_us + fast_poll_us / 4 + 1);

		if (p_rmr(pm_map, PM_REG_VPROC, &v)) {
			WRITE_ONCE(fast_errs, READ_ONCE(fast_errs) + 1);
			if (++errs > 1000)
				break;
			continue;
		}
		errs = 0;
		vp = READ_ONCE(fast_vp);
		vs = READ_ONCE(fast_vs);
		if (v != hw || vp == hw)
			continue;
		if (!fast_valid(vp, vs, hw)) {
			if (!bad_logged)
				pr_err("fast: refused vp=%u vs=%u (limits changed while running?)\n",
				       vp, vs);
			bad_logged = true;
			continue;
		}
		if (p_rmw(pm_map, PM_REG_VSRAM, vs) ||	/* sram first */
		    p_rmw(pm_map, PM_REG_VPROC, vp)) {
			WRITE_ONCE(fast_errs, READ_ONCE(fast_errs) + 1);
			continue;
		}
		WRITE_ONCE(fast_hits, READ_ONCE(fast_hits) + 1);
		if (READ_ONCE(fast_hits) <= 10)
			pr_info("fast: hit #%u polls=%u wrote vsram=%u vproc=%u\n",
				READ_ONCE(fast_hits), i, vs, vp);
		hit = true;
		if (!READ_ONCE(fast_keep))
			break;
	}
	if (hit)
		pr_info("fast: stopped, hits=%u errs=%u\n", READ_ONCE(fast_hits),
			READ_ONCE(fast_errs));
	else
		pr_err("fast: no hardware write seen (polls=%u last=%02x errs=%u)\n",
		       i, v, READ_ONCE(fast_errs));
	set_user_nice(current, old_nice);
	WRITE_ONCE(fast_busy, false);
}

static int arm_set(const char *val, const struct kernel_param *kp)
{
	unsigned int cur = 0;
	bool on;
	int ret = kstrtobool(val, &on), cpu;

	if (ret)
		return ret;
	if (!on) {
		WRITE_ONCE(fast_stop, true);
		return 0;
	}
	if (READ_ONCE(fast_busy))
		return -EBUSY;
	if (pm_lookup())
		return -ENODEV;
	if (!fast_valid(fast_vp, fast_vs, fast_hw)) {
		pr_err("fast: refused vp=%u vs=%u hw=%u (vp %u..%d, vs vp+%d..vp+%d, max %d)\n",
		       fast_vp, fast_vs, fast_hw, fast_hw, MAX_VP_CODE,
		       VS_MIN_GAP, VS_MAX_GAP, MAX_VS_CODE);
		return -EINVAL;
	}
	if (!p_rmr(pm_map, PM_REG_VPROC, &cur) && cur == fast_hw)
		pr_warn("fast: vproc already reads %u (cluster is on the top row); park below it before the transition\n",
			cur);
	WRITE_ONCE(fast_stop, false);
	WRITE_ONCE(fast_busy, true);
	pr_info("fast: armed vp=%u vs=%u keep=%u (waiting for hw code %u)\n",
		fast_vp, fast_vs, fast_keep, fast_hw);
	cpu = cpu_online(1) ? 1 : cpumask_first(cpu_online_mask);
	schedule_work_on(cpu, &fast_work);
	return 0;
}
static const struct kernel_param_ops arm_ops = { .set = arm_set };
module_param_cb(arm, &arm_ops, NULL, 0200);

/* ------------------------------------------------------------ dump etc --- */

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
	if (a_bfind && a_dgr && a_rmr && a_rmw && a_pbus) {
		p_bfind = (void *)a_bfind;
		p_dgr = (void *)a_dgr;
		p_rmr = (void *)a_rmr;
		p_rmw = (void *)a_rmw;
		if (a_putd)
			p_putd = (void *)a_putd;
	}
	INIT_WORK(&fix_work, fix_fn);
	INIT_WORK(&fast_work, fast_fn);

	pr_info("apply=%d little=%lu big=%lu little_dv=%lu big_dv=%lu test_cpu=%lu test_mhz=%lu test_dv=%lu dump_pa=%lx dump_len=%lx\n",
		apply, little_khz, big_khz, little_dv, big_dv,
		test_cpu, test_mhz, test_dv, dump_pa, dump_len);
	do_dump();
	for (i = 0; i < 2; i++)
		dom_setup(&doms[i]);
	return 0;
}

static void __exit oc_exit(void)
{
	int i;

	WRITE_ONCE(fast_stop, true);
	cancel_work_sync(&fast_work);
	for (i = 0; i < 2; i++)
		if (doms[i].nb_on) {
			p_remn(&doms[i].pol->constraints, FREQ_QOS_MAX, &doms[i].nb);
			doms[i].nb_on = false;
		}
	cancel_work_sync(&fix_work);
	for (i = 1; i >= 0; i--)
		dom_restore(&doms[i]);
	pr_info("restored (requests lowered back %u times)\n", resets);
}

module_init(oc_init);
module_exit(oc_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("experimental MT6789 cpu max freq raise (dry-run by default)");
