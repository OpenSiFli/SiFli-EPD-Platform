/* SPDX-License-Identifier: Apache-2.0 */
#ifndef TEST_READING_FONT_VALIDATE_RTTHREAD_H
#define TEST_READING_FONT_VALIDATE_RTTHREAD_H

#include <stddef.h>
#include <stdint.h>

typedef int rt_err_t;
typedef uint8_t rt_uint8_t;
typedef uint16_t rt_uint16_t;
typedef uint32_t rt_uint32_t;
typedef uint32_t rt_tick_t;
typedef void *rt_thread_t;

#define RT_EOK 0
#define RT_ERROR 1
#define RT_ETIMEOUT 2
#define RT_EFULL 3
#define RT_EEMPTY 4
#define RT_ENOMEM 5
#define RT_ENOSYS 6
#define RT_EBUSY 7
#define RT_EIO 8
#define RT_EINTR 9
#define RT_EINVAL 10

#ifndef RT_TICK_PER_SECOND
#define RT_TICK_PER_SECOND 1000u
#endif

rt_tick_t rt_tick_get(void);
void rt_kprintf(const char *fmt, ...);

#endif
