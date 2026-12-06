// SPDX-License-Identifier: GPL-2.0-only
/*
 * debugfs interface for bring-up:
 *   /sys/kernel/debug/bcm63138-dsl/boot    write 1: load firmware + boot PHY, 0: stop
 *   /sys/kernel/debug/bcm63138-dsl/start   write 0/1: send xdslCfg + 0x103 for line 0/1
 *   /sys/kernel/debug/bcm63138-dsl/cmd     write hex words "0x102 0x0": queue a raw command
 *   /sys/kernel/debug/bcm63138-dsl/status  read: last status messages
 *   /sys/kernel/debug/bcm63138-dsl/rings   read: ring descriptors
 */
#include <linux/debugfs.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "bcm63138_dsl.h"
#include "compat.h"

static ssize_t boot_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	struct bcm_dsl *d = file_inode(f)->i_private;
	bool on;
	int ret;

	ret = kstrtobool_from_user(ubuf, len, &on);
	if (ret)
		return ret;
	if (on)
		ret = bcm_dsl_boot(d);
	else
		bcm_dsl_stop(d);
	return ret ? ret : len;
}

static const struct file_operations boot_fops = {
	.owner = THIS_MODULE,
	.write = boot_write,
	.open = simple_open,
};

static ssize_t start_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	struct bcm_dsl *d = file_inode(f)->i_private;
	unsigned int line;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &line);
	if (ret)
		return ret;
	if (line > 1)
		return -EINVAL;
	ret = bcm_dsl_start_line(d, line);
	return ret ? ret : len;
}

static ssize_t stop_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	struct bcm_dsl *d = file_inode(f)->i_private;
	unsigned int line;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &line);
	if (ret)
		return ret;
	if (line > 1)
		return -EINVAL;
	ret = bcm_dsl_stop_line(d, line);
	return ret ? ret : len;
}

/* "relay ld" (0/1 each): set the line-driver GPIOs by hand, for tests */
static ssize_t ld_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	struct bcm_dsl *d = file_inode(f)->i_private;
	char buf[16];
	unsigned int relay, ld;

	if (!d->be->line_driver)
		return -EOPNOTSUPP;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	if (sscanf(buf, "%u %u", &relay, &ld) != 2 || relay > 1 || ld > 1)
		return -EINVAL;
	d->be->line_driver(d, relay, ld);
	return len;
}

/* AFE PLL channel config: read "ch01 ch45", write "ch01 ch45" (raw), for tests */
static int afepll_show(struct seq_file *s, void *unused)
{
	struct bcm_dsl *d = s->private;
	u32 ch01, ch45;
	int ret;

	if (!d->be->afepll_rd)
		return -EOPNOTSUPP;
	ret = d->be->afepll_rd(d, &ch01, &ch45);
	if (ret)
		return ret;
	seq_printf(s, "%#010x %#010x no_afepll=%d\n", ch01, ch45, d->no_afepll);
	return 0;
}

static int afepll_open(struct inode *inode, struct file *f)
{
	return single_open(f, afepll_show, inode->i_private);
}

static ssize_t afepll_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	struct bcm_dsl *d = ((struct seq_file *)f->private_data)->private;
	char buf[40];
	u32 ch01, ch45;
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	if (!strncmp(buf, "noafepll ", 9)) {
		d->no_afepll = buf[9] == '1';
		return len;
	}
	if (sscanf(buf, "%x %x", &ch01, &ch45) != 2)
		return -EINVAL;
	if (!d->be->afepll_wr)
		return -EOPNOTSUPP;
	ret = d->be->afepll_wr(d, ch01, ch45);
	return ret ? ret : len;
}

static const struct file_operations afepll_fops = {
	.owner = THIS_MODULE,
	.open = afepll_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.write = afepll_write,
};

static const struct file_operations ld_fops = {
	.owner = THIS_MODULE,
	.write = ld_write,
	.open = simple_open,
};

static const struct file_operations stop_fops = {
	.owner = THIS_MODULE,
	.write = stop_write,
	.open = simple_open,
};

static const struct file_operations start_fops = {
	.owner = THIS_MODULE,
	.write = start_write,
	.open = simple_open,
};

static ssize_t cmd_write(struct file *f, const char __user *ubuf, size_t len, loff_t *pos)
{
	struct bcm_dsl *d = file_inode(f)->i_private;
	u32 words[64];
	char *buf, *p, *tok;
	u32 n = 0;
	int ret;

	if (len > 1024)
		return -E2BIG;
	buf = memdup_user_nul(ubuf, len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	p = buf;
	while ((tok = strsep(&p, " \t\n,")) && n < ARRAY_SIZE(words)) {
		if (!*tok)
			continue;
		ret = kstrtou32(tok, 0, &words[n]);
		if (ret)
			goto out;
		n++;
	}
	ret = n ? bcm_dsl_send(d, words, n) : -EINVAL;
out:
	kfree(buf);
	return ret ? ret : len;
}

static const struct file_operations cmd_fops = {
	.owner = THIS_MODULE,
	.write = cmd_write,
	.open = simple_open,
};

static int status_show(struct seq_file *s, void *unused)
{
	struct bcm_dsl *d = s->private;
	unsigned int i, j, start, cnt;
	unsigned long flags;
	struct dsl_status_entry *copy;

	copy = kmalloc_array(DSL_STATUS_LOG, sizeof(*copy), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	spin_lock_irqsave(&d->log_lock, flags);
	memcpy(copy, d->log, sizeof(d->log));
	cnt = min_t(unsigned int, d->log_head, DSL_STATUS_LOG);
	start = d->log_head - cnt;
	spin_unlock_irqrestore(&d->log_lock, flags);

	seq_printf(s, "booted %d, oem %#x, total %u\n", d->booted, d->oem_data_addr,
		   d->status_count);
	for (i = 0; i < cnt; i++) {
		struct dsl_status_entry *e = &copy[(start + i) % DSL_STATUS_LOG];

		seq_printf(s, "%6u.%03u line %d code %#05x n=%2u:", e->ms / 1000, e->ms % 1000,
			   dsl_status_line(e->w[0]),
			   dsl_status_code(e->w[0]), e->nwords);
		for (j = 1; j < min_t(u32, e->nwords, ARRAY_SIZE(e->w)); j++)
			seq_printf(s, " %08x", e->w[j]);
		seq_putc(s, '\n');
	}
	kfree(copy);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(status);

static void show_ring(struct seq_file *s, const char *name, struct dsl_ring *r)
{
	static const char * const n[] = { "start", "limit", "end", "wrap", "read", "write" };
	int i;

	seq_printf(s, "%s:", name);
	if (!r->hdr) {
		seq_puts(s, " (not set up)\n");
		return;
	}
	for (i = 0; i < DSL_RING_WORDS; i++)
		seq_printf(s, " %s=%08x", n[i], dsl_ring_get(r, i));
	seq_printf(s, " avail=%u\n", dsl_ring_avail(r));
}

static int rings_show(struct seq_file *s, void *unused)
{
	struct bcm_dsl *d = s->private;

	show_ring(s, "status", &d->status_ring);
	show_ring(s, "cmd   ", &d->cmd_ring);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(rings);

void bcm_dsl_debugfs_init(struct bcm_dsl *d)
{
	d->dbg = debugfs_create_dir("bcm63138-dsl", NULL);
	debugfs_create_file("boot", 0200, d->dbg, d, &boot_fops);
	debugfs_create_file("start", 0200, d->dbg, d, &start_fops);
	debugfs_create_file("afepll", 0600, d->dbg, d, &afepll_fops);
	debugfs_create_file("line_driver", 0200, d->dbg, d, &ld_fops);
	debugfs_create_file("stop", 0200, d->dbg, d, &stop_fops);
	debugfs_create_file("cmd", 0200, d->dbg, d, &cmd_fops);
	debugfs_create_file("status", 0400, d->dbg, d, &status_fops);
	debugfs_create_file("rings", 0400, d->dbg, d, &rings_fops);
}
