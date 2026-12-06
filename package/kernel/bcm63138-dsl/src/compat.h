/* SPDX-License-Identifier: GPL-2.0-only */
/* Helpers missing on AVM's 4.1.38 kernel (first test stage). */
#ifndef DSL_COMPAT_H
#define DSL_COMPAT_H

#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 16, 0)
#define DEFINE_SHOW_ATTRIBUTE(__name)					\
static int __name ## _open(struct inode *inode, struct file *file)	\
{									\
	return single_open(file, __name ## _show, inode->i_private);	\
}									\
static const struct file_operations __name ## _fops = {			\
	.owner		= THIS_MODULE,					\
	.open		= __name ## _open,				\
	.read		= seq_read,					\
	.llseek		= seq_lseek,					\
	.release	= single_release,				\
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 6, 0)
static inline int kstrtobool_from_user(const char __user *s, size_t count, bool *res)
{
	unsigned int v;
	int ret = kstrtouint_from_user(s, count, 0, &v);

	if (!ret)
		*res = v != 0;
	return ret;
}
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 5, 0)
static inline char *memdup_user_nul(const void __user *src, size_t len)
{
	char *p = kmalloc(len + 1, GFP_KERNEL);

	if (!p)
		return ERR_PTR(-ENOMEM);
	if (copy_from_user(p, src, len)) {
		kfree(p);
		return ERR_PTR(-EFAULT);
	}
	p[len] = '\0';
	return p;
}
#endif

#endif
