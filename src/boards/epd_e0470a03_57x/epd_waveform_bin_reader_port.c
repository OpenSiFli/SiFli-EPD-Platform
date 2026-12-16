/*
 * SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <rtthread.h>
#include "mem_map.h"
#include "drv_flash.h"
#include "epd_memory.h"
#if defined(BSP_USING_PSRAM)
#include "bf0_hal.h"
#include "mem_section.h"
#endif

#ifdef EPD_WAVEFORM_USE_BIN

#include <stdint.h>
#include <stddef.h>

/*
 * These three functions are called by libepd_waveform_bin_reader_gcc.a.
 * They are declared as extern in epd_waveform_bin_reader.h:
 *   extern void *waveform_bin_reader_malloc(size_t size);
 *   extern void waveform_bin_reader_free(void *ptr);
 *   extern int waveform_bin_reader_read_data(uint32_t offset, uint8_t *buf, uint32_t size);
 *
 * Use a dedicated static PSRAM pool outside app_image_psram_memheap so foreground
 * app credit reservations (e.g. books reader/remote-font prefetch) can never deny
 * display-driver waveform table loads on lcd_task.
 */

#define EPD_WAVEFORM_POOL_BYTES (32u * 1024u)
#define EPD_WAVEFORM_BLOCK_MAGIC 0x5746424Cu /* "WFBL" */
#define EPD_WAVEFORM_ALIGN 16u

typedef struct wf_block {
    size_t size;
    struct wf_block *next;
    uint32_t used;
    uint32_t magic;
} wf_block_t;

#ifdef BSP_USING_PSRAM
L2_NON_RET_BSS_SECT_BEGIN(epd_waveform_pool)
L2_NON_RET_BSS_SECT(epd_waveform_pool, ALIGN(EPD_WAVEFORM_ALIGN) static uint8_t waveform_pool_buf[EPD_WAVEFORM_POOL_BYTES]);
L2_NON_RET_BSS_SECT_END
#else
ALIGN(EPD_WAVEFORM_ALIGN) static uint8_t waveform_pool_buf[EPD_WAVEFORM_POOL_BYTES];
#endif

static wf_block_t *waveform_pool_head = RT_NULL;

static void waveform_pool_init_locked(void)
{
    if (waveform_pool_head != RT_NULL)
        return;
    waveform_pool_head = (wf_block_t *)(void *)waveform_pool_buf;
    waveform_pool_head->size = EPD_WAVEFORM_POOL_BYTES - sizeof(wf_block_t);
    waveform_pool_head->next = RT_NULL;
    waveform_pool_head->used = 0u;
    waveform_pool_head->magic = EPD_WAVEFORM_BLOCK_MAGIC;
}

void *waveform_bin_reader_malloc(size_t size)
{
    if (size == 0u)
        return RT_NULL;
    if (size > EPD_WAVEFORM_POOL_BYTES - sizeof(wf_block_t))
        return epd_app_alloc(size, EPD_APP_PSRAM);

    size_t aligned = (size + (EPD_WAVEFORM_ALIGN - 1u)) & ~(size_t)(EPD_WAVEFORM_ALIGN - 1u);
    void *result = RT_NULL;

    rt_enter_critical();
    waveform_pool_init_locked();
    for (wf_block_t *blk = waveform_pool_head; blk != RT_NULL; blk = blk->next) {
        if (!blk->used && blk->size >= aligned) {
            if (blk->size >= aligned + sizeof(wf_block_t) + EPD_WAVEFORM_ALIGN) {
                wf_block_t *rem = (wf_block_t *)(void *)((uint8_t *)(blk + 1) + aligned);
                rem->size = blk->size - aligned - sizeof(wf_block_t);
                rem->next = blk->next;
                rem->used = 0u;
                rem->magic = EPD_WAVEFORM_BLOCK_MAGIC;
                blk->size = aligned;
                blk->next = rem;
            }
            blk->used = 1u;
            result = (void *)(blk + 1);
            break;
        }
    }
    rt_exit_critical();

    if (result != RT_NULL)
        return result;
    return epd_app_alloc(size, EPD_APP_PSRAM);
}

void waveform_bin_reader_free(void *ptr)
{
    if (ptr == RT_NULL)
        return;

    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t pool_start = (uintptr_t)waveform_pool_buf + sizeof(wf_block_t);
    uintptr_t pool_end = (uintptr_t)waveform_pool_buf + EPD_WAVEFORM_POOL_BYTES;
    if (addr < pool_start || addr >= pool_end) {
        epd_app_free(ptr);
        return;
    }

    rt_enter_critical();
    wf_block_t *blk = ((wf_block_t *)ptr) - 1;
    if (blk->magic == EPD_WAVEFORM_BLOCK_MAGIC && blk->used) {
        blk->used = 0u;
        for (wf_block_t *cur = waveform_pool_head; cur != RT_NULL; ) {
            if (!cur->used && cur->next != RT_NULL && !cur->next->used) {
                cur->size += sizeof(wf_block_t) + cur->next->size;
                cur->next = cur->next->next;
            } else {
                cur = cur->next;
            }
        }
    }
    rt_exit_critical();
}

int waveform_bin_reader_read_data(uint32_t offset, uint8_t *buf, uint32_t size)
{
    if (offset > CUSTOM_EPD_WAVE_TABLE_SIZE ||
        size > CUSTOM_EPD_WAVE_TABLE_SIZE - offset)
        return -RT_ERROR;
    return rt_flash_read(CUSTOM_EPD_WAVE_TABLE_START_ADDR + offset, buf, (int)size);
}

#endif /* EPD_WAVEFORM_USE_BIN */
