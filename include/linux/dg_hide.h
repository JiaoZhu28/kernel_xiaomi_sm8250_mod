#ifndef _LINUX_DG_HIDE_H
#define _LINUX_DG_HIDE_H
#include <linux/types.h>
struct task_struct;
struct inode;
#define PR_DG_HIDE 0x44474831   /* 'DGH1' */
#define PR_DG_HIDE_APP 0x44474832 /* 'DGH2' */
#define PR_DG_HIDE_ALLOW 0x44474833 /* 'DGH3' 允许看见隐藏路径的 uid */
bool dg_su_hide_inode(struct inode *inode);
bool dg_hide_app_inode(struct inode *inode);
bool dg_hide_app_ino(unsigned long ino);
long dg_hide_app_ctl(int add, const char *path, int uid);
long dg_hide_allow_ctl(int add, int uid);
bool dg_is_hidden_task(struct task_struct *task);
int  dg_hide_current(void);
int  dg_unhide_current(void);
void dg_hide_forget(struct task_struct *task);
#endif
