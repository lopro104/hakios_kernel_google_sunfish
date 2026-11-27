/*
 * fastrpc.c's memory and SMMU calls on HakiOS: the DMA buffer is the kernel's (/dev/hakios-fastrpc, devices/sunfish
 * drivers/audio/hakios.adsp_sm7150.c), reached through ioctls at an offset; the "physical address" fastrpc.c keeps is a
 * made-up base (HAKIOS_FASTRPC_BASE) that offsets are taken from. The SMMU is the kernel's too.
 */
#ifndef HAKIOS_FASTRPC_PMEM_H
#define HAKIOS_FASTRPC_PMEM_H
#include <stdint.h>
#include <stddef.h>

#define HAKIOS_FASTRPC_BASE     0x1000000000ull

int pm_rd(uint64_t pa, void *p, size_t len);
int pm_wr(uint64_t pa, const void *p, size_t len);
uint64_t pm_alloc(size_t len, size_t align);
#endif
