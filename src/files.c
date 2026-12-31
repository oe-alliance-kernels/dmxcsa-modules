// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Files by name, for every backend. Some images start through an initramfs
 * and switch_root to the system (the Amlogic SD card images): kernel threads
 * keep the root of the initramfs, which switch_root empties, so a name our
 * own threads look up there finds nothing. Names are looked up from the root
 * of init instead, the system once it runs, wherever the call comes from;
 * without an initramfs that is the root they always had.
 */
#include <linux/fs.h>
#include <linux/sched.h>
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 0, 0)
#include <linux/fs_struct.h>
#include <linux/pid_namespace.h>
#endif
/* task_lock() moved here in 4.11 */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 11, 0)
#include <linux/sched/task.h>
#endif
#include "dmxcsa.h"

struct file *dmx_open(const char *name, int flags)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(3, 0, 0)
	struct task_struct *init = init_pid_ns.child_reaper;
	struct path root = { .mnt = NULL };
	struct file *f;

	if (init) {
		task_lock(init);
		if (init->fs)
			get_fs_root(init->fs, &root);
		task_unlock(init);
	}
	if (!root.mnt)
		return filp_open(name, flags, 0);
#if defined(DMXCSA_OPEN_ROOT_PATH)
	f = file_open_root(&root, name, flags, 0);
#elif defined(DMXCSA_OPEN_ROOT_MODE)
	f = file_open_root(root.dentry, root.mnt, name, flags, 0);
#else
	f = file_open_root(root.dentry, root.mnt, name, flags);
#endif
	path_put(&root);
	return f;
#else
	return filp_open(name, flags, 0);
#endif
}
