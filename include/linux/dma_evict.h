/* SPDX-License-Identifier: GPL-2.0 */
/*
 * dma_evict: evict a freed DMA buffer's lines from the CPU caches.  This
 * header is the only home of DMA_EVICT_ON_FREE.
 *
 * DMA_EVICT_ON_FREE is a bit mask of enabled gates: 1 = F1 gates, 2 = F2
 * gates; each architecture sets its own value below.
 *
 * Caller contract: [addr, addr + size) is the exact object range, owned
 * exclusively by the caller, in a writable cacheable kernel mapping (linear
 * or vmalloc; never read-only, unmapped or MMIO); the device's last access
 * to it is complete; and it is called before the free, put or recycle that
 * publishes the memory.  Both primitives write back dirty lines, so a shared
 * edge line costs time but loses no data.  @site is a compile-time constant
 * (the gate bit), so a gate folds away when its bit is off.
 */
#ifndef _LINUX_DMA_EVICT_H
#define _LINUX_DMA_EVICT_H

#include <linux/compiler.h>
#include <linux/kconfig.h>
#include <linux/types.h>

#define DMA_EVICT_F1	1
#define DMA_EVICT_F2	2

#if defined(CONFIG_UML)	/* first: UML on x86_64 also defines CONFIG_X86_64 */
#define DMA_EVICT_ON_FREE (IS_ENABLED(CONFIG_KUNIT) ? \
			   (DMA_EVICT_F1 | DMA_EVICT_F2) : 0)
#elif defined(CONFIG_ARM64)
#define DMA_EVICT_ON_FREE 0
#elif defined(CONFIG_X86_64)
#define DMA_EVICT_ON_FREE 0
#else
#define DMA_EVICT_ON_FREE 0
#endif

#if !defined(CONFIG_UML) && (defined(CONFIG_ARM64) || defined(CONFIG_X86_64))
#include <asm/cacheflush.h>
#endif

#if defined(CONFIG_UML) && IS_ENABLED(CONFIG_KUNIT)
/* The KUnit seam (net/core/page_pool.c): records (addr, site) in a ring. */
void page_pool_dma_evict_kunit_record(void *addr, unsigned int site);
void page_pool_dma_evict_kunit_reset(void);
unsigned int page_pool_dma_evict_kunit_find(void *addr, unsigned int *sites);
#endif

static __always_inline void dma_evict(void *addr, size_t size,
				      unsigned int site)
{
#if defined(CONFIG_UML)
#if IS_ENABLED(CONFIG_KUNIT)
	page_pool_dma_evict_kunit_record(addr, site);
#endif
#elif defined(CONFIG_ARM64)
	dcache_clean_inval_poc((unsigned long)addr,
			       (unsigned long)addr + size);
#elif defined(CONFIG_X86_64)
	clflush_cache_range(addr, size);
#endif
}

#endif /* _LINUX_DMA_EVICT_H */
