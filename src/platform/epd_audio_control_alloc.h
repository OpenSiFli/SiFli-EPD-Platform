#ifndef EPD_AUDIO_CONTROL_ALLOC_H
#define EPD_AUDIO_CONTROL_ALLOC_H

#include "epd_audio_alloc.h"
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef audio_mem_malloc
#undef audio_mem_calloc
#undef audio_mem_realloc
#undef audio_mem_free

/* Scoped to epd_audio_mp3ctrl.c and SDK audio_server.c. Both select rt_calloc
 * and rt_malloc again after including audio_mem.h. Their objects are CPU-owned
 * client, command, ring-buffer and scratch storage (hardware DMA rings use
 * malloc_dma_friendly_sram inside drv_audprc/drv_audcodec/drv_pdm). */
#ifdef EPD_AUDIO_CONTROLLER_ALLOC
#define rt_calloc epd_audio_calloc
#define rt_malloc epd_audio_malloc
#else
#include <stdint.h>
extern void *epd_audio_server_malloc(size_t size);
extern void *epd_audio_server_calloc(size_t count, size_t size);
extern void epd_audio_server_free(void *ptr);
extern void *epd_audio_server_mix_malloc(uint32_t size);
extern void epd_audio_server_mix_free(void *ptr);
#define rt_malloc epd_audio_server_malloc
#define rt_calloc epd_audio_server_calloc
#define rt_free epd_audio_server_free
#define resample_malloc epd_audio_server_mix_malloc
#define resample_free epd_audio_server_mix_free
#endif

#endif
