#ifndef _LX_QCOM_RPROC_H
#define _LX_QCOM_RPROC_H
#include <linux/notifier.h>
struct qcom_ssr_notify_data { const char *name; bool crashed; };
static inline void *qcom_register_ssr_notifier(const char *name, struct notifier_block *nb) { (void)name; (void)nb; return NULL; }
static inline int qcom_unregister_ssr_notifier(void *cookie, struct notifier_block *nb) { (void)cookie; (void)nb; return 0; }
#endif
