// SPDX-License-Identifier: GPL-2.0-only
/*
 * GKI-safe OPLUS game_opt adapter.
 *
 * Provides /proc/game_opt/* nodes (game_pid, render_pid, ui_assist_thread,
 * cpu_load, heavy_task_info, rt_info, rt_num, dstate_dump, etc.) without
 * touching android_oem_data1[] or registering conflicting android_rvh_* hooks.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kernel_stat.h>
#include <linux/cpumask.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/rt.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/string.h>
#include <uapi/linux/sched.h>
#include <uapi/linux/sched/types.h>

struct go_boost_slot {
	struct mutex lock;
	pid_t pid;
	bool boosted;
	int orig_nice;
	unsigned int orig_uclamp_min;
	unsigned int target_uclamp;
	int target_nice;
};

static struct go_boost_slot render_slot = {
	.lock = __MUTEX_INITIALIZER(render_slot.lock),
	.target_uclamp = 512,
	.target_nice = -8,
};

static struct go_boost_slot ui_assist_slot = {
	.lock = __MUTEX_INITIALIZER(ui_assist_slot.lock),
	.target_uclamp = 384,
	.target_nice = -4,
};

static pid_t global_game_pid;
static pid_t global_rt_pid;
static int global_htb_enable;
static int global_target_fps = 60;
static int global_htb_strategy;
static int global_disable_cpufreq_limit;
static int global_geas_ctrl;
static int global_cpu_min_freq;
static int global_cpu_max_freq;

static DEFINE_MUTEX(gamt_mutex);
static char gamt_buffer[256];

static DEFINE_MUTEX(cpu_load_mutex);
static u64 prev_busy[NR_CPUS];
static u64 prev_total[NR_CPUS];
static u64 last_pct[NR_CPUS];
static bool cpu_load_inited;

static struct proc_dir_entry *game_opt_dir;
static struct proc_dir_entry *task_boost_dir;
static struct proc_dir_entry *early_detect_dir;

static void go_apply_uclamp_min(struct task_struct *p, unsigned int util_min)
{
#ifdef CONFIG_UCLAMP_TASK
	struct sched_attr attr = {
		.size = sizeof(attr),
		.sched_flags = SCHED_FLAG_KEEP_ALL | SCHED_FLAG_UTIL_CLAMP_MIN,
		.sched_util_min = util_min,
	};

	sched_setattr_nocheck(p, &attr);
#endif
}

static struct task_struct *go_find_task(pid_t pid)
{
	struct task_struct *p;

	if (pid <= 0 || pid > PID_MAX_DEFAULT)
		return NULL;

	rcu_read_lock();
	p = find_task_by_vpid(pid);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	return p;
}

static void go_restore_slot_locked(struct go_boost_slot *slot)
{
	struct task_struct *p;

	if (!slot->boosted || slot->pid <= 0)
		return;

	p = go_find_task(slot->pid);
	if (p) {
		if (!(p->flags & PF_KTHREAD) && !is_idle_task(p)) {
			go_apply_uclamp_min(p, slot->orig_uclamp_min);
			if (p->policy == SCHED_NORMAL)
				set_user_nice(p, slot->orig_nice);
		}
		put_task_struct(p);
	}
	slot->boosted = false;
}

static void go_set_slot_pid(struct go_boost_slot *slot, pid_t new_pid)
{
	struct task_struct *p;

	mutex_lock(&slot->lock);
	if (slot->pid == new_pid) {
		mutex_unlock(&slot->lock);
		return;
	}

	go_restore_slot_locked(slot);
	slot->pid = new_pid;

	if (new_pid > 0) {
		p = go_find_task(new_pid);
		if (p) {
			if (!(p->flags & PF_KTHREAD) && !is_idle_task(p)) {
				slot->orig_nice = task_nice(p);
				slot->orig_uclamp_min = 0;
#ifdef CONFIG_UCLAMP_TASK
				if (p->uclamp_req[UCLAMP_MIN].user_defined)
					slot->orig_uclamp_min = p->uclamp_req[UCLAMP_MIN].value;
#endif
				go_apply_uclamp_min(p, max(slot->orig_uclamp_min, slot->target_uclamp));
				if (p->policy == SCHED_NORMAL && task_nice(p) > slot->target_nice)
					set_user_nice(p, slot->target_nice);
				slot->boosted = true;
			}
			put_task_struct(p);
		}
	}
	mutex_unlock(&slot->lock);
}

static ssize_t go_int_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos, int val)
{
	char buffer[16];
	size_t len = snprintf(buffer, sizeof(buffer), "%d\n", val);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static ssize_t go_int_write(const char __user *buf, size_t count, int *target)
{
	char buffer[16];
	int val, err;

	if (count >= sizeof(buffer))
		count = sizeof(buffer) - 1;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';

	err = kstrtoint(strstrip(buffer), 10, &val);
	if (err)
		return err;

	*target = val;
	return count;
}

#define GO_INT_PROC_OPS(name, var)					\
static ssize_t go_##name##_read(struct file *file, char __user *buf,	\
				size_t count, loff_t *ppos)		\
{									\
	return go_int_read(file, buf, count, ppos, var);		\
}									\
static ssize_t go_##name##_write(struct file *file, const char __user *buf, \
				 size_t count, loff_t *ppos)		\
{									\
	return go_int_write(buf, count, &var);				\
}									\
static const struct proc_ops name##_proc_ops = {			\
	.proc_read = go_##name##_read,					\
	.proc_write = go_##name##_write,				\
}

static void go_reapply_slot_uclamp(struct go_boost_slot *slot)
{
	struct task_struct *p;

	mutex_lock(&slot->lock);
	if (slot->boosted && slot->pid > 0) {
		p = go_find_task(slot->pid);
		if (p) {
			if (!(p->flags & PF_KTHREAD) && !is_idle_task(p))
				go_apply_uclamp_min(p, max(slot->orig_uclamp_min,
							   slot->target_uclamp));
			put_task_struct(p);
		}
	}
	mutex_unlock(&slot->lock);
}

static void go_recalc_boost_targets(void)
{
	unsigned int r_uclamp = 512, u_uclamp = 384;

	if (global_target_fps >= 120) {
		r_uclamp = 640;
		u_uclamp = 448;
	} else if (global_target_fps >= 90) {
		r_uclamp = 576;
		u_uclamp = 416;
	}

	if (global_htb_enable > 0) {
		r_uclamp = min_t(unsigned int, r_uclamp + 64, 768);
		u_uclamp = min_t(unsigned int, u_uclamp + 64, 768);
	}

	mutex_lock(&render_slot.lock);
	render_slot.target_uclamp = r_uclamp;
	mutex_unlock(&render_slot.lock);

	mutex_lock(&ui_assist_slot.lock);
	ui_assist_slot.target_uclamp = u_uclamp;
	mutex_unlock(&ui_assist_slot.lock);

	go_reapply_slot_uclamp(&render_slot);
	go_reapply_slot_uclamp(&ui_assist_slot);
}

static ssize_t go_htb_enable_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	return go_int_read(file, buf, count, ppos, global_htb_enable);
}

static ssize_t go_htb_enable_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	ssize_t ret = go_int_write(buf, count, &global_htb_enable);

	if (ret > 0)
		go_recalc_boost_targets();
	return ret;
}

static const struct proc_ops htb_enable_proc_ops = {
	.proc_read = go_htb_enable_read,
	.proc_write = go_htb_enable_write,
};

static ssize_t go_target_fps_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	return go_int_read(file, buf, count, ppos, global_target_fps);
}

static ssize_t go_target_fps_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	ssize_t ret = go_int_write(buf, count, &global_target_fps);

	if (ret > 0)
		go_recalc_boost_targets();
	return ret;
}

static const struct proc_ops target_fps_proc_ops = {
	.proc_read = go_target_fps_read,
	.proc_write = go_target_fps_write,
};

GO_INT_PROC_OPS(game_pid, global_game_pid);
GO_INT_PROC_OPS(htb_strategy, global_htb_strategy);
GO_INT_PROC_OPS(disable_cpufreq_limit, global_disable_cpufreq_limit);
GO_INT_PROC_OPS(geas_ctrl, global_geas_ctrl);
GO_INT_PROC_OPS(cpu_min_freq, global_cpu_min_freq);
GO_INT_PROC_OPS(cpu_max_freq, global_cpu_max_freq);

static ssize_t render_pid_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	return go_int_read(file, buf, count, ppos, render_slot.pid);
}

static ssize_t render_pid_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	int pid = 0;
	ssize_t ret = go_int_write(buf, count, &pid);

	if (ret < 0)
		return ret;
	if (pid < 0 || pid > PID_MAX_DEFAULT)
		return -EINVAL;
	go_set_slot_pid(&render_slot, pid);
	return ret;
}

static const struct proc_ops render_pid_proc_ops = {
	.proc_read = render_pid_read,
	.proc_write = render_pid_write,
};

static ssize_t ui_assist_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	return go_int_read(file, buf, count, ppos, ui_assist_slot.pid);
}

static ssize_t ui_assist_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	int pid = 0;
	ssize_t ret = go_int_write(buf, count, &pid);

	if (ret < 0)
		return ret;
	if (pid < 0 || pid > PID_MAX_DEFAULT)
		return -EINVAL;
	go_set_slot_pid(&ui_assist_slot, pid);
	return ret;
}

static const struct proc_ops ui_assist_thread_proc_ops = {
	.proc_read = ui_assist_read,
	.proc_write = ui_assist_write,
};

static int cpu_load_show(struct seq_file *m, void *v)
{
	int cpu;

	mutex_lock(&cpu_load_mutex);
	for_each_online_cpu(cpu) {
		u64 *cpustat = kcpustat_cpu(cpu).cpustat;
		u64 busy = cpustat[CPUTIME_USER] + cpustat[CPUTIME_NICE] +
			   cpustat[CPUTIME_SYSTEM] + cpustat[CPUTIME_IRQ] +
			   cpustat[CPUTIME_SOFTIRQ];
		u64 idle = cpustat[CPUTIME_IDLE] + cpustat[CPUTIME_IOWAIT];
		u64 total = busy + idle;
		u64 pct = 0;

		if (cpu_load_inited && total > prev_total[cpu]) {
			u64 d_busy = busy - prev_busy[cpu];
			u64 d_total = total - prev_total[cpu];

			pct = div64_u64(d_busy * 100, d_total);
			if (pct > 100)
				pct = 100;
			last_pct[cpu] = pct;
		} else {
			pct = last_pct[cpu];
		}
		prev_busy[cpu] = busy;
		prev_total[cpu] = total;
		seq_printf(m, "cpu%d: %llu%%\n", cpu, pct);
	}
	cpu_load_inited = true;
	mutex_unlock(&cpu_load_mutex);
	return 0;
}

static int cpu_load_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, cpu_load_show, inode);
}

static const struct proc_ops cpu_load_proc_ops = {
	.proc_open = cpu_load_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int heavy_task_info_show(struct seq_file *m, void *v)
{
	struct task_struct *leader, *t;
	int cnt = 0;

	if (global_game_pid <= 0)
		return 0;

	leader = go_find_task(global_game_pid);
	if (!leader)
		return 0;

	rcu_read_lock();
	for_each_thread(leader, t) {
		if (cnt >= 16)
			break;
		seq_printf(m, "%d\t%s\t%llu\n",
			   t->pid, t->comm, t->se.sum_exec_runtime);
		cnt++;
	}
	rcu_read_unlock();
	put_task_struct(leader);
	return 0;
}

static int heavy_task_info_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, heavy_task_info_show, inode);
}

static const struct proc_ops heavy_task_info_proc_ops = {
	.proc_open = heavy_task_info_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int rt_info_show(struct seq_file *m, void *v)
{
	pid_t target = global_rt_pid > 0 ? global_rt_pid : global_game_pid;
	struct task_struct *leader, *t;

	if (target <= 0)
		return 0;

	leader = go_find_task(target);
	if (!leader)
		return 0;

	rcu_read_lock();
	for_each_thread(leader, t) {
		if (rt_task(t) || task_nice(t) < 0)
			seq_printf(m, "%d\t%s\t%d\n", t->pid, t->comm, t->prio);
	}
	rcu_read_unlock();
	put_task_struct(leader);
	return 0;
}

static int rt_info_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, rt_info_show, inode);
}

static ssize_t rt_info_write(struct file *file, const char __user *buf,
			     size_t count, loff_t *ppos)
{
	return go_int_write(buf, count, &global_rt_pid);
}

static const struct proc_ops rt_info_proc_ops = {
	.proc_open = rt_info_open,
	.proc_read = seq_read,
	.proc_write = rt_info_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int rt_num_show(struct seq_file *m, void *v)
{
	pid_t target = global_rt_pid > 0 ? global_rt_pid : global_game_pid;
	struct task_struct *leader, *t;
	int num = 0;

	if (target > 0) {
		leader = go_find_task(target);
		if (leader) {
			rcu_read_lock();
			for_each_thread(leader, t) {
				if (rt_task(t) || task_nice(t) < 0)
					num++;
			}
			rcu_read_unlock();
			put_task_struct(leader);
		}
	}
	seq_printf(m, "%d\n", num);
	return 0;
}

static int rt_num_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, rt_num_show, inode);
}

static const struct proc_ops rt_num_proc_ops = {
	.proc_open = rt_num_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int dstate_dump_show(struct seq_file *m, void *v)
{
	struct task_struct *p;
	int cnt = 0;

	rcu_read_lock();
	for_each_process(p) {
		if (cnt >= 32)
			break;
		if (READ_ONCE(p->__state) & TASK_UNINTERRUPTIBLE) {
			seq_printf(m, "%d\t%d\t%s\n", p->pid, p->tgid, p->comm);
			cnt++;
		}
	}
	rcu_read_unlock();
	return 0;
}

static int dstate_dump_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, dstate_dump_show, inode);
}

static const struct proc_ops dstate_dump_proc_ops = {
	.proc_open = dstate_dump_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int gamt_show(struct seq_file *m, void *v)
{
	mutex_lock(&gamt_mutex);
	seq_puts(m, gamt_buffer);
	mutex_unlock(&gamt_mutex);
	return 0;
}

static int gamt_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, gamt_show, inode);
}

static ssize_t gamt_write(struct file *file, const char __user *buf,
			  size_t count, loff_t *ppos)
{
	size_t len = min_t(size_t, count, sizeof(gamt_buffer) - 1);

	mutex_lock(&gamt_mutex);
	if (copy_from_user(gamt_buffer, buf, len)) {
		mutex_unlock(&gamt_mutex);
		return -EFAULT;
	}
	gamt_buffer[len] = '\0';
	mutex_unlock(&gamt_mutex);
	return count;
}

static const struct proc_ops gamt_proc_ops = {
	.proc_open = gamt_open,
	.proc_read = seq_read,
	.proc_write = gamt_write,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int __init oplus_game_opt_gki_init(void)
{
	game_opt_dir = proc_mkdir("game_opt", NULL);
	if (!game_opt_dir)
		return -ENOMEM;

	task_boost_dir = proc_mkdir("task_boost", game_opt_dir);
	early_detect_dir = proc_mkdir("early_detect", game_opt_dir);

	proc_create("game_pid", 0664, game_opt_dir, &game_pid_proc_ops);
	proc_create("render_pid", 0664, game_opt_dir, &render_pid_proc_ops);
	proc_create("ui_assist_thread", 0664, game_opt_dir, &ui_assist_thread_proc_ops);
	proc_create("cpu_load", 0444, game_opt_dir, &cpu_load_proc_ops);
	proc_create("heavy_task_info", 0444, game_opt_dir, &heavy_task_info_proc_ops);
	proc_create("rt_info", 0664, game_opt_dir, &rt_info_proc_ops);
	proc_create("rt_num", 0444, game_opt_dir, &rt_num_proc_ops);
	proc_create("dstate_dump", 0444, game_opt_dir, &dstate_dump_proc_ops);
	proc_create("gamt", 0664, game_opt_dir, &gamt_proc_ops);
	proc_create("geas_ctrl", 0664, game_opt_dir, &geas_ctrl_proc_ops);
	proc_create("cpu_min_freq", 0664, game_opt_dir, &cpu_min_freq_proc_ops);
	proc_create("cpu_max_freq", 0664, game_opt_dir, &cpu_max_freq_proc_ops);
	proc_create("disable_cpufreq_limit", 0664, game_opt_dir, &disable_cpufreq_limit_proc_ops);

	if (task_boost_dir) {
		proc_create("htb_enable", 0664, task_boost_dir, &htb_enable_proc_ops);
		proc_create("target_fps", 0664, task_boost_dir, &target_fps_proc_ops);
		proc_create("htb_strategy", 0664, task_boost_dir, &htb_strategy_proc_ops);
	}

	int cpu;

	for_each_online_cpu(cpu) {
		u64 *cpustat = kcpustat_cpu(cpu).cpustat;

		prev_busy[cpu] = cpustat[CPUTIME_USER] + cpustat[CPUTIME_NICE] +
				 cpustat[CPUTIME_SYSTEM] + cpustat[CPUTIME_IRQ] +
				 cpustat[CPUTIME_SOFTIRQ];
		prev_total[cpu] = prev_busy[cpu] + cpustat[CPUTIME_IDLE] +
				  cpustat[CPUTIME_IOWAIT];
	}
	cpu_load_inited = true;

	pr_info("oplus_game_opt_gki: initialized\n");
	return 0;
}

static void __exit oplus_game_opt_gki_exit(void)
{
	go_set_slot_pid(&render_slot, 0);
	go_set_slot_pid(&ui_assist_slot, 0);
	proc_remove(game_opt_dir);
}

module_init(oplus_game_opt_gki_init);
module_exit(oplus_game_opt_gki_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPLUS GKI-safe game_opt adapter");
