#ifndef _LX_LINUX_PANIC_NOTIFIER_H
#define _LX_LINUX_PANIC_NOTIFIER_H
#include <linux/notifier.h>
struct atomic_notifier_head { int dummy; };
static struct atomic_notifier_head panic_notifier_list;
static inline int atomic_notifier_chain_register(struct atomic_notifier_head *nh, struct notifier_block *n) { (void)nh; (void)n; return 0; }
static inline int atomic_notifier_chain_unregister(struct atomic_notifier_head *nh, struct notifier_block *n) { (void)nh; (void)n; return 0; }
#endif
