// SPDX-License-Identifier: GPL-2.0-only
/*
 * GKI-safe OPLUS HealthInfo monitor.
 *
 * Provides /proc/oplus_healthinfo/* using standard multi-probe sched_stat
 * tracepoints (sched_stat_iowait, sched_stat_blocked, sched_stat_wait)
 * without android_oem_data1[], android_rvh_* hooks, or sched_assist deps.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kernel_stat.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/rt.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/vmstat.h>
#include <linux/atomic.h>
#include <trace/events/sched.h>
#include <trace/events/vmscan.h>

enum hi_sched_type {
	HI_IOWAIT = 0,
	HI_SCHED_LATENCY,
	HI_DSTATE,
	HI_IOWAIT_HUNG,
	HI_FSYNC_WAIT,
	HI_ION_WAIT,
	HI_EMCDRV_IOWAIT,
	HI_MAX,
};

struct hi_stat_bucket {
	u64 max_ms;
	u64 high_cnt;
	u64 low_cnt;
	u64 total_ms;
	u64 total_cnt;
};

struct hi_sched_stat {
	spinlock_t lock;
	bool ctrl;
	bool logon;
	bool trig;
	int low_thresh_ms;
	int high_thresh_ms;
	u64 delta_ms;
	struct hi_stat_bucket all;
	struct hi_stat_bucket fg;
	struct hi_stat_bucket ux;
	struct hi_stat_bucket rt;
	struct hi_stat_bucket top_app;
	struct hi_stat_bucket bg;
	struct hi_stat_bucket sys_bg;
};

static struct hi_sched_stat hi_stats[HI_MAX] = {
	[HI_IOWAIT] = {
		.lock = __SPIN_LOCK_UNLOCKED(hi_stats[HI_IOWAIT].lock),
		.ctrl = true, .low_thresh_ms = 100, .high_thresh_ms = 500,
	},
	[HI_SCHED_LATENCY] = {
		.lock = __SPIN_LOCK_UNLOCKED(hi_stats[HI_SCHED_LATENCY].lock),
		.ctrl = true, .low_thresh_ms = 50, .high_thresh_ms = 200,
	},
	[HI_DSTATE] = {
		.lock = __SPIN_LOCK_UNLOCKED(hi_stats[HI_DSTATE].lock),
		.ctrl = true, .low_thresh_ms = 100, .high_thresh_ms = 500,
	},
	[HI_IOWAIT_HUNG] = {
		.lock = __SPIN_LOCK_UNLOCKED(hi_stats[HI_IOWAIT_HUNG].lock),
		.ctrl = true, .low_thresh_ms = 5000, .high_thresh_ms = 10000,
	},
	[HI_FSYNC_WAIT] = {
		.lock = __SPIN_LOCK_UNLOCKED(hi_stats[HI_FSYNC_WAIT].lock),
		.ctrl = true, .low_thresh_ms = 100, .high_thresh_ms = 500,
	},
};

static struct proc_dir_entry *healthinfo_dir;
static struct proc_dir_entry *sched_thresh_dir;

static int global_process_reclaim_enable = 1;
static DEFINE_MUTEX(cpu_loading_mutex);
static u64 hi_prev_busy;
static u64 hi_prev_total;
static u64 hi_last_pct;
static bool hi_cpu_inited;
static atomic64_t hi_kswapd_wakes = ATOMIC64_INIT(0);

static void hi_kswapd_wake_cb(void *data, int nid, int zid, int order)
{
	atomic64_inc(&hi_kswapd_wakes);
}

static void hi_bucket_record(struct hi_stat_bucket *b, u64 ms,
			     int low_th, int high_th)
{
	b->total_ms += ms;
	b->total_cnt++;
	if (ms > b->max_ms)
		b->max_ms = ms;
	if (ms >= (u64)high_th)
		b->high_cnt++;
	else if (ms >= (u64)low_th)
		b->low_cnt++;
}

static void hi_record_sample(enum hi_sched_type type, struct task_struct *tsk, u64 delay_ns)
{
	struct hi_sched_stat *st = &hi_stats[type];
	u64 ms = delay_ns >> 20;
	unsigned long flags;

	if (!st->ctrl || ms == 0)
		return;

	spin_lock_irqsave(&st->lock, flags);
	st->delta_ms = ms;
	hi_bucket_record(&st->all, ms, st->low_thresh_ms, st->high_thresh_ms);
	if (tsk && rt_task(tsk))
		hi_bucket_record(&st->rt, ms, st->low_thresh_ms, st->high_thresh_ms);
	else
		hi_bucket_record(&st->fg, ms, st->low_thresh_ms, st->high_thresh_ms);
	spin_unlock_irqrestore(&st->lock, flags);
}

static void hi_iowait_cb(void *data, struct task_struct *tsk, u64 delay)
{
	hi_record_sample(HI_IOWAIT, tsk, delay);
	if ((delay >> 20) >= (u64)hi_stats[HI_IOWAIT_HUNG].low_thresh_ms)
		hi_record_sample(HI_IOWAIT_HUNG, tsk, delay);
}

static void hi_blocked_cb(void *data, struct task_struct *tsk, u64 delay)
{
	hi_record_sample(HI_DSTATE, tsk, delay);
}

static void hi_wait_cb(void *data, struct task_struct *tsk, u64 delay)
{
	hi_record_sample(HI_SCHED_LATENCY, tsk, delay);
}

static int hi_format_stat(char *buf, size_t sz, const char *mod,
			  struct hi_sched_stat *st)
{
	unsigned long flags;
	struct hi_sched_stat snap;

	spin_lock_irqsave(&st->lock, flags);
	snap = *st;
	spin_unlock_irqrestore(&st->lock, flags);

	return scnprintf(buf, sz,
		"%s_ctrl: %s\n%s_logon: %s\n%s_trig: %s\n"
		"%s_delta_ms: %llu\n%s_low_thresh_ms: %d\n%s_high_thresh_ms: %d\n"
		"%s_max_ms: %llu\n%s_high_cnt: %llu\n%s_low_cnt: %llu\n"
		"%s_total_ms: %llu\n%s_total_cnt: %llu\n"
		"%s_fg_max_ms: %llu\n%s_fg_high_cnt: %llu\n%s_fg_low_cnt: %llu\n"
		"%s_fg_total_ms: %llu\n%s_fg_total_cnt: %llu\n"
		"%s_ux_max_ms: %llu\n%s_ux_high_cnt: %llu\n%s_ux_low_cnt: %llu\n"
		"%s_ux_total_ms: %llu\n%s_ux_total_cnt: %llu\n"
		"%s_rt_max_ms: %llu\n%s_rt_high_cnt: %llu\n%s_rt_low_cnt: %llu\n"
		"%s_rt_total_ms: %llu\n%s_rt_total_cnt: %llu\n"
		"%s_top_app_max_ms: %llu\n%s_top_app_high_cnt: %llu\n%s_top_app_low_cnt: %llu\n"
		"%s_top_app_total_ms: %llu\n%s_top_app_total_cnt: %llu\n"
		"%s_bg_max_ms: %llu\n%s_bg_high_cnt: %llu\n%s_bg_low_cnt: %llu\n"
		"%s_bg_total_ms: %llu\n%s_bg_total_cnt: %llu\n"
		"%s_sys_bg_max_ms: %llu\n%s_sys_bg_high_cnt: %llu\n%s_sys_bg_low_cnt: %llu\n"
		"%s_sys_bg_total_ms: %llu\n%s_sys_bg_total_cnt: %llu\n",
		mod, snap.ctrl ? "true" : "false",
		mod, snap.logon ? "true" : "false",
		mod, snap.trig ? "true" : "false",
		mod, snap.delta_ms, mod, snap.low_thresh_ms, mod, snap.high_thresh_ms,
		mod, snap.all.max_ms, mod, snap.all.high_cnt, mod, snap.all.low_cnt,
		mod, snap.all.total_ms, mod, snap.all.total_cnt,
		mod, snap.fg.max_ms, mod, snap.fg.high_cnt, mod, snap.fg.low_cnt,
		mod, snap.fg.total_ms, mod, snap.fg.total_cnt,
		mod, snap.ux.max_ms, mod, snap.ux.high_cnt, mod, snap.ux.low_cnt,
		mod, snap.ux.total_ms, mod, snap.ux.total_cnt,
		mod, snap.rt.max_ms, mod, snap.rt.high_cnt, mod, snap.rt.low_cnt,
		mod, snap.rt.total_ms, mod, snap.rt.total_cnt,
		mod, snap.top_app.max_ms, mod, snap.top_app.high_cnt, mod, snap.top_app.low_cnt,
		mod, snap.top_app.total_ms, mod, snap.top_app.total_cnt,
		mod, snap.bg.max_ms, mod, snap.bg.high_cnt, mod, snap.bg.low_cnt,
		mod, snap.bg.total_ms, mod, snap.bg.total_cnt,
		mod, snap.sys_bg.max_ms, mod, snap.sys_bg.high_cnt, mod, snap.sys_bg.low_cnt,
		mod, snap.sys_bg.total_ms, mod, snap.sys_bg.total_cnt);
}

#define HI_STAT_PROC_OPS(fn, modstr, idx)				\
static ssize_t fn##_read(struct file *filp, char __user *buff,		\
			 size_t count, loff_t *off)			\
{									\
	char *page = kzalloc(2048, GFP_KERNEL);				\
	ssize_t ret;							\
	int len;							\
									\
	if (!page)							\
		return -ENOMEM;						\
	len = hi_format_stat(page, 2048, modstr, &hi_stats[idx]);	\
	ret = simple_read_from_buffer(buff, count, off, page, len);	\
	kfree(page);							\
	return ret;							\
}									\
static const struct proc_ops proc_##fn##_fops = {			\
	.proc_read = fn##_read,						\
	.proc_lseek = default_llseek,					\
}

HI_STAT_PROC_OPS(iowait, "iowait", HI_IOWAIT);
HI_STAT_PROC_OPS(sched_latency, "sched_latency", HI_SCHED_LATENCY);
HI_STAT_PROC_OPS(dstate, "dstate", HI_DSTATE);
HI_STAT_PROC_OPS(iowait_hung, "iowait_hung", HI_IOWAIT_HUNG);
HI_STAT_PROC_OPS(fsync_wait, "fsync_wait", HI_FSYNC_WAIT);
HI_STAT_PROC_OPS(ion_wait, "ion_wait", HI_ION_WAIT);
HI_STAT_PROC_OPS(emcdrv_iowait, "emcdrv_iowait", HI_EMCDRV_IOWAIT);

static ssize_t alloc_wait_read(struct file *filp, char __user *buff,
			       size_t count, loff_t *off)
{
	char page[512];
	int len;

	len = scnprintf(page, sizeof(page),
		"total_alloc_wait_h_cnt: 0\ntotal_alloc_wait_l_cnt: 0\n"
		"ux_alloc_wait_h_cnt: 0\nux_alloc_wait_l_cnt: 0\n"
		"ux_alloc_wait_max_ms: 0\nux_alloc_wait_max_order: 0\n"
		"fg_alloc_wait_h_cnt: 0\nfg_alloc_wait_l_cnt: 0\n"
		"total_alloc_wait_max_ms: 0\ntotal_alloc_wait_max_order: 0\n"
		"fg_alloc_wait_max_ms: 0\nfg_alloc_wait_max_order: 0\n"
		"alloc_wait_ctrl: true\nalloc_wait_logon: false\nalloc_wait_trig: false\n");

	return simple_read_from_buffer(buff, count, off, page, len);
}

static const struct proc_ops proc_alloc_wait_fops = {
	.proc_read = alloc_wait_read,
	.proc_lseek = default_llseek,
};

static ssize_t cpu_loading_read(struct file *filp, char __user *buff,
				size_t count, loff_t *off)
{
	char buf[32];
	u64 busy = 0, total = 0, pct = 0;
	int cpu, len;

	mutex_lock(&cpu_loading_mutex);
	for_each_online_cpu(cpu) {
		u64 *cpustat = kcpustat_cpu(cpu).cpustat;
		u64 b = cpustat[CPUTIME_USER] + cpustat[CPUTIME_NICE] +
			cpustat[CPUTIME_SYSTEM] + cpustat[CPUTIME_IRQ] +
			cpustat[CPUTIME_SOFTIRQ];
		u64 i = cpustat[CPUTIME_IDLE] + cpustat[CPUTIME_IOWAIT];

		busy += b;
		total += b + i;
	}
	if (hi_cpu_inited && total > hi_prev_total) {
		pct = div64_u64((busy - hi_prev_busy) * 100, total - hi_prev_total);
		if (pct > 100)
			pct = 100;
		hi_last_pct = pct;
	} else {
		pct = hi_last_pct;
	}
	hi_prev_busy = busy;
	hi_prev_total = total;
	hi_cpu_inited = true;
	mutex_unlock(&cpu_loading_mutex);

	len = scnprintf(buf, sizeof(buf), "%llu\n", pct);
	return simple_read_from_buffer(buff, count, off, buf, len);
}

static const struct proc_ops proc_cpu_load_fops = {
	.proc_read = cpu_loading_read,
	.proc_lseek = default_llseek,
};

static ssize_t cpu_info_read(struct file *filp, char __user *buff,
			     size_t count, loff_t *off)
{
	char buf[256];
	int cpu, len = 0;

	for_each_online_cpu(cpu) {
		len += scnprintf(buf + len, sizeof(buf) - len, "%u ",
				 cpufreq_quick_get_max(cpu));
	}
	if (len > 0 && len < sizeof(buf))
		buf[len - 1] = '\n';

	return simple_read_from_buffer(buff, count, off, buf, len);
}

static const struct proc_ops proc_cpu_info_fops = {
	.proc_read = cpu_info_read,
	.proc_lseek = default_llseek,
};

static ssize_t kswapd_loading_read(struct file *filp, char __user *buff,
				   size_t count, loff_t *ppos)
{
	char buf[32];
	int len = scnprintf(buf, sizeof(buf), "%lld\n",
			    atomic64_read(&hi_kswapd_wakes));

	return simple_read_from_buffer(buff, count, ppos, buf, len);
}

static const struct proc_ops proc_kswapd_loading_fops = {
	.proc_read = kswapd_loading_read,
	.proc_lseek = default_llseek,
};

static ssize_t kmalloc_used_read(struct file *filp, char __user *buff,
				 size_t count, loff_t *ppos)
{
	char buf[32];
	unsigned long bytes = global_node_page_state(NR_SLAB_RECLAIMABLE_B) +
			      global_node_page_state(NR_SLAB_UNRECLAIMABLE_B);
	int len = scnprintf(buf, sizeof(buf), "%lu\n", bytes >> 10);

	return simple_read_from_buffer(buff, count, ppos, buf, len);
}

static const struct proc_ops proc_kmalloc_used_fops = {
	.proc_read = kmalloc_used_read,
	.proc_lseek = default_llseek,
};

static ssize_t vmalloc_used_read(struct file *filp, char __user *buff,
				 size_t count, loff_t *ppos)
{
	char buf[32];
	unsigned long kb = vmalloc_nr_pages() << (PAGE_SHIFT - 10);
	int len = scnprintf(buf, sizeof(buf), "%lu\n", kb);

	return simple_read_from_buffer(buff, count, ppos, buf, len);
}

static const struct proc_ops proc_vmalloc_used_fops = {
	.proc_read = vmalloc_used_read,
	.proc_lseek = default_llseek,
};

static ssize_t hi_zero_read(struct file *filp, char __user *buff,
			    size_t count, loff_t *ppos)
{
	return simple_read_from_buffer(buff, count, ppos, "0\n", 2);
}

static const struct proc_ops proc_zero_fops = {
	.proc_read = hi_zero_read,
	.proc_lseek = default_llseek,
};

static ssize_t reclaim_enable_read(struct file *filp, char __user *buff,
				   size_t count, loff_t *ppos)
{
	char buf[16];
	int len = scnprintf(buf, sizeof(buf), "%d\n", global_process_reclaim_enable);

	return simple_read_from_buffer(buff, count, ppos, buf, len);
}

static ssize_t reclaim_enable_write(struct file *filp, const char __user *buff,
				    size_t count, loff_t *ppos)
{
	char buf[16];
	int val, err;

	if (count >= sizeof(buf))
		count = sizeof(buf) - 1;
	if (copy_from_user(buf, buff, count))
		return -EFAULT;
	buf[count] = '\0';

	err = kstrtoint(strstrip(buf), 10, &val);
	if (err)
		return err;
	global_process_reclaim_enable = val;
	return count;
}

static const struct proc_ops proc_reclaim_enable_fops = {
	.proc_read = reclaim_enable_read,
	.proc_write = reclaim_enable_write,
};

static ssize_t para_update_write(struct file *filp, const char __user *buff,
				 size_t count, loff_t *ppos)
{
	return count;
}

static const struct proc_ops proc_para_fops = {
	.proc_read = hi_zero_read,
	.proc_write = para_update_write,
};

static ssize_t thresh_read_common(struct file *filp, char __user *buff,
				  size_t count, loff_t *ppos,
				  enum hi_sched_type idx)
{
	char buf[64];
	int len = scnprintf(buf, sizeof(buf), "low:%d high:%d\n",
			    hi_stats[idx].low_thresh_ms,
			    hi_stats[idx].high_thresh_ms);

	return simple_read_from_buffer(buff, count, ppos, buf, len);
}

static ssize_t thresh_write_common(const char __user *buff, size_t count,
				   enum hi_sched_type idx)
{
	char buf[32];
	int low = 0, high = 0;

	if (count >= sizeof(buf))
		count = sizeof(buf) - 1;
	if (copy_from_user(buf, buff, count))
		return -EFAULT;
	buf[count] = '\0';

	if (sscanf(buf, "%d %d", &low, &high) == 2 && low > 0 && high >= low) {
		hi_stats[idx].low_thresh_ms = low;
		hi_stats[idx].high_thresh_ms = high;
	}
	return count;
}

static ssize_t iowait_thresh_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	return thresh_read_common(f, b, c, p, HI_IOWAIT);
}

static ssize_t iowait_thresh_write(struct file *f, const char __user *b, size_t c, loff_t *p)
{
	return thresh_write_common(b, c, HI_IOWAIT);
}

static const struct proc_ops proc_iowait_thresh_fops = {
	.proc_read = iowait_thresh_read,
	.proc_write = iowait_thresh_write,
};

static ssize_t sched_lat_thresh_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	return thresh_read_common(f, b, c, p, HI_SCHED_LATENCY);
}

static ssize_t sched_lat_thresh_write(struct file *f, const char __user *b, size_t c, loff_t *p)
{
	return thresh_write_common(b, c, HI_SCHED_LATENCY);
}

static const struct proc_ops proc_sched_latency_thresh_fops = {
	.proc_read = sched_lat_thresh_read,
	.proc_write = sched_lat_thresh_write,
};

static int __init oplus_healthinfo_gki_init(void)
{
	int i, cpu;

	for (i = 0; i < HI_MAX; i++) {
		spin_lock_init(&hi_stats[i].lock);
		if (!hi_stats[i].low_thresh_ms) {
			hi_stats[i].ctrl = true;
			hi_stats[i].low_thresh_ms = 100;
			hi_stats[i].high_thresh_ms = 500;
		}
	}

	for_each_online_cpu(cpu) {
		u64 *cpustat = kcpustat_cpu(cpu).cpustat;
		u64 b = cpustat[CPUTIME_USER] + cpustat[CPUTIME_NICE] +
			cpustat[CPUTIME_SYSTEM] + cpustat[CPUTIME_IRQ] +
			cpustat[CPUTIME_SOFTIRQ];
		u64 idle = cpustat[CPUTIME_IDLE] + cpustat[CPUTIME_IOWAIT];

		hi_prev_busy += b;
		hi_prev_total += b + idle;
	}
	hi_cpu_inited = true;

	register_trace_sched_stat_iowait(hi_iowait_cb, NULL);
	register_trace_sched_stat_blocked(hi_blocked_cb, NULL);
	register_trace_sched_stat_wait(hi_wait_cb, NULL);
	register_trace_mm_vmscan_kswapd_wake(hi_kswapd_wake_cb, NULL);

	healthinfo_dir = proc_mkdir("oplus_healthinfo", NULL);
	if (!healthinfo_dir)
		goto err_unreg;

	proc_create("para_update", 0666, healthinfo_dir, &proc_para_fops);
	proc_create("cpu_loading", 0444, healthinfo_dir, &proc_cpu_load_fops);
	proc_create("iowait", 0444, healthinfo_dir, &proc_iowait_fops);
	proc_create("sched_latency", 0444, healthinfo_dir, &proc_sched_latency_fops);
	proc_create("dstate", 0444, healthinfo_dir, &proc_dstate_fops);
	proc_create("iowait_hung", 0444, healthinfo_dir, &proc_iowait_hung_fops);
	proc_create("fsync_wait", 0444, healthinfo_dir, &proc_fsync_wait_fops);
	proc_create("ion_wait", 0444, healthinfo_dir, &proc_ion_wait_fops);
	proc_create("emcdrv_iowait", 0444, healthinfo_dir, &proc_emcdrv_iowait_fops);
	proc_create("alloc_wait", 0444, healthinfo_dir, &proc_alloc_wait_fops);
	proc_create("cpu_info", 0444, healthinfo_dir, &proc_cpu_info_fops);
	proc_create("kswapd_loading", 0444, healthinfo_dir, &proc_kswapd_loading_fops);
	proc_create("ufs_feature", 0444, healthinfo_dir, &proc_zero_fops);
	proc_create("kmalloc_used", 0444, healthinfo_dir, &proc_kmalloc_used_fops);
	proc_create("vmalloc_used", 0444, healthinfo_dir, &proc_vmalloc_used_fops);
	proc_create("process_reclaim_enable", 0666, healthinfo_dir, &proc_reclaim_enable_fops);

	sched_thresh_dir = proc_mkdir("sched_thresh", healthinfo_dir);
	if (sched_thresh_dir) {
		proc_create("iowait_thresh", 0666, sched_thresh_dir, &proc_iowait_thresh_fops);
		proc_create("sched_latency_thresh", 0666, sched_thresh_dir, &proc_sched_latency_thresh_fops);
	}

	pr_info("oplus_healthinfo_gki: initialized\n");
	return 0;

err_unreg:
	unregister_trace_sched_stat_iowait(hi_iowait_cb, NULL);
	unregister_trace_sched_stat_blocked(hi_blocked_cb, NULL);
	unregister_trace_sched_stat_wait(hi_wait_cb, NULL);
	unregister_trace_mm_vmscan_kswapd_wake(hi_kswapd_wake_cb, NULL);
	return -ENOMEM;
}

static void __exit oplus_healthinfo_gki_exit(void)
{
	unregister_trace_sched_stat_iowait(hi_iowait_cb, NULL);
	unregister_trace_sched_stat_blocked(hi_blocked_cb, NULL);
	unregister_trace_sched_stat_wait(hi_wait_cb, NULL);
	unregister_trace_mm_vmscan_kswapd_wake(hi_kswapd_wake_cb, NULL);
	tracepoint_synchronize_unregister();
	proc_remove(healthinfo_dir);
}

module_init(oplus_healthinfo_gki_init);
module_exit(oplus_healthinfo_gki_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPLUS GKI-safe HealthInfo monitor");
