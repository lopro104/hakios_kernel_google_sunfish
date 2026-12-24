/* What the LZFSE files take from the C library, in the kernel and on the build machine (its #includes point here). */
#ifndef LZFSE_PORT_H
#define LZFSE_PORT_H
#ifdef KERNEL
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <kern/assert.h>
#else
#include <assert.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#endif
#endif
