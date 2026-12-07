#ifndef _LX_LINUX_OF_RESERVED_MEM_H
#define _LX_LINUX_OF_RESERVED_MEM_H
#include <linux/of.h>
struct reserved_mem {
	const char *name;
	phys_addr_t base;
	phys_addr_t size;
	void *priv;
};
int of_reserved_mem_region_to_resource(const struct device_node *np, unsigned int index, struct resource *res);
static inline struct reserved_mem *of_reserved_mem_lookup(struct device_node *np) { (void)np; return NULL; }
#endif
