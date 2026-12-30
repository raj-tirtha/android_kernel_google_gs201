// SPDX-License-Identifier: GPL-2.0-only
/*
 * vh_sched_shim.c
 *
 * Minimal stand-in for the Pixel vendor scheduler (vh_sched) on kernels where
 * vh_sched is not ported (gs201 on android17-6.18).
 *
 * Provides the /proc/vendor_sched interface that the stock power HAL, the
 * vendor init scripts and the vendor task_profiles.json write, and the
 * sched_pixel tunables directory under each cpufreq policy, and implements:
 *  - vendor group membership: groups/<g>/set_task_group, set_proc_group;
 *  - per-group uclamp_min/uclamp_max, including uclamp_{min,max}_on_nice_*;
 *  - ADPF tasks (sched_qos adpf_set with the group's qos_adpf_enable) are
 *    exempt from the group uclamp_max;
 *  - prefer_high_cap (group, or sched_qos with qos_prefer_high_cap_enable) as
 *    a uclamp_min just above the little-cluster capacity, so EAS keeps those
 *    tasks off the little CPUs;
 * through android_rvh_uclamp_eff_get, following vh_sched's
 * uclamp_tg_restrict_pixel_mod(). Pixel keeps all tasks in the root cpu
 * cgroup, so the task group clamp is not applied here.
 *
 * RT placement (android_rvh_select_task_rq_rt / android_rvh_find_lowest_rq),
 * a reduced form of vh_sched's find_least_loaded_cpu(): an RT task that fits
 * the little cluster wakes on an idle little CPU (previous CPU first), one that
 * does not fit wakes on the smallest idle CPU that does, and the
 * push/pull search prefers the idle CPU with the lowest capacity. Upstream
 * keeps a woken RT task on its previous CPU and treats an idle big CPU as the
 * best target, so SurfaceFlinger and the composer threads ended up on the big
 * cluster (5x the big-core wakeups during video playback vs stock).
 *
 * Every other vh_sched / sched_pixel knob is accepted and stored but has no
 * effect (task placement, rate limits, headroom, idle injection, ...).
 *
 * The group and the sched_qos flags of a task live in
 * task_struct::android_vendor_data1[0] (vh_sched is not loaded, nothing else
 * uses it); fork copies it, like vh_sched's group inheritance.
 */

#include <linux/arch_topology.h>
#include <linux/cpufreq.h>
#include <linux/cred.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/topology.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <trace/hooks/sched.h>

#define MAX_PROC_SIZE		128
#define UCLAMP_BUCKET_DELTA	DIV_ROUND_CLOSEST(SCHED_CAPACITY_SCALE, UCLAMP_BUCKETS)

/* same order and names as vh_sched */
enum vendor_group {
	VG_SYSTEM,
	VG_TOPAPP,
	VG_FOREGROUND,
	VG_CAMERA,
	VG_CAMERA_POWER,
	VG_BACKGROUND,
	VG_SYSTEM_BACKGROUND,
	VG_NNAPI_HAL,
	VG_RT,
	VG_DEX2OAT,
	VG_OTA,
	VG_SF,
	VG_FOREGROUND_WINDOW,
	VG_MAX,
};

static const char * const grp_name[VG_MAX] = {
	"sys", "ta", "fg", "cam", "cam_power", "bg", "sys_bg",
	"nnapi", "rt", "dex2oat", "ota", "sf", "fg_wi",
};

enum attr_type { AT_UINT, AT_BOOL, AT_MASK };

enum group_attr {
	/* implemented */
	GA_UCLAMP_MIN,
	GA_UCLAMP_MIN_ON_NICE_ENABLE,
	GA_UCLAMP_MIN_ON_NICE_LOW_VALUE,
	GA_UCLAMP_MIN_ON_NICE_MID_VALUE,
	GA_UCLAMP_MIN_ON_NICE_HIGH_VALUE,
	GA_UCLAMP_MIN_ON_NICE_LOW_PRIO,
	GA_UCLAMP_MIN_ON_NICE_MID_PRIO,
	GA_UCLAMP_MIN_ON_NICE_HIGH_PRIO,
	GA_UCLAMP_MAX,
	GA_UCLAMP_MAX_ON_NICE_ENABLE,
	GA_UCLAMP_MAX_ON_NICE_LOW_VALUE,
	GA_UCLAMP_MAX_ON_NICE_MID_VALUE,
	GA_UCLAMP_MAX_ON_NICE_HIGH_VALUE,
	GA_UCLAMP_MAX_ON_NICE_LOW_PRIO,
	GA_UCLAMP_MAX_ON_NICE_MID_PRIO,
	GA_UCLAMP_MAX_ON_NICE_HIGH_PRIO,
	GA_PREFER_HIGH_CAP,
	GA_QOS_ADPF_ENABLE,
	GA_QOS_PREFER_HIGH_CAP_ENABLE,
	/* stored only */
	GA_PREFER_IDLE,
	GA_TASK_SPREADING,
	GA_AUTO_PREFER_FIT,
	GA_GROUP_CFS_SKIP_MASK,
	GA_PREFERRED_IDLE_MASK_LOW,
	GA_PREFERRED_IDLE_MASK_MID,
	GA_PREFERRED_IDLE_MASK_HIGH,
	GA_RAMPUP_MULTIPLIER,
	GA_DISABLE_UTIL_EST,
	GA_QOS_PREFER_IDLE_ENABLE,
	GA_QOS_PREFER_FIT_ENABLE,
	GA_QOS_BOOST_PRIO_ENABLE,
	GA_QOS_PREEMPT_WAKEUP_ENABLE,
	GA_QOS_AUTO_UCLAMP_MAX_ENABLE,
	GA_QOS_RAMPUP_MULTIPLIER_ENABLE,
	GA_DISABLE_SCHED_SETAFFINITY,
	GA_DISABLE_SCHED_SETAFFINITY_MASK,
	GA_USE_BATCH_POLICY,
	GA_UG,
	GA_MAX,
};

static const struct {
	const char *name;
	enum attr_type type;
} group_attrs[GA_MAX] = {
	[GA_UCLAMP_MIN]			   = { "uclamp_min", AT_UINT },
	[GA_UCLAMP_MIN_ON_NICE_ENABLE]	   = { "uclamp_min_on_nice_enable", AT_BOOL },
	[GA_UCLAMP_MIN_ON_NICE_LOW_VALUE]  = { "uclamp_min_on_nice_low_value", AT_UINT },
	[GA_UCLAMP_MIN_ON_NICE_MID_VALUE]  = { "uclamp_min_on_nice_mid_value", AT_UINT },
	[GA_UCLAMP_MIN_ON_NICE_HIGH_VALUE] = { "uclamp_min_on_nice_high_value", AT_UINT },
	[GA_UCLAMP_MIN_ON_NICE_LOW_PRIO]   = { "uclamp_min_on_nice_low_prio", AT_UINT },
	[GA_UCLAMP_MIN_ON_NICE_MID_PRIO]   = { "uclamp_min_on_nice_mid_prio", AT_UINT },
	[GA_UCLAMP_MIN_ON_NICE_HIGH_PRIO]  = { "uclamp_min_on_nice_high_prio", AT_UINT },
	[GA_UCLAMP_MAX]			   = { "uclamp_max", AT_UINT },
	[GA_UCLAMP_MAX_ON_NICE_ENABLE]	   = { "uclamp_max_on_nice_enable", AT_BOOL },
	[GA_UCLAMP_MAX_ON_NICE_LOW_VALUE]  = { "uclamp_max_on_nice_low_value", AT_UINT },
	[GA_UCLAMP_MAX_ON_NICE_MID_VALUE]  = { "uclamp_max_on_nice_mid_value", AT_UINT },
	[GA_UCLAMP_MAX_ON_NICE_HIGH_VALUE] = { "uclamp_max_on_nice_high_value", AT_UINT },
	[GA_UCLAMP_MAX_ON_NICE_LOW_PRIO]   = { "uclamp_max_on_nice_low_prio", AT_UINT },
	[GA_UCLAMP_MAX_ON_NICE_MID_PRIO]   = { "uclamp_max_on_nice_mid_prio", AT_UINT },
	[GA_UCLAMP_MAX_ON_NICE_HIGH_PRIO]  = { "uclamp_max_on_nice_high_prio", AT_UINT },
	[GA_PREFER_HIGH_CAP]		   = { "prefer_high_cap", AT_BOOL },
	[GA_QOS_ADPF_ENABLE]		   = { "qos_adpf_enable", AT_BOOL },
	[GA_QOS_PREFER_HIGH_CAP_ENABLE]	   = { "qos_prefer_high_cap_enable", AT_BOOL },
	[GA_PREFER_IDLE]		   = { "prefer_idle", AT_BOOL },
	[GA_TASK_SPREADING]		   = { "task_spreading", AT_BOOL },
	[GA_AUTO_PREFER_FIT]		   = { "auto_prefer_fit", AT_BOOL },
	[GA_GROUP_CFS_SKIP_MASK]	   = { "group_cfs_skip_mask", AT_MASK },
	[GA_PREFERRED_IDLE_MASK_LOW]	   = { "preferred_idle_mask_low", AT_MASK },
	[GA_PREFERRED_IDLE_MASK_MID]	   = { "preferred_idle_mask_mid", AT_MASK },
	[GA_PREFERRED_IDLE_MASK_HIGH]	   = { "preferred_idle_mask_high", AT_MASK },
	[GA_RAMPUP_MULTIPLIER]		   = { "rampup_multiplier", AT_UINT },
	[GA_DISABLE_UTIL_EST]		   = { "disable_util_est", AT_BOOL },
	[GA_QOS_PREFER_IDLE_ENABLE]	   = { "qos_prefer_idle_enable", AT_BOOL },
	[GA_QOS_PREFER_FIT_ENABLE]	   = { "qos_prefer_fit_enable", AT_BOOL },
	[GA_QOS_BOOST_PRIO_ENABLE]	   = { "qos_boost_prio_enable", AT_BOOL },
	[GA_QOS_PREEMPT_WAKEUP_ENABLE]	   = { "qos_preempt_wakeup_enable", AT_BOOL },
	[GA_QOS_AUTO_UCLAMP_MAX_ENABLE]	   = { "qos_auto_uclamp_max_enable", AT_BOOL },
	[GA_QOS_RAMPUP_MULTIPLIER_ENABLE]  = { "qos_rampup_multiplier_enable", AT_BOOL },
	[GA_DISABLE_SCHED_SETAFFINITY]	   = { "disable_sched_setaffinity", AT_BOOL },
	[GA_DISABLE_SCHED_SETAFFINITY_MASK] = { "disable_sched_setaffinity_mask", AT_BOOL },
	[GA_USE_BATCH_POLICY]		   = { "use_batch_policy", AT_BOOL },
	[GA_UG]				   = { "ug", AT_UINT },
};

static unsigned long vg[VG_MAX][GA_MAX];

/* sched_qos flags, bit numbers as in vh_sched */
enum {
	QOS_ADPF,
	QOS_PREFER_IDLE,
	QOS_PREFER_FIT,
	QOS_BOOST_PRIO,
	QOS_PREEMPT_WAKEUP,
	QOS_AUTO_UCLAMP_MAX,
	QOS_PREFER_HIGH_CAP,
	QOS_RAMPUP_MULTIPLIER,
	QOS_MAX,
};

static const char * const qos_name[QOS_MAX] = {
	"adpf", "prefer_idle", "prefer_fit", "boost_prio",
	"preempt_wakeup", "auto_uclamp_max", "prefer_high_cap", "rampup_multiplier",
};

/* sched_qos_* profiles (vh_sched SCHED_QOS_PROFILES) */
static const char * const qos_profile_name[] = {
	"none", "power_efficiency", "sensitive_standard", "sensitive_high", "sensitive_extreme",
};

static const unsigned long qos_profile[] = {
	0,
	BIT(QOS_AUTO_UCLAMP_MAX),
	BIT(QOS_ADPF) | BIT(QOS_PREFER_IDLE) | BIT(QOS_PREFER_FIT),
	BIT(QOS_ADPF) | BIT(QOS_PREFER_IDLE) | BIT(QOS_PREFER_FIT) | BIT(QOS_PREEMPT_WAKEUP),
	BIT(QOS_ADPF) | BIT(QOS_PREFER_IDLE) | BIT(QOS_PREFER_FIT) | BIT(QOS_PREEMPT_WAKEUP) |
		BIT(QOS_BOOST_PRIO),
};

/* task_struct::android_vendor_data1[0]: bits 0-7 group, bits 8+ sched_qos flags */
#define VD_GROUP_MASK	0xffULL
#define VD_QOS_SHIFT	8
#define VD_QOS_MASK	(GENMASK_ULL(QOS_MAX - 1, 0) << VD_QOS_SHIFT)

static DEFINE_SPINLOCK(vd_lock);

static inline u64 *task_vd(struct task_struct *p)
{
	return &p->android_vendor_data1[0];
}

static inline int task_group_id(u64 vd)
{
	int g = vd & VD_GROUP_MASK;

	return g < VG_MAX ? g : VG_SYSTEM;
}

static inline bool task_qos(u64 vd, int bit)
{
	return vd & BIT_ULL(VD_QOS_SHIFT + bit);
}

static void task_vd_update(struct task_struct *p, u64 clear, u64 set)
{
	unsigned long flags;

	spin_lock_irqsave(&vd_lock, flags);
	WRITE_ONCE(*task_vd(p), (READ_ONCE(*task_vd(p)) & ~clear) | set);
	spin_unlock_irqrestore(&vd_lock, flags);
}

/* ---------------------------------------------------------------------------
 * uclamp
 */

static unsigned int uclamp_on_nice(const unsigned long *g, struct task_struct *p,
				   enum uclamp_id clamp_id, unsigned int value)
{
	int base = clamp_id == UCLAMP_MIN ? GA_UCLAMP_MIN_ON_NICE_ENABLE :
					    GA_UCLAMP_MAX_ON_NICE_ENABLE;
	int prio = p->prio;

	/* enable, low/mid/high value, low/mid/high prio follow each other */
	if (!READ_ONCE(g[base]))
		return value;
	if (prio <= READ_ONCE(g[base + 6]))
		return READ_ONCE(g[base + 3]);
	if (prio <= READ_ONCE(g[base + 5]))
		return READ_ONCE(g[base + 2]);
	return READ_ONCE(g[base + 1]);
}

static void shim_uclamp_eff_get(void *data, struct task_struct *p, enum uclamp_id clamp_id,
				struct uclamp_se *uclamp_max, struct uclamp_se *uclamp_eff,
				int *ret)
{
	struct uclamp_se uc_req = p->uclamp_req[clamp_id];
	u64 vd = READ_ONCE(*task_vd(p));
	const unsigned long *g = vg[task_group_id(vd)];
	bool adpf = task_qos(vd, QOS_ADPF) && READ_ONCE(g[GA_QOS_ADPF_ENABLE]);
	unsigned int lo, hi, value;

	lo = uclamp_on_nice(g, p, UCLAMP_MIN, READ_ONCE(g[GA_UCLAMP_MIN]));
	lo = max_t(unsigned int, lo, READ_ONCE(g[GA_UCLAMP_MIN]));
	hi = adpf ? SCHED_CAPACITY_SCALE : READ_ONCE(g[GA_UCLAMP_MAX]);
	hi = min_t(unsigned int, hi,
		   uclamp_on_nice(g, p, UCLAMP_MAX, SCHED_CAPACITY_SCALE));

	value = min(max_t(unsigned int, uc_req.value, lo), hi);

	if (clamp_id == UCLAMP_MIN &&
	    (READ_ONCE(g[GA_PREFER_HIGH_CAP]) ||
	     (task_qos(vd, QOS_PREFER_HIGH_CAP) && READ_ONCE(g[GA_QOS_PREFER_HIGH_CAP_ENABLE]))))
		value = max_t(unsigned int, value, arch_scale_cpu_capacity(0) + 1);

	/* system default restrictions always apply */
	value = min_t(unsigned int, value, uclamp_max->value);

	uclamp_eff->value = value;
	uclamp_eff->bucket_id = min_t(unsigned int, value / UCLAMP_BUCKET_DELTA,
				      UCLAMP_BUCKETS - 1);
	uclamp_eff->active = 0;
	uclamp_eff->user_defined = uc_req.user_defined;
	*ret = 1;
}

/* ---------------------------------------------------------------------------
 * RT placement
 */

/* exported by kernel/sched/core.c, declared only in kernel/sched/sched.h */
unsigned long uclamp_eff_value(struct task_struct *p, enum uclamp_id clamp_id);

static inline unsigned long little_capacity(void)
{
	return arch_scale_cpu_capacity(0);
}

static inline bool cpu_idle_little(int cpu)
{
	return cpu_active(cpu) && arch_scale_cpu_capacity(cpu) == little_capacity() &&
	       available_idle_cpu(cpu);
}

/* idle CPU with the lowest capacity that still covers req, previous CPU first */
static int idle_cpu_fitting(struct task_struct *p, int prev_cpu, unsigned long req)
{
	unsigned long cap, best_cap = ULONG_MAX;
	int cpu, best = -1;

	for_each_cpu_and(cpu, p->cpus_ptr, cpu_active_mask) {
		cap = arch_scale_cpu_capacity(cpu);
		if (cap < req || !available_idle_cpu(cpu))
			continue;
		if (cap < best_cap || (cap == best_cap && cpu == prev_cpu)) {
			best = cpu;
			best_cap = cap;
		}
	}
	return best;
}

static void shim_select_task_rq_rt(void *data, struct task_struct *p, int prev_cpu, int sd_flag,
				   int wake_flags, int *new_cpu)
{
	unsigned long req;
	int cpu;

	/* wakeups and forks only (WF_TTWU/WF_FORK == SD_BALANCE_WAKE/FORK) */
	if (!(sd_flag & (SD_BALANCE_WAKE | SD_BALANCE_FORK)) || p->nr_cpus_allowed == 1)
		return;

	/*
	 * Needs more than a little CPU: take an idle CPU that fits. Upstream keeps
	 * a sync wakeup on the waking CPU without checking the capacity, and a
	 * boosted task there only drives the little cluster to its top frequency.
	 */
	req = min(uclamp_eff_value(p, UCLAMP_MIN), uclamp_eff_value(p, UCLAMP_MAX));
	if (req > little_capacity()) {
		cpu = idle_cpu_fitting(p, prev_cpu, req);
		if (cpu >= 0)
			*new_cpu = cpu;
		return;
	}

	if (cpumask_test_cpu(prev_cpu, p->cpus_ptr) && cpu_idle_little(prev_cpu)) {
		*new_cpu = prev_cpu;
		return;
	}
	for_each_cpu(cpu, p->cpus_ptr) {
		if (cpu_idle_little(cpu)) {
			*new_cpu = cpu;
			return;
		}
	}
	/* no idle little CPU: upstream (previous CPU unless it runs higher RT) */
}

static void shim_find_lowest_rq(void *data, struct task_struct *sched_ctx,
				struct task_struct *exec_ctx, struct cpumask *lowest_mask,
				int ret, int *lowest_cpu)
{
	unsigned long cap, best_cap = ULONG_MAX;
	int cpu, best = -1, prev = task_cpu(sched_ctx);

	/* lowest_mask: CPUs where the task can run, filtered for capacity fitness */
	if (!ret || !lowest_mask)
		return;
	for_each_cpu_and(cpu, lowest_mask, cpu_active_mask) {
		if (!available_idle_cpu(cpu))
			continue;
		cap = arch_scale_cpu_capacity(cpu);
		if (cap < best_cap || (cap == best_cap && cpu == prev)) {
			best = cpu;
			best_cap = cap;
		}
	}
	if (best >= 0)
		*lowest_cpu = best;
}

/* ---------------------------------------------------------------------------
 * procfs helpers
 */

static int read_user_buf(const char __user *ubuf, size_t count, char *buf)
{
	if (count >= MAX_PROC_SIZE)
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	return 0;
}

/* same owner or CAP_SYS_NICE, like vh_sched's check_cred() */
static bool may_change(struct task_struct *p)
{
	const struct cred *cred = current_cred(), *tcred;
	bool ok;

	rcu_read_lock();
	tcred = __task_cred(p);
	ok = uid_eq(cred->euid, tcred->euid) || uid_eq(cred->euid, tcred->uid);
	rcu_read_unlock();
	return ok || capable(CAP_SYS_NICE);
}

static struct task_struct *get_task_from_buf(char *buf, int *err)
{
	struct task_struct *p;
	pid_t pid;

	if (kstrtoint(strim(buf), 0, &pid) || pid <= 0) {
		*err = -EINVAL;
		return NULL;
	}
	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	if (!p) {
		*err = -ESRCH;
		return NULL;
	}
	if (!may_change(p)) {
		put_task_struct(p);
		*err = -EACCES;
		return NULL;
	}
	return p;
}

/* group attribute files: data = group * GA_MAX + attr */
static int group_attr_show(struct seq_file *m, void *v)
{
	long id = (long)m->private;
	int attr = id % GA_MAX;
	unsigned long val = READ_ONCE(vg[id / GA_MAX][attr]);

	switch (group_attrs[attr].type) {
	case AT_BOOL:
		seq_printf(m, "%s\n", val ? "true" : "false");
		break;
	case AT_MASK:
		seq_printf(m, "0x%lx\n", val);
		break;
	default:
		seq_printf(m, "%lu\n", val);
	}
	return 0;
}

static int group_attr_open(struct inode *inode, struct file *file)
{
	return single_open(file, group_attr_show, pde_data(inode));
}

static ssize_t group_attr_write(struct file *file, const char __user *ubuf, size_t count,
				loff_t *ppos)
{
	long id = (long)pde_data(file_inode(file));
	int attr = id % GA_MAX;
	char buf[MAX_PROC_SIZE];
	unsigned long val;
	bool b;
	int ret;

	ret = read_user_buf(ubuf, count, buf);
	if (ret)
		return ret;
	switch (group_attrs[attr].type) {
	case AT_BOOL:
		if (kstrtobool(strim(buf), &b))
			return -EINVAL;
		val = b;
		break;
	case AT_MASK:
		if (kstrtoul(strim(buf), 0, &val))
			return -EINVAL;
		break;
	default:
		if (kstrtoul(strim(buf), 0, &val))
			return -EINVAL;
		if ((attr == GA_UCLAMP_MIN || attr == GA_UCLAMP_MAX ||
		     (attr >= GA_UCLAMP_MIN_ON_NICE_LOW_VALUE &&
		      attr <= GA_UCLAMP_MIN_ON_NICE_HIGH_VALUE) ||
		     (attr >= GA_UCLAMP_MAX_ON_NICE_LOW_VALUE &&
		      attr <= GA_UCLAMP_MAX_ON_NICE_HIGH_VALUE)) &&
		    val > SCHED_CAPACITY_SCALE)
			return -EINVAL;
	}
	WRITE_ONCE(vg[id / GA_MAX][attr], val);
	return count;
}

static const struct proc_ops group_attr_ops = {
	.proc_open	= group_attr_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= group_attr_write,
};

/* set_task_group / set_proc_group: data = group * 2 + is_proc */
static ssize_t set_group_write(struct file *file, const char __user *ubuf, size_t count,
			       loff_t *ppos)
{
	long id = (long)pde_data(file_inode(file));
	u64 group = id / 2;
	struct task_struct *p, *t;
	char buf[MAX_PROC_SIZE];
	int ret;

	ret = read_user_buf(ubuf, count, buf);
	if (ret)
		return ret;
	p = get_task_from_buf(buf, &ret);
	if (!p)
		return ret;
	if (id % 2) {
		rcu_read_lock();
		for_each_thread(p, t)
			task_vd_update(t, VD_GROUP_MASK, group);
		rcu_read_unlock();
	} else {
		task_vd_update(p, VD_GROUP_MASK, group);
	}
	put_task_struct(p);
	return count;
}

static const struct proc_ops set_group_ops = {
	.proc_write	= set_group_write,
};

/*
 * sched_qos files: data = flag * 2 + set (flag < QOS_MAX), or
 * 2 * QOS_MAX + profile for sched_qos_<profile>
 */
static ssize_t sched_qos_write(struct file *file, const char __user *ubuf, size_t count,
			       loff_t *ppos)
{
	long id = (long)pde_data(file_inode(file));
	struct task_struct *p;
	char buf[MAX_PROC_SIZE];
	int ret;

	ret = read_user_buf(ubuf, count, buf);
	if (ret)
		return ret;
	p = get_task_from_buf(buf, &ret);
	if (!p)
		return ret;
	if (id < 2 * QOS_MAX) {
		u64 bit = BIT_ULL(VD_QOS_SHIFT + id / 2);

		task_vd_update(p, bit, id % 2 ? bit : 0);
	} else {
		task_vd_update(p, VD_QOS_MASK,
			       (u64)qos_profile[id - 2 * QOS_MAX] << VD_QOS_SHIFT);
	}
	put_task_struct(p);
	return count;
}

static const struct proc_ops sched_qos_ops = {
	.proc_write	= sched_qos_write,
};

/* global knobs: stored only */
static const char * const global_names[] = {
	"ug_fg_group_throttle", "ug_fg_uclamp_min", "ug_fg_uclamp_max",
	"ug_bg_group_throttle", "ug_bg_uclamp_min", "ug_bg_uclamp_max", "ug_bg_auto_prio",
	"util_threshold", "thermal_cap_margin", "util_post_init_scale", "npi_packing",
	"reduce_prefer_idle", "auto_prefer_idle", "boost_adpf_prio",
	"pmu_poll_time", "pmu_poll_enable",
	"uclamp_min_filter_enable", "uclamp_min_filter_us", "uclamp_min_filter_rt",
	"uclamp_max_filter_enable", "uclamp_max_filter_divider", "uclamp_max_filter_rt",
	"auto_uclamp_max", "adpf_adjustment",
	"dvfs_headroom", "tapered_dvfs_headroom_enable", "auto_dvfs_headroom_enable",
	"adpf_rampup_multiplier", "teo_util_threshold",
	"per_task_iowait_boost_max_value", "per_cpu_iowait_boost_max_value",
	"max_load_balance_interval", "min_granularity_ns", "latency_ns", "enable_hrtick",
	"auto_migration_margins_enable",
	"idle_inject_little_trigger", "idle_inject_little_run_duration_us",
	"idle_inject_little_idle_duration_us", "idle_inject_little_latency_us",
	"idle_inject_mid_trigger", "idle_inject_mid_run_duration_us",
	"idle_inject_mid_idle_duration_us", "idle_inject_mid_latency_us",
	"idle_inject_big_trigger", "idle_inject_big_run_duration_us",
	"idle_inject_big_idle_duration_us", "idle_inject_big_latency_us",
	"idle_inject_sync_trigger",
	"skip_inefficient_opps", "use_em_for_freq_mapping", "cpu_skip_mask",
	"skip_prefer_prev_mask", "priority_task_name", "priority_task_boost_value",
	"prefer_idle_task_name", "boost_at_fork_task_name", "boost_at_fork_value",
	"boost_at_fork_duration", "check_tgid_type", "sched_group_tracker_rate_limit",
	"task_placement_retry_count",
};

static char global_val[ARRAY_SIZE(global_names)][MAX_PROC_SIZE];
static DEFINE_MUTEX(global_lock);

static int global_show(struct seq_file *m, void *v)
{
	long i = (long)m->private;

	mutex_lock(&global_lock);
	seq_printf(m, "%s\n", global_val[i]);
	mutex_unlock(&global_lock);
	return 0;
}

static int global_open(struct inode *inode, struct file *file)
{
	return single_open(file, global_show, pde_data(inode));
}

static ssize_t global_write(struct file *file, const char __user *ubuf, size_t count,
			    loff_t *ppos)
{
	long i = (long)pde_data(file_inode(file));
	char buf[MAX_PROC_SIZE];
	int ret;

	ret = read_user_buf(ubuf, count, buf);
	if (ret)
		return ret;
	mutex_lock(&global_lock);
	strscpy(global_val[i], strim(buf), MAX_PROC_SIZE);
	mutex_unlock(&global_lock);
	return count;
}

static const struct proc_ops global_ops = {
	.proc_open	= global_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_write	= global_write,
};

/* dump_task: every task outside the default group, with its sched_qos flags */
static int dump_task_show(struct seq_file *m, void *v)
{
	struct task_struct *p, *t;
	u64 vd;

	seq_puts(m, "pid tgid comm group qos\n");
	rcu_read_lock();
	for_each_process_thread(p, t) {
		vd = READ_ONCE(*task_vd(t));
		if (!vd)
			continue;
		seq_printf(m, "%d %d %s %s 0x%llx\n", t->pid, t->tgid, t->comm,
			   grp_name[task_group_id(vd)], (vd & VD_QOS_MASK) >> VD_QOS_SHIFT);
	}
	rcu_read_unlock();
	return 0;
}

static int dump_task_open(struct inode *inode, struct file *file)
{
	return single_open(file, dump_task_show, NULL);
}

static const struct proc_ops dump_task_ops = {
	.proc_open	= dump_task_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int __init create_procfs(void)
{
	struct proc_dir_entry *root, *groups, *qos, *dir;
	char name[48];
	long g, a, i;

	root = proc_mkdir("vendor_sched", NULL);
	groups = root ? proc_mkdir("groups", root) : NULL;
	qos = root ? proc_mkdir("sched_qos", root) : NULL;
	if (!groups || !qos)
		goto err;

	for (g = 0; g < VG_MAX; g++) {
		dir = proc_mkdir(grp_name[g], groups);
		if (!dir)
			goto err;
		for (a = 0; a < GA_MAX; a++)
			if (!proc_create_data(group_attrs[a].name, 0644, dir, &group_attr_ops,
					      (void *)(g * GA_MAX + a)))
				goto err;
		if (!proc_create_data("set_task_group", 0200, dir, &set_group_ops,
				      (void *)(g * 2)) ||
		    !proc_create_data("set_proc_group", 0200, dir, &set_group_ops,
				      (void *)(g * 2 + 1)))
			goto err;
	}

	for (i = 0; i < QOS_MAX; i++) {
		snprintf(name, sizeof(name), "%s_set", qos_name[i]);
		if (!proc_create_data(name, 0200, qos, &sched_qos_ops, (void *)(i * 2 + 1)))
			goto err;
		snprintf(name, sizeof(name), "%s_clear", qos_name[i]);
		if (!proc_create_data(name, 0200, qos, &sched_qos_ops, (void *)(i * 2)))
			goto err;
	}
	for (i = 0; i < ARRAY_SIZE(qos_profile_name); i++) {
		snprintf(name, sizeof(name), "sched_qos_%s", qos_profile_name[i]);
		if (!proc_create_data(name, 0200, qos, &sched_qos_ops,
				      (void *)(2 * QOS_MAX + i)))
			goto err;
	}

	for (i = 0; i < ARRAY_SIZE(global_names); i++)
		if (!proc_create_data(global_names[i], 0644, root, &global_ops, (void *)i))
			goto err;
	if (!proc_create("dump_task", 0444, root, &dump_task_ops))
		goto err;
	return 0;
err:
	remove_proc_subtree("vendor_sched", NULL);
	return -ENOMEM;
}

/* ---------------------------------------------------------------------------
 * cpufreq policyN/sched_pixel tunables: stored only (schedutil stays in charge)
 */

static const char * const sp_names[] = {
	"up_rate_limit_us", "down_rate_limit_us", "down_rate_limit_scale_pow",
	"response_time_ms", "lcpi_threshold", "spc_threshold", "limit_frequency",
	"pmu_limit_enable", "efficiencies_available",
};

#define SP_N ARRAY_SIZE(sp_names)

struct sp_attr {
	struct kobj_attribute ka;
	unsigned long val;
};

/* one sched_pixel directory per policy, indexed by the policy's first CPU */
struct sp_dir {
	struct kobject *kobj;
	struct attribute_group grp;
	struct attribute *attrs[SP_N + 1];
	struct sp_attr sa[SP_N];
};

static struct sp_dir *sp_dirs[NR_CPUS];
static DEFINE_MUTEX(sp_lock);

static ssize_t sp_show(struct kobject *kobj, struct kobj_attribute *ka, char *buf)
{
	return sysfs_emit(buf, "%lu\n", READ_ONCE(container_of(ka, struct sp_attr, ka)->val));
}

static ssize_t sp_store(struct kobject *kobj, struct kobj_attribute *ka, const char *buf,
			size_t count)
{
	unsigned long val;

	if (kstrtoul(buf, 0, &val))
		return -EINVAL;
	WRITE_ONCE(container_of(ka, struct sp_attr, ka)->val, val);
	return count;
}

static void create_sched_pixel_dir(struct cpufreq_policy *policy)
{
	unsigned int first = cpumask_first(policy->related_cpus);
	struct sp_dir *d;
	int i;

	mutex_lock(&sp_lock);
	if (first >= NR_CPUS || sp_dirs[first])
		goto out;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		goto err;
	for (i = 0; i < SP_N; i++) {
		sysfs_attr_init(&d->sa[i].ka.attr);
		d->sa[i].ka.attr.name = sp_names[i];
		d->sa[i].ka.attr.mode = 0644;
		d->sa[i].ka.show = sp_show;
		d->sa[i].ka.store = sp_store;
		d->attrs[i] = &d->sa[i].ka.attr;
	}
	d->grp.attrs = d->attrs;
	/* the child holds a reference on policy->kobj until remove_sched_pixel_dir() */
	d->kobj = kobject_create_and_add("sched_pixel", &policy->kobj);
	if (!d->kobj) {
		kfree(d);
		goto err;
	}
	if (sysfs_create_group(d->kobj, &d->grp)) {
		kobject_put(d->kobj);
		kfree(d);
		goto err;
	}
	sp_dirs[first] = d;
	goto out;
err:
	pr_warn("vh_sched_shim: no sched_pixel directory for policy%u\n", first);
out:
	mutex_unlock(&sp_lock);
}

/*
 * Must run before cpufreq_policy_put_kobj() waits for the policy kobject to be
 * released: the sched_pixel child keeps a reference on it.
 */
static void remove_sched_pixel_dir(struct cpufreq_policy *policy)
{
	unsigned int first = cpumask_first(policy->related_cpus);
	struct sp_dir *d;

	mutex_lock(&sp_lock);
	d = first < NR_CPUS ? sp_dirs[first] : NULL;
	if (d) {
		sp_dirs[first] = NULL;
		kobject_del(d->kobj);	/* removes the attribute files, drains readers */
		kobject_put(d->kobj);
		kfree(d);
	}
	mutex_unlock(&sp_lock);
}

/* policies are created by the cpufreq driver after this first-stage module loads */
static int policy_notifier(struct notifier_block *nb, unsigned long event, void *data)
{
	if (event == CPUFREQ_CREATE_POLICY)
		create_sched_pixel_dir(data);
	else if (event == CPUFREQ_REMOVE_POLICY)
		remove_sched_pixel_dir(data);
	return NOTIFY_OK;
}

static struct notifier_block policy_nb = {
	.notifier_call = policy_notifier,
};

static int __init create_sched_pixel_dirs(void)
{
	struct cpufreq_policy *policy;
	int cpu, ret;

	ret = cpufreq_register_notifier(&policy_nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;
	/* policies that already exist; duplicates with the notifier are skipped */
	for_each_possible_cpu(cpu) {
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		create_sched_pixel_dir(policy);
		cpufreq_cpu_put(policy);
	}
	return 0;
}

static void __init init_groups(void)
{
	int g;

	for (g = 0; g < VG_MAX; g++) {
		vg[g][GA_UCLAMP_MIN] = 0;
		vg[g][GA_UCLAMP_MAX] = SCHED_CAPACITY_SCALE;
		vg[g][GA_UCLAMP_MIN_ON_NICE_LOW_VALUE] = 0;
		vg[g][GA_UCLAMP_MIN_ON_NICE_MID_VALUE] = 0;
		vg[g][GA_UCLAMP_MIN_ON_NICE_HIGH_VALUE] = 0;
		vg[g][GA_UCLAMP_MAX_ON_NICE_LOW_VALUE] = SCHED_CAPACITY_SCALE;
		vg[g][GA_UCLAMP_MAX_ON_NICE_MID_VALUE] = SCHED_CAPACITY_SCALE;
		vg[g][GA_UCLAMP_MAX_ON_NICE_HIGH_VALUE] = SCHED_CAPACITY_SCALE;
		/* THREAD_PRIORITY_LOWEST / _BACKGROUND / DEFAULT_PRIO as in vh_sched */
		vg[g][GA_UCLAMP_MIN_ON_NICE_LOW_PRIO] = 139;
		vg[g][GA_UCLAMP_MIN_ON_NICE_MID_PRIO] = 130;
		vg[g][GA_UCLAMP_MIN_ON_NICE_HIGH_PRIO] = DEFAULT_PRIO;
		vg[g][GA_UCLAMP_MAX_ON_NICE_LOW_PRIO] = 139;
		vg[g][GA_UCLAMP_MAX_ON_NICE_MID_PRIO] = 130;
		vg[g][GA_UCLAMP_MAX_ON_NICE_HIGH_PRIO] = DEFAULT_PRIO;
		vg[g][GA_PREFERRED_IDLE_MASK_LOW] = 0xff;
		vg[g][GA_PREFERRED_IDLE_MASK_MID] = 0xff;
		vg[g][GA_PREFERRED_IDLE_MASK_HIGH] = 0xff;
		vg[g][GA_RAMPUP_MULTIPLIER] = 1;
		vg[g][GA_UG] = 2;	/* UG_AUTO */
	}
}

static int __init vh_sched_shim_init(void)
{
	int ret;

	/* the hook reads vg[], so the defaults must be in place first */
	init_groups();
	ret = create_procfs();
	if (ret)
		return ret;
	/*
	 * Restricted hooks cannot be unregistered: once it is in, init must not
	 * fail (the module text has to stay), so it is registered last but one
	 * and the cpufreq part only warns.
	 */
	ret = register_trace_android_rvh_uclamp_eff_get(shim_uclamp_eff_get, NULL);
	if (ret) {
		remove_proc_subtree("vendor_sched", NULL);
		return ret;
	}
	/* from here on init must succeed: only warn */
	if (register_trace_android_rvh_select_task_rq_rt(shim_select_task_rq_rt, NULL) ||
	    register_trace_android_rvh_find_lowest_rq(shim_find_lowest_rq, NULL))
		pr_warn("vh_sched_shim: RT placement hooks not registered\n");
	ret = create_sched_pixel_dirs();
	if (ret)
		pr_warn("vh_sched_shim: cpufreq policy notifier failed (%d)\n", ret);
	return 0;
}
module_init(vh_sched_shim_init);

MODULE_DESCRIPTION("Pixel vendor scheduler interface shim (vendor groups, group uclamp)");
MODULE_LICENSE("GPL");
