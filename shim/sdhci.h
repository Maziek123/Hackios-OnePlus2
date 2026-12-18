/*
 * OnePlus 2 (MSM8994) eMMC 5.0 / SDHCI Bare-Metal Driver
 * JEDEC eMMC Standard / SD Host Controller Standard Specification
 */
#pragma once
#include <stdint.h>

extern int is_qemu;

void ramoops_putc(char c);
void ramoops_puts(const char *s);
void ramoops_hex(uint64_t v, int digits);

/* Probe SDHCI host controller 1 and read partition table */
int sdhci_probe(void);

/*
 * The boot menu's sector: the last one of "misc" (found by sdhci_probe; only when the partition is 1 MB, as this phone's).
 * Writing is refused unless the sector holds zeros or an earlier record of ours; it is read back. 0: good.
 */
uint32_t sdhci_saved_lba(void);			/* 0: not there */
int sdhci_saved_read(void *sector);
int sdhci_saved_write(const void *sector);
