/*
 * SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <rtthread.h>
#include <rthw.h>
#include <stdint.h>

#if !defined(EPD_MEMORY_HOST)

/* Dedicated boot-reserved DMA-friendly SRAM slab for AUDPRC TX/RX DMA rings
 * (haudprc->bufTxSize / bufRxSize = 640 B). Keeps audio_device_speaker_open()
 * immune to transient _heap fragmentation or credit pressure without modifying
 * SiFli-SDK drivers. */
#define EPD_AUDIO_DMA_POOL_SLOTS     4u
#define EPD_AUDIO_DMA_POOL_SLOT_SIZE 768u
#define EPD_AUDIO_DMA_POOL_BYTES     (EPD_AUDIO_DMA_POOL_SLOTS * EPD_AUDIO_DMA_POOL_SLOT_SIZE)

extern void *__real_malloc_dma_friendly_sram(rt_size_t n);
extern void __real_free_dma_friendly_sram(void *p);

static uint8_t *g_dma_pool_base = RT_NULL;
static uint32_t g_dma_pool_used = 0u;
static rt_bool_t g_dma_pool_inited = RT_FALSE;

static int epd_audio_dma_pool_init(void)
{
    if (!g_dma_pool_inited)
    {
        g_dma_pool_inited = RT_TRUE;
        g_dma_pool_base = (uint8_t *)__real_malloc_dma_friendly_sram(EPD_AUDIO_DMA_POOL_BYTES);
    }
    return RT_EOK;
}
INIT_COMPONENT_EXPORT(epd_audio_dma_pool_init);

void *__wrap_malloc_dma_friendly_sram(rt_size_t n)
{
    if (n == 0u)
    {
        return RT_NULL;
    }

    if (n <= EPD_AUDIO_DMA_POOL_SLOT_SIZE && g_dma_pool_base != RT_NULL)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        for (uint32_t i = 0u; i < EPD_AUDIO_DMA_POOL_SLOTS; ++i)
        {
            uint32_t mask = 1u << i;
            if ((g_dma_pool_used & mask) == 0u)
            {
                g_dma_pool_used |= mask;
                rt_hw_interrupt_enable(level);
                return g_dma_pool_base + (i * EPD_AUDIO_DMA_POOL_SLOT_SIZE);
            }
        }
        rt_hw_interrupt_enable(level);
    }

    return __real_malloc_dma_friendly_sram(n);
}

void *__wrap_calloc_dma_friendly_sram(rt_size_t count, rt_size_t size)
{
    if (count == 0u || size == 0u || count > ((rt_size_t)-1) / size)
    {
        return RT_NULL;
    }

    rt_size_t total = count * size;
    void *ptr = __wrap_malloc_dma_friendly_sram(total);
    if (ptr != RT_NULL)
    {
        rt_memset(ptr, 0, total);
    }
    return ptr;
}

void __wrap_free_dma_friendly_sram(void *p)
{
    if (p == RT_NULL)
    {
        return;
    }

    if (g_dma_pool_base != RT_NULL)
    {
        uintptr_t addr = (uintptr_t)p;
        uintptr_t base = (uintptr_t)g_dma_pool_base;
        if (addr >= base && addr < base + EPD_AUDIO_DMA_POOL_BYTES)
        {
            uintptr_t offset = addr - base;
            if ((offset % EPD_AUDIO_DMA_POOL_SLOT_SIZE) == 0u)
            {
                uint32_t idx = (uint32_t)(offset / EPD_AUDIO_DMA_POOL_SLOT_SIZE);
                rt_base_t level = rt_hw_interrupt_disable();
                g_dma_pool_used &= ~(1u << idx);
                rt_hw_interrupt_enable(level);
                return;
            }
        }
    }

    __real_free_dma_friendly_sram(p);
}

#endif /* !EPD_MEMORY_HOST */
