#pragma once
#include "pico_stub_common.hpp"
struct dma_hw_t { volatile uint32_t ints1; };
inline dma_hw_t g_stub_dma_hw{};
#define dma_hw (&g_stub_dma_hw)
enum dma_channel_transfer_size { DMA_SIZE_32 = 2 };
struct dma_channel_config { uint32_t ctrl; };
inline int dma_claim_unused_channel(bool) { static int c = 0; return c++; }
inline dma_channel_config dma_channel_get_default_config(int) { return {}; }
inline void channel_config_set_transfer_data_size(dma_channel_config*, dma_channel_transfer_size) {}
inline void channel_config_set_read_increment(dma_channel_config*, bool) {}
inline void channel_config_set_write_increment(dma_channel_config*, bool) {}
inline void channel_config_set_dreq(dma_channel_config*, uint32_t) {}
inline void channel_config_set_chain_to(dma_channel_config*, uint32_t) {}
inline void dma_channel_configure(int, const dma_channel_config*, volatile void*, const volatile void*, uint32_t, bool) {}
inline void dma_channel_set_write_addr(int, volatile void*, bool) {}
inline void dma_channel_set_irq1_enabled(int, bool) {}
inline void dma_channel_start(int) {}
