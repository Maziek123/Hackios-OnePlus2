#pragma once
#include <stdint.h>

/*
 * Boot the XNU payload found in the ramdisk (from /chosen/linux,initrd-start) with the boot-args in line (up to 607
 * characters; the kernel's buffer holds 608 bytes). Does not return on success; returns an error string on failure.
 */
const char *loader_boot(uintptr_t fdt_addr, const char *line);
