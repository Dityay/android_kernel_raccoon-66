// SPDX-License-Identifier: GPL-2.0-only
/*
 * GKI-safe OPLUS binder UX priority inheritance adapter.
 *
 * Uses standard android_vh_binder_set_priority / restore_priority
 * multi-probe vendor hooks to boost binder worker nice priority when
 * serving UX tasks marked in sched_assist_gki.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/hashtable.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/sched.h>
#include <uapi/linux/sched.h>
#include <trace/hooks/binder.h>
#include <trace/events/sched.h>

#if IS_ENABLED(CONFIG_OPLUS_FEATURE_SCHED_ASSIST)
extern bool oplus_sa_is_ux_task(pid_t pid);
#else
static inline bool oplus_sa_is_ux_task(pid_t pid) { return false; }
#endif

struct ob_task_entry {
	struct hlist_node node;
	pid_t pid;
	int orig_nice;
};

static DEFINE_HASHTABLE(ob_htable, 7);
static DEFINE_SPINLOCK(ob_lock);

static int ob_ux_enable = 1;
static int ob_debug;
static int ob_active;
static u64 ob_boosts;
static u64 ob_restores;

static struct proc_dir_entry *ob_dir;

static struct ob_task_entry *ob_find_locked(pid_t pid)
{
	struct ob_task_entry *entry;

	hash_for_each_possible(ob_htable, entry, node, pid) {
		if (entry->pid == pid)
			return entry;
	}
	return NULL;
}

static void ob_process_free(void *data, struct task_struct *p)
{
	struct ob_task_entry *entry;
	unsigned long flags;

	if (!p)
		return;

	spin_lock_irqsave(&ob_lock, flags);
	entry = ob_find_locked(p->pid);
	if (entry) {
		hash_del(&entry->node);
		if (ob_active > 0)
			ob_active--;
		kfree(entry);
	}
	spin_unlock_irqrestore(&ob_lock, flags);
}

static void ob_set_priority(void *data, struct binder_transaction *t,
			    struct task_struct *task)
{
	struct ob_task_entry *entry, *new_entry;
	unsigned long flags;
	bool should_boost = false;

	if (!ob_ux_enable || !task || (task->flags & PF_KTHREAD))
		return;
	if (task->policy != SCHED_NORMAL || task_nice(task) <= -4)
		return;
	if (!oplus_sa_is_ux_task(current->pid))
		return;

	new_entry = kzalloc(sizeof(*new_entry), GFP_ATOMIC);
	if (!new_entry)
		return;

	spin_lock_irqsave(&ob_lock, flags);
	entry = ob_find_locked(task->pid);
	if (!entry) {
		new_entry->pid = task->pid;
		new_entry->orig_nice = task_nice(task);
		hash_add(ob_htable, &new_entry->node, task->pid);
		ob_active++;
		ob_boosts++;
		should_boost = true;
		new_entry = NULL;
	}
	spin_unlock_irqrestore(&ob_lock, flags);

	kfree(new_entry);

	if (should_boost)
		set_user_nice(task, -4);
}

static void ob_restore_priority(void *data, struct binder_transaction *t,
				struct task_struct *task)
{
	struct ob_task_entry *entry;
	unsigned long flags;
	bool do_restore = false;
	int orig_nice = 0;

	if (!task)
		return;

	spin_lock_irqsave(&ob_lock, flags);
	entry = ob_find_locked(task->pid);
	if (entry) {
		orig_nice = entry->orig_nice;
		hash_del(&entry->node);
		if (ob_active > 0)
			ob_active--;
		ob_restores++;
		do_restore = true;
		kfree(entry);
	}
	spin_unlock_irqrestore(&ob_lock, flags);

	if (do_restore && task->policy == SCHED_NORMAL)
		set_user_nice(task, orig_nice);
}

static ssize_t ob_int_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos, int val)
{
	char tmp[16];
	int len = scnprintf(tmp, sizeof(tmp), "%d\n", val);

	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t ob_int_write(const char __user *buf, size_t count, int *target)
{
	char tmp[16];
	int val, err;

	if (count >= sizeof(tmp))
		count = sizeof(tmp) - 1;
	if (copy_from_user(tmp, buf, count))
		return -EFAULT;
	tmp[count] = '\0';

	err = kstrtoint(strstrip(tmp), 10, &val);
	if (err)
		return err;

	*target = val;
	return count;
}

static ssize_t ob_ux_enable_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	return ob_int_read(f, b, c, p, ob_ux_enable);
}

static ssize_t ob_ux_enable_write(struct file *f, const char __user *b, size_t c, loff_t *p)
{
	return ob_int_write(b, c, &ob_ux_enable);
}

static const struct proc_ops ob_ux_enable_fops = {
	.proc_read = ob_ux_enable_read,
	.proc_write = ob_ux_enable_write,
};

static ssize_t ob_debug_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	return ob_int_read(f, b, c, p, ob_debug);
}

static ssize_t ob_debug_write(struct file *f, const char __user *b, size_t c, loff_t *p)
{
	return ob_int_write(b, c, &ob_debug);
}

static const struct proc_ops ob_debug_fops = {
	.proc_read = ob_debug_read,
	.proc_write = ob_debug_write,
};

static ssize_t ob_stats_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	char tmp[128];
	unsigned long flags;
	int active, len;
	u64 boosts, restores;

	spin_lock_irqsave(&ob_lock, flags);
	active = ob_active;
	boosts = ob_boosts;
	restores = ob_restores;
	spin_unlock_irqrestore(&ob_lock, flags);

	len = scnprintf(tmp, sizeof(tmp),
			"ux_enable=%d active=%d boosts=%llu restores=%llu\n",
			ob_ux_enable, active, boosts, restores);
	return simple_read_from_buffer(b, c, p, tmp, len);
}

static const struct proc_ops ob_stats_fops = {
	.proc_read = ob_stats_read,
};

static int __init oplus_binder_gki_init(void)
{
	int ret;

	ret = register_trace_android_vh_binder_set_priority(ob_set_priority, NULL);
	if (ret)
		return ret;
	ret = register_trace_android_vh_binder_restore_priority(ob_restore_priority, NULL);
	if (ret)
		goto err_unreg_set;
	ret = register_trace_sched_process_free(ob_process_free, NULL);
	if (ret)
		goto err_unreg_restore;

	ob_dir = proc_mkdir("oplus_binder", NULL);
	if (!ob_dir)
		goto err_unreg_free;

	proc_create("ux_enable", 0664, ob_dir, &ob_ux_enable_fops);
	proc_create("debug", 0664, ob_dir, &ob_debug_fops);
	proc_create("stats", 0444, ob_dir, &ob_stats_fops);

	pr_info("oplus_binder_gki: initialized\n");
	return 0;

err_unreg_free:
	unregister_trace_sched_process_free(ob_process_free, NULL);
err_unreg_restore:
	unregister_trace_android_vh_binder_restore_priority(ob_restore_priority, NULL);
err_unreg_set:
	unregister_trace_android_vh_binder_set_priority(ob_set_priority, NULL);
	return -ENOMEM;
}

static void __exit oplus_binder_gki_exit(void)
{
	struct ob_task_entry *entry;
	struct hlist_node *tmp;
	unsigned long flags;
	int bkt;

	unregister_trace_android_vh_binder_set_priority(ob_set_priority, NULL);
	unregister_trace_android_vh_binder_restore_priority(ob_restore_priority, NULL);
	unregister_trace_sched_process_free(ob_process_free, NULL);
	tracepoint_synchronize_unregister();

	proc_remove(ob_dir);

	spin_lock_irqsave(&ob_lock, flags);
	hash_for_each_safe(ob_htable, bkt, tmp, entry, node) {
		hash_del(&entry->node);
		kfree(entry);
	}
	spin_unlock_irqrestore(&ob_lock, flags);
}

module_init(oplus_binder_gki_init);
module_exit(oplus_binder_gki_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPLUS GKI-safe binder UX priority adapter");
