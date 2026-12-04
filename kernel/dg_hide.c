#include <linux/kernel.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/list.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/cred.h>
#include <linux/dg_hide.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/mutex.h>
#include <linux/jiffies.h>

/* ---- /system/bin/su 按 inode 隐藏 ---- */

#define DG_SU_HIDE_PATH		"/system/bin/su"
#define DG_SU_RETRY_UNRESOLVED	(5 * HZ)	/* 还没解析到（/system 未挂载等） */
#define DG_SU_RECHECK_RESOLVED	(60 * HZ)	/* 已解析，定期复查防 su 被替换 */

static struct super_block *dg_su_sb;
static unsigned long dg_su_ino;
static bool dg_su_resolved;
static unsigned long dg_su_next_check;
static DEFINE_MUTEX(dg_su_resolve_lock);

/*
 * 白名单判断。KernelSU 变体在编译前会把 ksu_ 改名成 dg_，所以两个
 * 名字都弱引用一下：哪个存在用哪个；都没编时只放行 root。
 */
extern bool __dg_is_allow_uid(uid_t uid) __weak;
extern bool __ksu_is_allow_uid(uid_t uid) __weak;

static bool dg_su_uid_ok(uid_t uid)
{
	if (uid == 0)
		return true;
	if (__dg_is_allow_uid)
		return __dg_is_allow_uid(uid);
	if (__ksu_is_allow_uid)
		return __ksu_is_allow_uid(uid);
	return false;
}

static void dg_su_resolve(void)
{
	struct path path;
	struct inode *inode;

	if (kern_path(DG_SU_HIDE_PATH, LOOKUP_FOLLOW, &path) == 0) {
		inode = d_backing_inode(path.dentry);
		if (inode) {
			WRITE_ONCE(dg_su_sb, inode->i_sb);
			WRITE_ONCE(dg_su_ino, inode->i_ino);
			WRITE_ONCE(dg_su_resolved, true);
		}
		path_put(&path);
	}
	WRITE_ONCE(dg_su_next_check, jiffies +
		   (READ_ONCE(dg_su_resolved) ? DG_SU_RECHECK_RESOLVED
					      : DG_SU_RETRY_UNRESOLVED));
}

/*
 * 判断 inode 是不是 /system/bin/su，且当前调用者不该看到它。
 *
 * 在路径解析之后调用：32/64 位进程、相对路径、.//.. 变形、O_PATH、
 * statx 最终都会落到同一个 inode，不再依赖对用户态路径字符串比较。
 * 调用点都在可睡眠的上下文（do_dentry_open / vfs_statx /
 * do_faccessat），首次解析会 kern_path() 一次，之后每分钟复查一次
 * 以应对 su 被替换。
 */
bool dg_su_hide_inode(struct inode *inode)
{
	if (!inode)
		return false;

	if (unlikely(!READ_ONCE(dg_su_resolved) ||
		     time_after(jiffies, READ_ONCE(dg_su_next_check)))) {
		mutex_lock(&dg_su_resolve_lock);
		if (!READ_ONCE(dg_su_resolved) ||
		    time_after(jiffies, READ_ONCE(dg_su_next_check)))
			dg_su_resolve();
		mutex_unlock(&dg_su_resolve_lock);
	}

	if (!READ_ONCE(dg_su_resolved))
		return false;
	if (inode->i_sb != READ_ONCE(dg_su_sb) ||
	    inode->i_ino != READ_ONCE(dg_su_ino))
		return false;

	return !dg_su_uid_ok(current_uid().val);
}
EXPORT_SYMBOL_GPL(dg_su_hide_inode);

struct dg_hide_node { struct pid *pid; struct list_head list; };
static LIST_HEAD(dg_hidden);
static DEFINE_SPINLOCK(dg_hidden_lock);

bool dg_is_hidden_task(struct task_struct *task)
{
    struct dg_hide_node *n;
    struct pid *pid = task_pid(task);
    bool found = false;

    if (!pid)
        return false;
    spin_lock(&dg_hidden_lock);
    list_for_each_entry(n, &dg_hidden, list) {
        if (n->pid == pid) { found = true; break; }
    }
    spin_unlock(&dg_hidden_lock);
    return found;
}
EXPORT_SYMBOL_GPL(dg_is_hidden_task);

int dg_hide_current(void)
{
    struct dg_hide_node *n;
    struct pid *pid = task_tgid(current);

    spin_lock(&dg_hidden_lock);
    list_for_each_entry(n, &dg_hidden, list)
        if (n->pid == pid) { spin_unlock(&dg_hidden_lock); return 0; }
    spin_unlock(&dg_hidden_lock);

    n = kmalloc(sizeof(*n), GFP_KERNEL);
    if (!n)
        return -ENOMEM;
    n->pid = get_pid(pid);
    spin_lock(&dg_hidden_lock);
    list_add(&n->list, &dg_hidden);
    spin_unlock(&dg_hidden_lock);
    return 0;
}

int dg_unhide_current(void)
{
    struct dg_hide_node *n, *tmp;
    struct pid *pid = task_tgid(current);

    spin_lock(&dg_hidden_lock);
    list_for_each_entry_safe(n, tmp, &dg_hidden, list) {
        if (n->pid == pid) {
            list_del(&n->list);
            spin_unlock(&dg_hidden_lock);
            put_pid(n->pid);
            kfree(n);
            return 0;
        }
    }
    spin_unlock(&dg_hidden_lock);
    return -ENOENT;
}

/*
 * 组长进程被回收（release_task）时摘掉隐藏表项：
 * 归还 dg_hide_current() 取的那份 struct pid 引用，pid 号才能被回收。
 * 否则每隐藏一次就永久占掉一个 pid 号，反复重启守护进程会慢慢耗尽。
 */
void dg_hide_forget(struct task_struct *task)
{
    struct dg_hide_node *n, *tmp;
    struct pid *pid = task_tgid(task);

    if (!pid)
        return;

    spin_lock(&dg_hidden_lock);
    list_for_each_entry_safe(n, tmp, &dg_hidden, list) {
        if (n->pid == pid) {
            list_del(&n->list);
            spin_unlock(&dg_hidden_lock);
            put_pid(n->pid);
            kfree(n);
            return;
        }
    }
    spin_unlock(&dg_hidden_lock);
}
EXPORT_SYMBOL_GPL(dg_hide_forget);
