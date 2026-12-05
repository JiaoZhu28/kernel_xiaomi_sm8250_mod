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
#include <linux/security.h>
#include <linux/bitops.h>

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

/* ---- 应用路径隐藏（/data/data/<pkg>、/data/app/.../<pkg>-*） ---- */

/*
 * 用 inode->i_state 的一个空闲位做 O(1) 命中判断，
 * SUSFS 用的是 BIT(24..27)，这里用 BIT(28)。
 */
#define DG_INODE_HIDE_APP	BIT(28)
#define DG_HIDE_APP_MAX		64

struct dg_hide_app_entry {
	unsigned long ino;
	struct super_block *sb;
	uid_t uid;		/* 目标应用自己的 uid，自己访问自己放行 */
};

static struct dg_hide_app_entry dg_hide_apps[DG_HIDE_APP_MAX];
static int dg_hide_app_cnt;
static DEFINE_SPINLOCK(dg_hide_app_lock);

#ifdef CONFIG_SECURITY_SELINUX
static u32 dg_ss_sid;
static bool dg_ss_sid_tried;
static bool dg_ss_sid_valid;
#endif

/* 系统/管理进程不隐藏：root、system_server（按 SELinux 域）、diagcore */
static bool dg_caller_trusted(void)
{
	u32 secid = 0;

	if (current_uid().val == 0)
		return true;
	if (!strcmp(current->comm, "diagcore"))
		return true;
#ifdef CONFIG_SECURITY_SELINUX
	if (READ_ONCE(dg_ss_sid_valid)) {
		security_cred_getsecid(current_cred(), &secid);
		if (secid == READ_ONCE(dg_ss_sid))
			return true;
	}
#endif
	return false;
}

/* ---- 可见 uid 白名单（桌面等需要读 APK 加载图标的进程） ---- */

#define DG_ALLOW_UID_MAX 8
static uid_t dg_allow_uids[DG_ALLOW_UID_MAX];
static int dg_allow_cnt;
static DEFINE_SPINLOCK(dg_allow_lock);

static bool dg_uid_allowed(uid_t uid)
{
	int i, n = READ_ONCE(dg_allow_cnt);

	if (!n)
		return false;
	for (i = 0; i < n; i++)
		if (READ_ONCE(dg_allow_uids[i]) == uid)
			return true;
	return false;
}

long dg_hide_allow_ctl(int add, int uid)
{
	int i;

	if (uid <= 0)
		return -EINVAL;
	spin_lock(&dg_allow_lock);
	if (add) {
		for (i = 0; i < dg_allow_cnt; i++)
			if (dg_allow_uids[i] == (uid_t) uid)
				break;
		if (i == dg_allow_cnt) {
			if (dg_allow_cnt >= DG_ALLOW_UID_MAX) {
				spin_unlock(&dg_allow_lock);
				return -ENOSPC;
			}
			dg_allow_uids[dg_allow_cnt++] = (uid_t) uid;
		}
	} else {
		for (i = 0; i < dg_allow_cnt; i++) {
			if (dg_allow_uids[i] == (uid_t) uid) {
				dg_allow_uids[i] = dg_allow_uids[dg_allow_cnt - 1];
				dg_allow_cnt--;
				break;
			}
		}
	}
	spin_unlock(&dg_allow_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(dg_hide_allow_ctl);

bool dg_hide_app_inode(struct inode *inode)
{
	uid_t uid;
	int i, n;

	if (!inode || !(inode->i_state & DG_INODE_HIDE_APP))
		return false;
	if (dg_caller_trusted())
		return false;
	if (dg_uid_allowed(current_uid().val))
		return false;	/* 桌面/系统等白名单 uid 可见 */

	uid = current_uid().val;
	n = READ_ONCE(dg_hide_app_cnt);
	smp_rmb();
	for (i = 0; i < n; i++) {
		if (dg_hide_apps[i].ino == inode->i_ino &&
		    dg_hide_apps[i].sb == inode->i_sb)
			return dg_hide_apps[i].uid != uid;
	}
	return true;	/* 标记在、表项被并发移除：按隐藏处理 */
}
EXPORT_SYMBOL_GPL(dg_hide_app_inode);

/* readdir 用：filldir 只拿得到 inode 号 */
bool dg_hide_app_ino(unsigned long ino)
{
	uid_t uid;
	int i, n;

	if (!ino || !READ_ONCE(dg_hide_app_cnt))
		return false;
	if (dg_uid_allowed(current_uid().val))
		return false;

	uid = current_uid().val;
	n = READ_ONCE(dg_hide_app_cnt);
	smp_rmb();
	for (i = 0; i < n; i++) {
		if (dg_hide_apps[i].ino != ino)
			continue;
		if (dg_hide_apps[i].uid == uid)
			return false;	/* 应用自己 */
		return !dg_caller_trusted();
	}
	return false;
}
EXPORT_SYMBOL_GPL(dg_hide_app_ino);

/* 某个 uid 是否在"隐藏应用"列表里（供 /proc 进程隐藏复用） */
static bool dg_hide_app_uid(uid_t uid)
{
	int i, n;

	if (!READ_ONCE(dg_hide_app_cnt))
		return false;
	n = READ_ONCE(dg_hide_app_cnt);
	smp_rmb();
	for (i = 0; i < n; i++)
		if (dg_hide_apps[i].uid == uid)
			return true;
	return false;
}

/*
 * prctl(PR_DG_HIDE_APP, add, path, uid, 0)
 * add=1 隐藏，add=0 取消；path 由调用者（diagcore）传内核态字符串。
 * 必须在可睡眠上下文调用（内部 kern_path）。
 */
long dg_hide_app_ctl(int add, const char *path, int uid)
{
	struct path p;
	struct inode *inode;
	int i, n;
	long ret = 0;

	if (!path || !*path)
		return -EINVAL;
	if (uid <= 0)
		return -EINVAL;	/* 不允许隐藏 root 自己的 uid */

#ifdef CONFIG_SECURITY_SELINUX
	if (!READ_ONCE(dg_ss_sid_tried)) {
		u32 sid = 0;

		if (!security_secctx_to_secid("u:r:system_server:s0",
					      sizeof("u:r:system_server:s0") - 1,
					      &sid) && sid)
			WRITE_ONCE(dg_ss_sid, sid);
		WRITE_ONCE(dg_ss_sid_valid, sid != 0);
		WRITE_ONCE(dg_ss_sid_tried, true);
	}
#endif

	if (kern_path(path, 0, &p))
		return -ENOENT;
	inode = d_backing_inode(p.dentry);
	if (!inode) {
		path_put(&p);
		return -ENOENT;
	}

	spin_lock(&dg_hide_app_lock);
	n = dg_hide_app_cnt;
	if (add) {
		for (i = 0; i < n; i++) {
			if (dg_hide_apps[i].ino == inode->i_ino &&
			    dg_hide_apps[i].sb == inode->i_sb) {
				dg_hide_apps[i].uid = (uid_t)uid;
				break;
			}
		}
		if (i == n) {
			if (n >= DG_HIDE_APP_MAX) {
				ret = -ENOSPC;
			} else {
				dg_hide_apps[n].ino = inode->i_ino;
				dg_hide_apps[n].sb = inode->i_sb;
				dg_hide_apps[n].uid = (uid_t)uid;
				inode->i_state |= DG_INODE_HIDE_APP;
				smp_wmb();
				WRITE_ONCE(dg_hide_app_cnt, n + 1);
			}
		}
	} else {
		for (i = 0; i < n; i++) {
			if (dg_hide_apps[i].ino == inode->i_ino &&
			    dg_hide_apps[i].sb == inode->i_sb) {
				dg_hide_apps[i] = dg_hide_apps[n - 1];
				WRITE_ONCE(dg_hide_app_cnt, n - 1);
				inode->i_state &= ~DG_INODE_HIDE_APP;
				break;
			}
		}
	}
	spin_unlock(&dg_hide_app_lock);

	path_put(&p);
	return ret;
}
EXPORT_SYMBOL_GPL(dg_hide_app_ctl);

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
    if (found)
        return true;

    /*
     * 按 uid 自动隐藏：被 PR_DG_HIDE_APP 标记的应用，它的所有进程
     * 也从 /proc 里隐藏。root / system_server / diagcore 等放行，
     * 避免影响 AMS 的进程统计。
     */
    if (dg_hide_app_uid(task_uid(task).val) && !dg_caller_trusted())
        return true;

    return false;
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
