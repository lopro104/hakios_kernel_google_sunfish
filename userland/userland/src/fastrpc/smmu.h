/* (the SMMU is set up by the kernel on HakiOS: nothing to say from here) */
#ifndef HAKIOS_FASTRPC_SMMU_H
#define HAKIOS_FASTRPC_SMMU_H
#include <stdint.h>
static inline void smmu_status(const char *what, uint32_t sid) { (void)what; (void)sid; }
#endif
