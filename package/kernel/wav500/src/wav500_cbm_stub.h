/* SPDX-License-Identifier: GPL-2.0-only */
/* This kernel has no CBM zero-copy API; the driver then uses skb RX. */
#ifndef WAV500_CBM_STUB_H
#define WAV500_CBM_STUB_H

#include <linux/types.h>

#define XRX500_CBM_ZC_SEG_SIZE		2048U
#define XRX500_CBM_ZC_RX_OFFSET		160U
#define XRX500_CBM_ZC_RX_MAX_LEN	1568U

static inline bool xrx500_cbm_zc_available(void) { return false; }
static inline void *xrx500_cbm_zc_seg_alloc(u32 *seg_pa_out, u16 *gen_out) { return NULL; }
static inline void xrx500_cbm_zc_seg_free(u32 seg_pa, u16 gen) {}
static inline bool xrx500_cbm_zc_seg_is_sw_owned(u32 seg_pa, u16 gen) { return false; }
static inline bool xrx500_cbm_zc_try_free_head(void *head) { return false; }
/* _dma_cache_inv is not exported to modules; CBM buffers never exist here. */
static inline void wav500_cbm_cache_inv(unsigned long start, unsigned long size) {}

#endif
