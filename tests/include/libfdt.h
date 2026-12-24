// SPDX-License-Identifier: GPL-2.0-only
#ifndef LIBFDT_H
#define LIBFDT_H
#include <stdint.h>
int fdt_path_offset(const void *, const char *);
int fdt_first_subnode(const void *, int);
int fdt_next_subnode(const void *, int);
int fdt_node_check_compatible(const void *, int, const char *);
int fdt_next_node(const void *, int, int *);
int fdt_node_offset_by_phandle(const void *, uint32_t);
int fdt_parent_offset(const void *, int);
#define fdt_for_each_subnode(node, fdt, parent) \
	for (node = fdt_first_subnode(fdt, parent); node >= 0; node = fdt_next_subnode(fdt, node))
#endif
