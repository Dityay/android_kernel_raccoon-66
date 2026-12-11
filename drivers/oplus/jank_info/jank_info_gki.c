// SPDX-License-Identifier: GPL-2.0-only
/*
 * GKI-safe OPLUS jank_info procfs adapter.
 *
 * Provides /proc/jank_info/cpu_jank_info/{fg_freqs_threshold,jank_info_enable}.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/string.h>

static DEFINE_MUTEX(ji_mutex);
static char fg_freqs_threshold_buf[64] = "0";
static int jank_info_enable = 1;

static struct proc_dir_entry *jank_info_dir;
static struct proc_dir_entry *cpu_jank_info_dir;

static ssize_t ji_freqs_read(struct file *file, char __user *buf,
			     size_t count, loff_t *ppos)
{
	char tmp[72];
	int len;

	mutex_lock(&ji_mutex);
	len = scnprintf(tmp, sizeof(tmp), "%s\n", fg_freqs_threshold_buf);
	mutex_unlock(&ji_mutex);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t ji_freqs_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *ppos)
{
	char tmp[64];

	if (count >= sizeof(tmp))
		count = sizeof(tmp) - 1;
	if (copy_from_user(tmp, buf, count))
		return -EFAULT;
	tmp[count] = '\0';

	mutex_lock(&ji_mutex);
	strscpy(fg_freqs_threshold_buf, strstrip(tmp), sizeof(fg_freqs_threshold_buf));
	mutex_unlock(&ji_mutex);
	return count;
}

static const struct proc_ops ji_freqs_fops = {
	.proc_read = ji_freqs_read,
	.proc_write = ji_freqs_write,
};

static ssize_t ji_enable_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	char tmp[16];
	int len = scnprintf(tmp, sizeof(tmp), "%d\n", jank_info_enable);

	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t ji_enable_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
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

	jank_info_enable = val;
	return count;
}

static const struct proc_ops ji_enable_fops = {
	.proc_read = ji_enable_read,
	.proc_write = ji_enable_write,
};

static int __init oplus_jank_info_gki_init(void)
{
	jank_info_dir = proc_mkdir("jank_info", NULL);
	if (!jank_info_dir)
		return -ENOMEM;

	cpu_jank_info_dir = proc_mkdir("cpu_jank_info", jank_info_dir);
	if (!cpu_jank_info_dir) {
		proc_remove(jank_info_dir);
		return -ENOMEM;
	}

	proc_create("fg_freqs_threshold", 0664, cpu_jank_info_dir, &ji_freqs_fops);
	proc_create("jank_info_enable", 0664, cpu_jank_info_dir, &ji_enable_fops);

	pr_info("oplus_jank_info_gki: initialized\n");
	return 0;
}

static void __exit oplus_jank_info_gki_exit(void)
{
	proc_remove(jank_info_dir);
}

module_init(oplus_jank_info_gki_init);
module_exit(oplus_jank_info_gki_exit);
MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("OPLUS GKI-safe jank_info procfs adapter");
