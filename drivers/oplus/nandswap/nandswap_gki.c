// SPDX-License-Identifier: GPL-2.0-only
/*
 * GKI-safe OPLUS nandswap & Athena memcg adapter.
 *
 * Provides /proc/nandswap/* and legacy memcg v1 cftypes
 * (memory.force_shrink_file, memory.swapd_memcgs_param,
 * memory.swapd_single_memcg_param) without modifying core KMI structs.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/swap.h>
#include <linux/mm.h>
#include <linux/cgroup.h>
#include <linux/memcontrol.h>

static int nandswap_fn_enable = 1;
static int nandswap_swap_ctl;
static int nandswap_dev_life = 1;
static int nandswap_life_protect;

static struct proc_dir_entry *nandswap_dir;

static ssize_t ns_int_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos, int val)
{
	char buffer[16];
	int len = scnprintf(buffer, sizeof(buffer), "%d\n", val);

	return simple_read_from_buffer(buf, count, ppos, buffer, len);
}

static ssize_t ns_int_write(const char __user *buf, size_t count, int *target)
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

#define NS_INT_PROC_OPS(name, var)					\
static ssize_t ns_##name##_read(struct file *file, char __user *buf,	\
				size_t count, loff_t *ppos)		\
{									\
	return ns_int_read(file, buf, count, ppos, var);		\
}									\
static ssize_t ns_##name##_write(struct file *file, const char __user *buf, \
				 size_t count, loff_t *ppos)		\
{									\
	return ns_int_write(buf, count, &var);				\
}									\
static const struct proc_ops ns_##name##_fops = {			\
	.proc_read = ns_##name##_read,					\
	.proc_write = ns_##name##_write,				\
}

NS_INT_PROC_OPS(fn_enable, nandswap_fn_enable);
NS_INT_PROC_OPS(swap_ctl, nandswap_swap_ctl);
NS_INT_PROC_OPS(dev_life, nandswap_dev_life);
NS_INT_PROC_OPS(life_protect, nandswap_life_protect);

static int ns_stat_info_show(struct seq_file *m, void *v)
{
	struct sysinfo si;

	si_swapinfo(&si);
	seq_printf(m, "fn_enable: %d\n", nandswap_fn_enable);
	seq_printf(m, "swap_total_pages: %lu\n", si.totalswap);
	seq_printf(m, "swap_free_pages: %lu\n", si.freeswap);
	seq_printf(m, "swap_used_pages: %lu\n",
		   si.totalswap > si.freeswap ? si.totalswap - si.freeswap : 0);
	return 0;
}

static int ns_stat_info_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, ns_stat_info_show, inode);
}

static const struct proc_ops ns_stat_info_fops = {
	.proc_open = ns_stat_info_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

#ifdef CONFIG_MEMCG
static DEFINE_MUTEX(ns_memcg_param_lock);
static char swapd_memcgs_param_buf[128] = "0";
static char swapd_single_memcg_param_buf[128] = "0";

static ssize_t force_shrink_file_write(struct kernfs_open_file *of, char *buf,
				       size_t nbytes, loff_t off)
{
	struct mem_cgroup *memcg = mem_cgroup_from_css(of_css(of));
	unsigned long nr_pages = 0;
	int err;

	if (!memcg)
		return -EINVAL;

	err = kstrtoul(strstrip(buf), 10, &nr_pages);
	if (err)
		return err;

	if (nr_pages > 0) {
		if (nr_pages > 65536)
			nr_pages = 65536;
		try_to_free_mem_cgroup_pages(memcg, nr_pages, GFP_KERNEL, 0);
	}
	return nbytes;
}

static int swapd_memcgs_param_show(struct seq_file *m, void *v)
{
	mutex_lock(&ns_memcg_param_lock);
	seq_printf(m, "%s\n", swapd_memcgs_param_buf);
	mutex_unlock(&ns_memcg_param_lock);
	return 0;
}

static ssize_t swapd_memcgs_param_write(struct kernfs_open_file *of, char *buf,
					size_t nbytes, loff_t off)
{
	mutex_lock(&ns_memcg_param_lock);
	strscpy(swapd_memcgs_param_buf, strstrip(buf), sizeof(swapd_memcgs_param_buf));
	mutex_unlock(&ns_memcg_param_lock);
	return nbytes;
}

static int swapd_single_memcg_param_show(struct seq_file *m, void *v)
{
	mutex_lock(&ns_memcg_param_lock);
	seq_printf(m, "%s\n", swapd_single_memcg_param_buf);
	mutex_unlock(&ns_memcg_param_lock);
	return 0;
}

static ssize_t swapd_single_memcg_param_write(struct kernfs_open_file *of, char *buf,
					       size_t nbytes, loff_t off)
{
	mutex_lock(&ns_memcg_param_lock);
	strscpy(swapd_single_memcg_param_buf, strstrip(buf),
		sizeof(swapd_single_memcg_param_buf));
	mutex_unlock(&ns_memcg_param_lock);
	return nbytes;
}

static struct cftype nandswap_memcg_legacy_files[] = {
	{
		.name = "force_shrink_file",
		.write = force_shrink_file_write,
	},
	{
		.name = "swapd_memcgs_param",
		.seq_show = swapd_memcgs_param_show,
		.write = swapd_memcgs_param_write,
	},
	{
		.name = "swapd_single_memcg_param",
		.seq_show = swapd_single_memcg_param_show,
		.write = swapd_single_memcg_param_write,
	},
	{ }
};
#endif /* CONFIG_MEMCG */

static int __init oplus_nandswap_gki_init(void)
{
	nandswap_dir = proc_mkdir("nandswap", NULL);
	if (!nandswap_dir)
		return -ENOMEM;

	proc_create("fn_enable", 0664, nandswap_dir, &ns_fn_enable_fops);
	proc_create("swap_ctl", 0664, nandswap_dir, &ns_swap_ctl_fops);
	proc_create("dev_life", 0664, nandswap_dir, &ns_dev_life_fops);
	proc_create("life_protect", 0664, nandswap_dir, &ns_life_protect_fops);
	proc_create("stat_info", 0444, nandswap_dir, &ns_stat_info_fops);

#ifdef CONFIG_MEMCG
	if (cgroup_add_legacy_cftypes(&memory_cgrp_subsys, nandswap_memcg_legacy_files))
		pr_warn("oplus_nandswap_gki: failed to register memcg cftypes\n");
#endif

	pr_info("oplus_nandswap_gki: initialized\n");
	return 0;
}

static void __exit oplus_nandswap_gki_exit(void)
{
#ifdef CONFIG_MEMCG
	cgroup_rm_cftypes(nandswap_memcg_legacy_files);
#endif
	proc_remove(nandswap_dir);
}

module_init(oplus_nandswap_gki_init);
module_exit(oplus_nandswap_gki_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPLUS GKI-safe nandswap and Athena memcg adapter");
