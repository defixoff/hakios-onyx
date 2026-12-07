#ifndef _LX_LINUX_OF_GRAPH_H
#define _LX_LINUX_OF_GRAPH_H
#include <linux/of.h>
static inline struct device_node *of_graph_get_next_endpoint(const struct device_node *parent, struct device_node *prev) { (void)parent; (void)prev; return NULL; }
static inline struct device_node *of_graph_get_remote_port_parent(const struct device_node *node) { (void)node; return NULL; }
static inline struct device_node *of_graph_get_endpoint_by_regs(const struct device_node *parent, int port, int reg) { (void)parent; (void)port; (void)reg; return NULL; }
static inline struct device_node *of_graph_get_port_parent(struct device_node *node) { (void)node; return NULL; }
static inline struct device_node *of_graph_get_remote_endpoint(const struct device_node *node) { (void)node; return NULL; }
#endif
