#ifndef _LINUX_DG_HIDE_H
#define _LINUX_DG_HIDE_H
#include <linux/types.h>
struct task_struct;
struct inode;
#define PR_DG_HIDE 0x44474831   /* 'DGH1' */
bool dg_su_hide_inode(struct inode *inode);
bool dg_is_hidden_task(struct task_struct *task);
int  dg_hide_current(void);
int  dg_unhide_current(void);
void dg_hide_forget(struct task_struct *task);
#endif
