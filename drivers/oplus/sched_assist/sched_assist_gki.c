// SPDX-License-Identifier: GPL-2.0-only
/*
 * GKI-safe OPLUS sched_assist UX adapter.
 *
 * Provides /proc/oplus_scheduler/sched_assist/* nodes for ColorOS
 * without touching android_oem_data1[] or conflicting android_rvh_*
 * scheduler hooks (safe alongside vendor_boot sched_walt/mi_schedule/metis).
 * Boosts UX/important tasks via standard uclamp_min + nice priority.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/hashtable.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/cred.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/string.h>
#include <linux/ioctl.h>
#include <uapi/linux/sched.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/sched.h>

#define UX_MAGIC			0x27
#define CMD_UX_READ			_IOR(UX_MAGIC, 0, int[2])
#define CMD_UX_WRITE			_IOW(UX_MAGIC, 1, int[3])

/* OPLUS sched_assist UX flags (from sa_common.h) */
#define SA_OPT_CLEAR			(0)
#define SA_TYPE_LIGHT			(1 << 0)
#define SA_TYPE_HEAVY			(1 << 1)
#define SA_TYPE_ANIMATOR		(1 << 2)
#define SA_TYPE_LISTPICK		(1 << 3)
#define SA_TYPE_MQ_VIP			(1 << 4)
#define SA_OPT_SET			(1 << 7)
#define SA_OPT_RESET			(1 << 8)
#define SA_OPT_SET_PRIORITY		(1 << 9)
#define SA_TYPE_SWIFT			(1 << 14)
#define SA_TYPE_ONCE			(1 << 15)
#define SA_TYPE_INHERIT			(1 << 16)

#define SCHED_ASSIST_UX_MASK		(SA_TYPE_LIGHT | SA_TYPE_HEAVY | SA_TYPE_ANIMATOR | SA_TYPE_LISTPICK | SA_TYPE_SWIFT)
#define SCHED_ASSIST_UX_PRIORITY_MASK	(0xFF000000)

#define SA_SCENE_OPT_CLEAR		(0)
#define SA_SCENE_OPT_SET		(1 << 7)

#define ROOT_UID			0
#define SYSTEM_UID			1000
#define OPT_STR_MAX			3

struct sa_task_entry {
	struct hlist_node node;
	pid_t pid;
	int ux_state;
	unsigned long im_flag;
	bool boosted;
	int orig_nice;
	unsigned int orig_uclamp_min;
};

static DEFINE_HASHTABLE(sa_task_htable, 8);
static DEFINE_SPINLOCK(sa_lock);

static int global_sched_assist_enabled = 1;
static int global_sched_assist_scene;
static int global_debug_enabled;
static int global_sched_group_enabled;
static int global_sched_ddl_enabled;
static int global_disable_setting;
static int global_silver_perf_core;
static int global_lowend_plat_opt;

static int global_ux_task_pid = -1;
static int global_im_flag_pid = -1;
static int save_top_app_tgid = -1;
static unsigned int top_app_type;
static int save_audio_tgid = -1;

static int sa_active_count;
static u64 sa_boost_count;
static u64 sa_clear_count;

static struct proc_dir_entry *d_oplus_scheduler;
static struct proc_dir_entry *d_sched_assist;

static struct sa_task_entry *sa_find_locked(pid_t pid)
{
	struct sa_task_entry *entry;

	hash_for_each_possible(sa_task_htable, entry, node, pid) {
		if (entry->pid == pid)
			return entry;
	}
	return NULL;
}

static void sa_sched_process_free(void *data, struct task_struct *p)
{
	struct sa_task_entry *entry;
	unsigned long flags;

	if (!p)
		return;

	spin_lock_irqsave(&sa_lock, flags);
	entry = sa_find_locked(p->pid);
	if (entry) {
		hash_del(&entry->node);
		if (sa_active_count > 0)
			sa_active_count--;
		kfree(entry);
	}
	spin_unlock_irqrestore(&sa_lock, flags);
}

static void sa_apply_uclamp_min(struct task_struct *p, unsigned int util_min)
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

/* Must be called OUTSIDE sa_lock and rcu_read_lock(), holding a ref to p. */
static void sa_update_task_boost(struct task_struct *p, bool set_ux, int ux_val,
				 bool set_im, unsigned long im_val)
{
	struct sa_task_entry *entry, *new_entry = NULL;
	unsigned long flags;
	int final_ux;
	unsigned long final_im;
	bool should_boost;
	bool do_apply = false, do_restore = false;
	bool snap_orig = false;
	int orig_nice = 0, target_nice = 0;
	unsigned int orig_uclamp = 0, target_uclamp = 0;

	if (!p || (p->flags & PF_KTHREAD) || is_idle_task(p))
		return;

	if (set_ux || set_im)
		new_entry = kzalloc(sizeof(*new_entry), GFP_KERNEL);

	spin_lock_irqsave(&sa_lock, flags);
	entry = sa_find_locked(p->pid);
	if (!entry) {
		if (!new_entry) {
			spin_unlock_irqrestore(&sa_lock, flags);
			return;
		}
		entry = new_entry;
		new_entry = NULL;
		entry->pid = p->pid;
		hash_add(sa_task_htable, &entry->node, p->pid);
		sa_active_count++;
	}

	if (set_ux)
		entry->ux_state = ux_val;
	if (set_im)
		entry->im_flag = im_val;

	final_ux = entry->ux_state;
	final_im = entry->im_flag;
	should_boost = global_sched_assist_enabled &&
		       ((final_ux & (SCHED_ASSIST_UX_MASK | SA_TYPE_MQ_VIP)) || final_im);

	if (should_boost) {
		bool has_ux = (final_ux & (SCHED_ASSIST_UX_MASK | SA_TYPE_MQ_VIP)) != 0;

		if (global_lowend_plat_opt) {
			if (final_ux & (SA_TYPE_HEAVY | SA_TYPE_ANIMATOR | SA_TYPE_SWIFT)) {
				target_uclamp = 384;
				target_nice = -6;
			} else if (has_ux) {
				target_uclamp = 192;
				target_nice = -2;
			} else {
				target_uclamp = 0;
				target_nice = -2;
			}
		} else {
			if (final_ux & (SA_TYPE_HEAVY | SA_TYPE_ANIMATOR | SA_TYPE_SWIFT)) {
				target_uclamp = 512;
				target_nice = -8;
			} else {
				target_uclamp = 300;
				target_nice = -4;
			}
			if (global_sched_assist_scene && target_uclamp > 0)
				target_uclamp = min_t(unsigned int, target_uclamp + 128, 768);
		}
		if (!entry->boosted) {
			snap_orig = true;
			entry->boosted = true;
			sa_boost_count++;
		}
		orig_uclamp = entry->orig_uclamp_min;
		do_apply = true;
	} else {
		if (entry->boosted) {
			do_restore = true;
			orig_nice = entry->orig_nice;
			orig_uclamp = entry->orig_uclamp_min;
			entry->boosted = false;
			sa_clear_count++;
		}
		if (final_ux == 0 && final_im == 0) {
			hash_del(&entry->node);
			if (sa_active_count > 0)
				sa_active_count--;
			kfree(entry);
			entry = NULL;
		}
	}
	spin_unlock_irqrestore(&sa_lock, flags);

	kfree(new_entry);

	if (snap_orig) {
		int cur_nice = task_nice(p);
		unsigned int cur_uclamp = 0;

#ifdef CONFIG_UCLAMP_TASK
		if (p->uclamp_req[UCLAMP_MIN].user_defined)
			cur_uclamp = p->uclamp_req[UCLAMP_MIN].value;
#endif
		spin_lock_irqsave(&sa_lock, flags);
		entry = sa_find_locked(p->pid);
		if (entry) {
			entry->orig_nice = cur_nice;
			entry->orig_uclamp_min = cur_uclamp;
		}
		spin_unlock_irqrestore(&sa_lock, flags);
		orig_uclamp = cur_uclamp;
	}

	if (do_apply) {
		if (target_uclamp > 0)
			sa_apply_uclamp_min(p, max(orig_uclamp, target_uclamp));
		if (p->policy == SCHED_NORMAL && task_nice(p) > target_nice)
			set_user_nice(p, target_nice);
	} else if (do_restore) {
		sa_apply_uclamp_min(p, orig_uclamp);
		if (p->policy == SCHED_NORMAL)
			set_user_nice(p, orig_nice);
	}
}

static int sa_get_task_ux(pid_t pid)
{
	struct sa_task_entry *entry;
	unsigned long flags;
	int val = 0;

	spin_lock_irqsave(&sa_lock, flags);
	entry = sa_find_locked(pid);
	if (entry)
		val = entry->ux_state;
	spin_unlock_irqrestore(&sa_lock, flags);
	return val;
}

static unsigned long sa_get_task_im_flag(pid_t pid)
{
	struct sa_task_entry *entry;
	unsigned long flags;
	unsigned long val = 0;

	spin_lock_irqsave(&sa_lock, flags);
	entry = sa_find_locked(pid);
	if (entry)
		val = entry->im_flag;
	spin_unlock_irqrestore(&sa_lock, flags);
	return val;
}

static ssize_t sa_int_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos, int val)
{
	char buffer[16];
	size_t len = snprintf(buffer, sizeof(buffer), "%d\n", val);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static ssize_t sa_int_write(const char __user *buf, size_t count, int *target)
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

#define SA_INT_PROC_OPS(name, var)					\
static ssize_t proc_##name##_read(struct file *file, char __user *buf,	\
				  size_t count, loff_t *ppos)		\
{									\
	return sa_int_read(file, buf, count, ppos, var);		\
}									\
static ssize_t proc_##name##_write(struct file *file, const char __user *buf, \
				   size_t count, loff_t *ppos)		\
{									\
	return sa_int_write(buf, count, &var);				\
}									\
static const struct proc_ops proc_##name##_fops = {			\
	.proc_read = proc_##name##_read,				\
	.proc_write = proc_##name##_write,				\
}

SA_INT_PROC_OPS(sched_assist_enabled, global_sched_assist_enabled);
SA_INT_PROC_OPS(debug_enabled, global_debug_enabled);
SA_INT_PROC_OPS(sched_group_enabled, global_sched_group_enabled);
SA_INT_PROC_OPS(sched_ddl_enabled, global_sched_ddl_enabled);
SA_INT_PROC_OPS(disable_setting, global_disable_setting);
SA_INT_PROC_OPS(silver_perf_core, global_silver_perf_core);
SA_INT_PROC_OPS(lowend_plat_opt, global_lowend_plat_opt);

static ssize_t proc_sched_assist_scene_write(struct file *file, const char __user *buf,
					     size_t count, loff_t *ppos)
{
	static DEFINE_MUTEX(sa_scene_mutex);
	char buffer[16];
	int err, val;

	if (count >= sizeof(buffer))
		count = sizeof(buffer) - 1;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';

	err = kstrtoint(strstrip(buffer), 10, &val);
	if (err)
		return err;

	mutex_lock(&sa_scene_mutex);
	if (val == SA_SCENE_OPT_CLEAR)
		global_sched_assist_scene = val;
	else if (val & SA_SCENE_OPT_SET)
		global_sched_assist_scene |= val & (~SA_SCENE_OPT_SET);
	else if (val & global_sched_assist_scene)
		global_sched_assist_scene &= ~val;
	mutex_unlock(&sa_scene_mutex);

	return count;
}

static ssize_t proc_sched_assist_scene_read(struct file *file, char __user *buf,
					    size_t count, loff_t *ppos)
{
	char buffer[24];
	size_t len = snprintf(buffer, sizeof(buffer), "scene=%d\n", global_sched_assist_scene);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops proc_sched_assist_scene_fops = {
	.proc_read = proc_sched_assist_scene_read,
	.proc_write = proc_sched_assist_scene_write,
};

static void sa_apply_ux_value(struct task_struct *ux_task, int ux_state)
{
	int ux_orig = sa_get_task_ux(ux_task->pid);
	int ux_original = ux_orig;
	bool need_update = true;

	if (ux_state == SA_OPT_CLEAR) {
		ux_orig = (ux_orig & SA_TYPE_ANIMATOR) ? (ux_orig & SA_TYPE_ANIMATOR) : 0;
	} else if (ux_state & SA_OPT_SET) {
		if (ux_state & SA_OPT_SET_PRIORITY)
			ux_orig &= ~SCHED_ASSIST_UX_PRIORITY_MASK;
		ux_orig |= ux_state & ~(SA_OPT_SET | SA_OPT_SET_PRIORITY);
	} else if (ux_orig & ux_state) {
		ux_orig &= ~ux_state;
	} else {
		need_update = false;
	}

	if (need_update) {
		if (ux_original & SA_TYPE_SWIFT)
			ux_orig |= SA_TYPE_SWIFT;
		sa_update_task_boost(ux_task, true, ux_orig, false, 0);
	}
}

bool oplus_sa_is_ux_task(pid_t pid)
{
	return (sa_get_task_ux(pid) & (SCHED_ASSIST_UX_MASK | SA_TYPE_MQ_VIP)) != 0;
}
EXPORT_SYMBOL_GPL(oplus_sa_is_ux_task);

static ssize_t proc_ux_task_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	char buffer[64];
	char *str, *token;
	char opt_str[OPT_STR_MAX][16] = {"0", "0", "0"};
	int cnt = 0, pid = 0, ux_state = 0, err;
	int uid = from_kuid(&init_user_ns, current_uid());
	struct task_struct *ux_task;

	if (SYSTEM_UID != uid && ROOT_UID != uid && global_disable_setting)
		return -EFAULT;

	if (count >= sizeof(buffer))
		count = sizeof(buffer) - 1;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';

	str = strstrip(buffer);
	while ((token = strsep(&str, " ")) && *token && cnt < OPT_STR_MAX) {
		strscpy(opt_str[cnt], token, sizeof(opt_str[cnt]));
		cnt++;
	}

	if (cnt != OPT_STR_MAX) {
		if (cnt == (OPT_STR_MAX - 1) && !strncmp(opt_str[0], "r", 1)) {
			err = kstrtoint(strstrip(opt_str[1]), 10, &pid);
			if (err)
				return err;
			if (pid > 0 && pid <= PID_MAX_DEFAULT)
				global_ux_task_pid = pid;
		}
		return -EFAULT;
	}

	err = kstrtoint(strstrip(opt_str[1]), 10, &pid);
	if (err)
		return err;
	err = kstrtoint(strstrip(opt_str[2]), 10, &ux_state);
	if (err)
		return err;

	if (!strncmp(opt_str[0], "p", 1) && ux_state >= 0 && pid > 0 && pid <= PID_MAX_DEFAULT) {
		rcu_read_lock();
		ux_task = find_task_by_vpid(pid);
		if (ux_task)
			get_task_struct(ux_task);
		rcu_read_unlock();

		if (ux_task) {
			sa_apply_ux_value(ux_task, ux_state);
			put_task_struct(ux_task);
		}
	}

	return count;
}

static ssize_t proc_ux_task_read(struct file *file, char __user *buf,
				 size_t count, loff_t *ppos)
{
	char buffer[256];
	size_t len;
	struct task_struct *task;

	rcu_read_lock();
	task = find_task_by_vpid(global_ux_task_pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();

	if (task) {
		len = snprintf(buffer, sizeof(buffer), "comm=%s pid=%d tgid=%d ux_state=%d\n",
			       task->comm, task->pid, task->tgid, sa_get_task_ux(task->pid));
		put_task_struct(task);
	} else {
		len = snprintf(buffer, sizeof(buffer), "Task not found\n");
	}

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static long proc_ux_task_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	int data[3] = {0};
	struct task_struct *task = NULL;
	long ret = 0;

	if (_IOC_TYPE(cmd) != UX_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case CMD_UX_READ:
		if (copy_from_user(data, (void __user *)arg, sizeof(int[2])))
			return -EFAULT;
		rcu_read_lock();
		task = find_task_by_vpid(data[1]);
		if (task)
			get_task_struct(task);
		rcu_read_unlock();
		if (!task)
			return -ESRCH;
		if (data[0] != 0 && task->tgid != data[0])
			ret = -EINVAL;
		else
			ret = sa_get_task_ux(task->pid);
		put_task_struct(task);
		return ret;
	case CMD_UX_WRITE:
		if (copy_from_user(data, (void __user *)arg, sizeof(int[3])))
			return -EFAULT;
		if (data[2] < 0)
			return -EINVAL;
		rcu_read_lock();
		task = find_task_by_vpid(data[1]);
		if (task)
			get_task_struct(task);
		rcu_read_unlock();
		if (!task)
			return -ESRCH;
		if (data[0] != 0 && task->tgid != data[0]) {
			put_task_struct(task);
			return -EINVAL;
		}
		sa_apply_ux_value(task, data[2]);
		put_task_struct(task);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct proc_ops proc_ux_task_fops = {
	.proc_read = proc_ux_task_read,
	.proc_write = proc_ux_task_write,
	.proc_ioctl = proc_ux_task_ioctl,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = proc_ux_task_ioctl,
#endif
};

static ssize_t proc_im_flag_write(struct file *file, const char __user *buf,
				  size_t count, loff_t *ppos)
{
	static DEFINE_MUTEX(sa_im_mutex);
	char buffer[64];
	char *str, *token;
	char opt_str[OPT_STR_MAX][16] = {"0", "0", "0"};
	int cnt = 0, pid = 0, im_flag = 0, err;
	struct task_struct *task;

	if (count >= sizeof(buffer))
		count = sizeof(buffer) - 1;
	if (copy_from_user(buffer, buf, count))
		return -EFAULT;
	buffer[count] = '\0';

	str = strstrip(buffer);
	while ((token = strsep(&str, " ")) && *token && cnt < OPT_STR_MAX) {
		strscpy(opt_str[cnt], token, sizeof(opt_str[cnt]));
		cnt++;
	}

	if (cnt != OPT_STR_MAX) {
		if (cnt == (OPT_STR_MAX - 1) && !strncmp(opt_str[0], "r", 1)) {
			err = kstrtoint(strstrip(opt_str[1]), 10, &pid);
			if (err)
				return err;
			if (pid > 0 && pid <= PID_MAX_DEFAULT)
				global_im_flag_pid = pid;
			return count;
		}
		return -EFAULT;
	}

	err = kstrtoint(strstrip(opt_str[1]), 10, &pid);
	if (err)
		return err;
	err = kstrtoint(strstrip(opt_str[2]), 10, &im_flag);
	if (err)
		return err;

	mutex_lock(&sa_im_mutex);
	if (!strncmp(opt_str[0], "p", 1) && pid > 0 && pid <= PID_MAX_DEFAULT) {
		rcu_read_lock();
		task = find_task_by_vpid(pid);
		if (task && !(task->flags & PF_KTHREAD))
			get_task_struct(task);
		else
			task = NULL;
		rcu_read_unlock();

		if (task) {
			sa_update_task_boost(task, false, 0, true, (unsigned long)im_flag);
			put_task_struct(task);
		}
	}
	mutex_unlock(&sa_im_mutex);

	return count;
}

static ssize_t proc_im_flag_read(struct file *file, char __user *buf,
				 size_t count, loff_t *ppos)
{
	char buffer[256];
	size_t len;
	struct task_struct *task;

	rcu_read_lock();
	task = find_task_by_vpid(global_im_flag_pid);
	if (task)
		get_task_struct(task);
	rcu_read_unlock();

	if (task) {
		len = snprintf(buffer, sizeof(buffer), "comm=%s pid=%d tgid=%d im_flag=0x%08lx\n",
			       task->comm, task->pid, task->tgid, sa_get_task_im_flag(task->pid));
		put_task_struct(task);
	} else {
		len = snprintf(buffer, sizeof(buffer), "Task not found\n");
	}

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops proc_im_flag_fops = {
	.proc_read = proc_im_flag_read,
	.proc_write = proc_im_flag_write,
};

static ssize_t proc_sched_impt_task_write(struct file *file, const char __user *buf,
					  size_t count, loff_t *ppos)
{
	static DEFINE_MUTEX(impt_thd_mutex);
	char temp_buf[32];
	char *temp_str, *token;
	char in_str[2][16];
	int cnt = 0, err, pid;

	if (count >= sizeof(temp_buf))
		return -EFAULT;
	if (copy_from_user(temp_buf, buf, count))
		return -EFAULT;
	temp_buf[count] = '\0';

	temp_str = strstrip(temp_buf);
	while ((token = strsep(&temp_str, " ")) && *token && cnt < 2) {
		strscpy(in_str[cnt], token, sizeof(in_str[cnt]));
		cnt++;
	}
	if (cnt != 2)
		return -EFAULT;

	err = kstrtoint(strstrip(in_str[1]), 10, &pid);
	if (err)
		return err;
	if (pid < 0 || pid > PID_MAX_DEFAULT)
		return -EINVAL;

	int old_au = -1, new_au = -1;
	bool update_au = false;

	mutex_lock(&impt_thd_mutex);
	if (!strncmp(in_str[0], "fg", 2)) {
		save_top_app_tgid = pid;
		top_app_type = !strncmp(in_str[0], "fgLauncher", 10) ? 1 : 0;
	} else if (!strncmp(in_str[0], "au", 2)) {
		if (save_audio_tgid != pid) {
			old_au = save_audio_tgid;
			new_au = pid;
			save_audio_tgid = pid;
			update_au = true;
		}
	}
	mutex_unlock(&impt_thd_mutex);

	if (update_au) {
		struct task_struct *t;

		if (old_au > 0) {
			rcu_read_lock();
			t = find_task_by_vpid(old_au);
			if (t)
				get_task_struct(t);
			rcu_read_unlock();
			if (t) {
				sa_update_task_boost(t, false, 0, true, 0);
				put_task_struct(t);
			}
		}
		if (new_au > 0) {
			rcu_read_lock();
			t = find_task_by_vpid(new_au);
			if (t)
				get_task_struct(t);
			rcu_read_unlock();
			if (t) {
				sa_update_task_boost(t, false, 0, true, 1);
				put_task_struct(t);
			}
		}
	}

	return count;
}

static ssize_t proc_sched_impt_task_read(struct file *file, char __user *buf,
					 size_t count, loff_t *ppos)
{
	char buffer[48];
	size_t len = snprintf(buffer, sizeof(buffer), "top(%d %u) au(%d)\n",
			      save_top_app_tgid, top_app_type, save_audio_tgid);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops proc_sched_impt_task_fops = {
	.proc_read = proc_sched_impt_task_read,
	.proc_write = proc_sched_impt_task_write,
};

static ssize_t proc_ux_stats_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	char buffer[128];
	size_t len;
	unsigned long flags;
	int active;
	u64 boosts, clears;

	spin_lock_irqsave(&sa_lock, flags);
	active = sa_active_count;
	boosts = sa_boost_count;
	clears = sa_clear_count;
	spin_unlock_irqrestore(&sa_lock, flags);

	len = snprintf(buffer, sizeof(buffer),
		       "enabled=%d scene=%d active=%d boosts=%llu clears=%llu\n",
		       global_sched_assist_enabled, global_sched_assist_scene,
		       active, boosts, clears);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static const struct proc_ops proc_ux_stats_fops = {
	.proc_read = proc_ux_stats_read,
};

static int __init oplus_sched_assist_gki_init(void)
{
	int ret;

	ret = register_trace_sched_process_free(sa_sched_process_free, NULL);
	if (ret) {
		pr_err("oplus_sched_assist_gki: register sched_process_free failed: %d\n", ret);
		return ret;
	}

	d_oplus_scheduler = proc_mkdir("oplus_scheduler", NULL);
	if (!d_oplus_scheduler)
		goto err_unreg;

	d_sched_assist = proc_mkdir("sched_assist", d_oplus_scheduler);
	if (!d_sched_assist)
		goto err_proc;

	proc_create("debug_enabled", 0666, d_sched_assist, &proc_debug_enabled_fops);
	proc_create("sched_assist_enabled", 0666, d_sched_assist, &proc_sched_assist_enabled_fops);
	proc_create("sched_assist_scene", 0666, d_sched_assist, &proc_sched_assist_scene_fops);
	proc_create("sched_group_enabled", 0666, d_sched_assist, &proc_sched_group_enabled_fops);
	proc_create("sched_ddl_enabled", 0666, d_sched_assist, &proc_sched_ddl_enabled_fops);
	proc_create("ux_task", 0666, d_sched_assist, &proc_ux_task_fops);
	proc_create("ux_task_app", 0666, d_sched_assist, &proc_ux_task_fops);
	proc_create("im_flag", 0666, d_sched_assist, &proc_im_flag_fops);
	proc_create("im_flag_app", 0666, d_sched_assist, &proc_im_flag_fops);
	proc_create("sched_impt_task", 0666, d_sched_assist, &proc_sched_impt_task_fops);
	proc_create("disable_setting", 0666, d_sched_assist, &proc_disable_setting_fops);
	proc_create("silver_perf_core", 0666, d_sched_assist, &proc_silver_perf_core_fops);
	proc_create("lowend_plat_opt", 0666, d_sched_assist, &proc_lowend_plat_opt_fops);
	proc_create("ux_stats", 0444, d_sched_assist, &proc_ux_stats_fops);

	pr_info("oplus_sched_assist_gki: initialized (uclamp/nice UX adapter)\n");
	return 0;

err_proc:
	proc_remove(d_oplus_scheduler);
err_unreg:
	unregister_trace_sched_process_free(sa_sched_process_free, NULL);
	return -ENOMEM;
}

static void __exit oplus_sched_assist_gki_exit(void)
{
	struct sa_task_entry *entry;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	unregister_trace_sched_process_free(sa_sched_process_free, NULL);
	tracepoint_synchronize_unregister();

	proc_remove(d_sched_assist);
	proc_remove(d_oplus_scheduler);

	spin_lock_irqsave(&sa_lock, flags);
	hash_for_each_safe(sa_task_htable, bkt, tmp, entry, node) {
		hash_del(&entry->node);
		kfree(entry);
	}
	spin_unlock_irqrestore(&sa_lock, flags);
}

module_init(oplus_sched_assist_gki_init);
module_exit(oplus_sched_assist_gki_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPLUS GKI-safe sched_assist UX adapter");
