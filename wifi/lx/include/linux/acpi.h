#ifndef _LX_LINUX_ACPI_H
#define _LX_LINUX_ACPI_H
#include <linux/types.h>
#include <linux/uuid.h>
typedef void *acpi_handle;
union acpi_object { int type; struct { int type; u64 value; } integer; struct { int type; u32 length; u8 *pointer; } buffer; struct { int type; u32 length; char *pointer; } string; struct { int type; u32 count; union acpi_object *elements; } package; };
#define ACPI_TYPE_INTEGER 1
#define ACPI_TYPE_STRING 2
#define ACPI_TYPE_BUFFER 3
#define ACPI_TYPE_PACKAGE 4
static inline acpi_handle ACPI_HANDLE(struct device *dev) { (void)dev; return NULL; }
static inline bool acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 funcs) { (void)handle; (void)guid; (void)rev; (void)funcs; return false; }
static inline union acpi_object *acpi_evaluate_dsm(acpi_handle handle, const guid_t *guid, u64 rev, u64 func, union acpi_object *argv4) { (void)handle; (void)guid; (void)rev; (void)func; (void)argv4; return NULL; }
#define ACPI_FREE(p) do { (void)(p); } while (0)
#endif
