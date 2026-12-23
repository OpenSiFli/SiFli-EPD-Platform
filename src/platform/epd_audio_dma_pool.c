/*
 * SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <rtthread.h>
#include <rthw.h>
#include <stdint.h>
#include <string.h>
#include <mem_section.h>
#include "epd_memory.h"
#include "epd_memory_manager.h"

#if !defined(EPD_MEMORY_HOST)

/* Dedicated boot-reserved DMA-friendly SRAM slab for AUDPRC TX/RX DMA rings
 * (haudprc->bufTxSize / bufRxSize = 640 B). Keeps audio_device_speaker_open()
 * immune to transient _heap fragmentation or credit pressure without modifying
 * SiFli-SDK drivers. */
#define EPD_AUDIO_DMA_POOL_SLOTS     4u
#define EPD_AUDIO_DMA_POOL_SLOT_SIZE 768u
#define EPD_AUDIO_DMA_POOL_BYTES     (EPD_AUDIO_DMA_POOL_SLOTS * EPD_AUDIO_DMA_POOL_SLOT_SIZE)

/* Dedicated PSRAM slabs for audio_server.c's CPU-only buffers:
 * - scratch buffers (tx_data_tmp, rx_data_tmp, rx_data_tmp2, mixed_4_channel, hfp_dev_input_buf)
 * - IPC command packets (audio_server_cmt_t)
 * - client structs (struct audio_client_base_t)
 * - software mixer ring (device->tx_mixed_pool via resample_malloc, 20-30 KiB)
 *   and client TX ring (handle->ring_pool, 16-32 KiB)
 * Every call site in upstream audio_server.c immediately RT_ASSERTs non-NULL,
 * and audiosvr runs as an uncredited SYSTEM thread that would otherwise hit
 * RT_ASSERT when internal SRAM or PSRAM reservation pressure occurs concurrently
 * with heavy foreground work (e.g. Books document_convert + TTS TLS). */
#define EPD_AUDIO_SRV_SCRATCH_SLOTS  6u
#define EPD_AUDIO_SRV_SCRATCH_SIZE   1536u
#define EPD_AUDIO_SRV_CMD_SLOTS      16u
#define EPD_AUDIO_SRV_CMD_SIZE       128u
#define EPD_AUDIO_SRV_CLIENT_SLOTS   4u
#define EPD_AUDIO_SRV_CLIENT_SIZE    512u
#define EPD_AUDIO_SRV_MIX_SLOTS      3u
#define EPD_AUDIO_SRV_MIX_SIZE       33792u

L2_RET_BSS_SECT_BEGIN(epd_audio_srv_pool)
static uint64_t g_srv_scratch_slab[EPD_AUDIO_SRV_SCRATCH_SLOTS][EPD_AUDIO_SRV_SCRATCH_SIZE / sizeof(uint64_t)]
    L2_RET_BSS_SECT(epd_audio_srv_pool);
static uint64_t g_srv_cmd_slab[EPD_AUDIO_SRV_CMD_SLOTS][EPD_AUDIO_SRV_CMD_SIZE / sizeof(uint64_t)]
    L2_RET_BSS_SECT(epd_audio_srv_pool);
L2_RET_BSS_SECT_END

/* Boot-reserved PSRAM pools for audio_server client structs and mixer/TX rings,
 * allocated once under SYSTEM in app_memory_init() before any app runs so
 * static PSRAM linker section size does not grow. */
static uint8_t *g_srv_client_base = RT_NULL;
static uint8_t *g_srv_mix_base = RT_NULL;
static rt_bool_t g_srv_psram_inited = RT_FALSE;

/* Keep occupancy masks in cold-zeroed SRAM .bss so reboot always resets them. */
static uint32_t g_srv_scratch_used = 0u;
static uint32_t g_srv_cmd_used = 0u;
static uint32_t g_srv_client_used = 0u;
static uint32_t g_srv_mix_used = 0u;

void epd_audio_srv_pool_init(void)
{
    if (g_srv_psram_inited)
    {
        return;
    }
    g_srv_psram_inited = RT_TRUE;
    epd_memory_owner_t prev = epd_memory_owner_enter_trusted(EPD_MEMORY_OWNER_SYSTEM);
    g_srv_client_base = (uint8_t *)epd_app_alloc(
        EPD_AUDIO_SRV_CLIENT_SLOTS * EPD_AUDIO_SRV_CLIENT_SIZE, EPD_APP_PSRAM);
    g_srv_mix_base = (uint8_t *)epd_app_alloc(
        EPD_AUDIO_SRV_MIX_SLOTS * EPD_AUDIO_SRV_MIX_SIZE, EPD_APP_PSRAM);
    if (prev != EPD_MEMORY_OWNER_INVALID)
    {
        epd_memory_owner_leave_trusted(prev);
    }
}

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

void *epd_audio_server_malloc(size_t size)
{
    if (size == 0u)
    {
        return RT_NULL;
    }

    if (size <= EPD_AUDIO_SRV_SCRATCH_SIZE)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        for (uint32_t i = 0u; i < EPD_AUDIO_SRV_SCRATCH_SLOTS; ++i)
        {
            uint32_t mask = 1u << i;
            if ((g_srv_scratch_used & mask) == 0u)
            {
                g_srv_scratch_used |= mask;
                rt_hw_interrupt_enable(level);
                return (void *)g_srv_scratch_slab[i];
            }
        }
        rt_hw_interrupt_enable(level);
    }

    return epd_app_alloc(size, EPD_APP_PSRAM);
}

void *epd_audio_server_mix_malloc(uint32_t size)
{
    if (size == 0u)
    {
        return RT_NULL;
    }

    if (size <= EPD_AUDIO_SRV_MIX_SIZE && g_srv_mix_base != RT_NULL)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        for (uint32_t i = 0u; i < EPD_AUDIO_SRV_MIX_SLOTS; ++i)
        {
            uint32_t mask = 1u << i;
            if ((g_srv_mix_used & mask) == 0u)
            {
                g_srv_mix_used |= mask;
                rt_hw_interrupt_enable(level);
                return (void *)(g_srv_mix_base + (i * EPD_AUDIO_SRV_MIX_SIZE));
            }
        }
        rt_hw_interrupt_enable(level);
    }

    return epd_app_alloc((size_t)size, EPD_APP_PSRAM);
}

void epd_audio_server_mix_free(void *ptr)
{
    if (ptr == RT_NULL)
    {
        return;
    }

    if (g_srv_mix_base != RT_NULL)
    {
        uintptr_t addr = (uintptr_t)ptr;
        uintptr_t mix_base = (uintptr_t)g_srv_mix_base;
        if (addr >= mix_base && addr < mix_base + (EPD_AUDIO_SRV_MIX_SLOTS * EPD_AUDIO_SRV_MIX_SIZE))
        {
            uintptr_t offset = addr - mix_base;
            if ((offset % EPD_AUDIO_SRV_MIX_SIZE) == 0u)
            {
                uint32_t idx = (uint32_t)(offset / EPD_AUDIO_SRV_MIX_SIZE);
                rt_base_t level = rt_hw_interrupt_disable();
                g_srv_mix_used &= ~(1u << idx);
                rt_hw_interrupt_enable(level);
                return;
            }
        }
    }

    epd_app_free(ptr);
}

void *epd_audio_server_calloc(size_t count, size_t size)
{
    if (count == 0u || size == 0u || count > ((size_t)-1) / size)
    {
        return RT_NULL;
    }

    size_t total = count * size;
    if (total <= EPD_AUDIO_SRV_CMD_SIZE)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        for (uint32_t i = 0u; i < EPD_AUDIO_SRV_CMD_SLOTS; ++i)
        {
            uint32_t mask = 1u << i;
            if ((g_srv_cmd_used & mask) == 0u)
            {
                g_srv_cmd_used |= mask;
                rt_hw_interrupt_enable(level);
                void *ptr = (void *)g_srv_cmd_slab[i];
                memset(ptr, 0, total);
                return ptr;
            }
        }
        rt_hw_interrupt_enable(level);
    }
    else if (total <= EPD_AUDIO_SRV_CLIENT_SIZE && g_srv_client_base != RT_NULL)
    {
        rt_base_t level = rt_hw_interrupt_disable();
        for (uint32_t i = 0u; i < EPD_AUDIO_SRV_CLIENT_SLOTS; ++i)
        {
            uint32_t mask = 1u << i;
            if ((g_srv_client_used & mask) == 0u)
            {
                g_srv_client_used |= mask;
                rt_hw_interrupt_enable(level);
                void *ptr = (void *)(g_srv_client_base + (i * EPD_AUDIO_SRV_CLIENT_SIZE));
                memset(ptr, 0, total);
                return ptr;
            }
        }
        rt_hw_interrupt_enable(level);
    }
    else if (total <= EPD_AUDIO_SRV_MIX_SIZE && g_srv_mix_base != RT_NULL)
    {
        void *ptr = epd_audio_server_mix_malloc((uint32_t)total);
        if (ptr != RT_NULL)
        {
            memset(ptr, 0, total);
        }
        return ptr;
    }

    void *ptr = epd_app_alloc(total, EPD_APP_PSRAM);
    if (ptr != RT_NULL)
    {
        memset(ptr, 0, total);
    }
    return ptr;
}

void epd_audio_server_free(void *ptr)
{
    if (ptr == RT_NULL)
    {
        return;
    }

    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t cmd_base = (uintptr_t)g_srv_cmd_slab;
    if (addr >= cmd_base && addr < cmd_base + sizeof(g_srv_cmd_slab))
    {
        uintptr_t offset = addr - cmd_base;
        if ((offset % EPD_AUDIO_SRV_CMD_SIZE) == 0u)
        {
            uint32_t idx = (uint32_t)(offset / EPD_AUDIO_SRV_CMD_SIZE);
            rt_base_t level = rt_hw_interrupt_disable();
            g_srv_cmd_used &= ~(1u << idx);
            rt_hw_interrupt_enable(level);
            return;
        }
    }

    if (g_srv_client_base != RT_NULL)
    {
        uintptr_t cli_base = (uintptr_t)g_srv_client_base;
        if (addr >= cli_base && addr < cli_base + (EPD_AUDIO_SRV_CLIENT_SLOTS * EPD_AUDIO_SRV_CLIENT_SIZE))
        {
            uintptr_t offset = addr - cli_base;
            if ((offset % EPD_AUDIO_SRV_CLIENT_SIZE) == 0u)
            {
                uint32_t idx = (uint32_t)(offset / EPD_AUDIO_SRV_CLIENT_SIZE);
                rt_base_t level = rt_hw_interrupt_disable();
                g_srv_client_used &= ~(1u << idx);
                rt_hw_interrupt_enable(level);
                return;
            }
        }
    }

    uintptr_t scr_base = (uintptr_t)g_srv_scratch_slab;
    if (addr >= scr_base && addr < scr_base + sizeof(g_srv_scratch_slab))
    {
        uintptr_t offset = addr - scr_base;
        if ((offset % EPD_AUDIO_SRV_SCRATCH_SIZE) == 0u)
        {
            uint32_t idx = (uint32_t)(offset / EPD_AUDIO_SRV_SCRATCH_SIZE);
            rt_base_t level = rt_hw_interrupt_disable();
            g_srv_scratch_used &= ~(1u << idx);
            rt_hw_interrupt_enable(level);
            return;
        }
    }

    if (g_srv_mix_base != RT_NULL)
    {
        uintptr_t mix_base = (uintptr_t)g_srv_mix_base;
        if (addr >= mix_base && addr < mix_base + (EPD_AUDIO_SRV_MIX_SLOTS * EPD_AUDIO_SRV_MIX_SIZE))
        {
            epd_audio_server_mix_free(ptr);
            return;
        }
    }

    epd_app_free(ptr);
}

#endif /* !EPD_MEMORY_HOST */
