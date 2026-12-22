# SPDX-License-Identifier: Apache-2.0
"""Direct-compile host tests for src/services/wallpaper.c."""
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.dont_write_bytecode = True

STUB_HEADERS = {
    "rtthread.h": """#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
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
#define RT_NAME_MAX 8
#define RT_WAITING_FOREVER (-1)
#define RT_NULL NULL
#define RT_TRUE 1
#define RT_FALSE 0
#define ALIGN(n)
#define RT_ALIGN(size, align) (((size) + (align) - 1u) & ~((size_t)(align) - 1u))
typedef int rt_base_t;
typedef int rt_err_t;
typedef int rt_bool_t;
typedef int32_t rt_int32_t;
typedef int16_t rt_int16_t;
typedef uint32_t rt_tick_t;
typedef uint32_t rt_uint32_t;
typedef uint16_t rt_uint16_t;
typedef uint8_t rt_uint8_t;
typedef size_t rt_size_t;
struct rt_thread { char name[RT_NAME_MAX]; };
typedef struct rt_thread *rt_thread_t;
rt_tick_t rt_tick_get(void);
rt_tick_t rt_tick_from_millisecond(rt_int32_t ms);
rt_base_t rt_hw_interrupt_disable(void);
void rt_hw_interrupt_enable(rt_base_t level);
int rt_kprintf(const char *fmt, ...);
""",
    "lvgl.h": """#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define LV_IMAGE_HEADER_MAGIC 0x19u
#define LV_COLOR_FORMAT_L8 0x06u
#define LV_OPA_COVER 255u
#define LV_OBJ_FLAG_SCROLLABLE (1u << 0)
#define LV_OBJ_FLAG_CLICKABLE (1u << 1)
#define LV_IMAGE_ALIGN_CONTAIN 1u
#define LV_EVENT_DELETE 1u
typedef struct { uint32_t magic, cf, w, h, stride; } lv_image_header_t;
typedef struct { lv_image_header_t header; const uint8_t *data; uint32_t data_size; } lv_image_dsc_t;
typedef struct { uint8_t *data; uint32_t data_size; } lv_draw_buf_t;
typedef struct { uint8_t v; } lv_color_t;
typedef struct lv_display_s { int32_t w, h; } lv_display_t;
typedef struct lv_event_s { void *user_data; } lv_event_t;
typedef void (*lv_event_cb_t)(lv_event_t *e);
typedef struct lv_obj_s {
    struct lv_obj_s *parent;
    struct lv_obj_s *child;
    const lv_image_dsc_t *src;
    lv_event_cb_t delete_cb;
    void *delete_data;
} lv_obj_t;
lv_display_t *lv_display_get_default(void);
int32_t lv_display_get_horizontal_resolution(lv_display_t *disp);
int32_t lv_display_get_vertical_resolution(lv_display_t *disp);
lv_obj_t *lv_obj_create(lv_obj_t *parent);
void lv_obj_delete(lv_obj_t *obj);
void lv_obj_remove_style_all(lv_obj_t *obj);
void lv_obj_remove_flag(lv_obj_t *obj, uint32_t flag);
void lv_obj_set_pos(lv_obj_t *obj, int32_t x, int32_t y);
void lv_obj_set_size(lv_obj_t *obj, int32_t w, int32_t h);
void lv_obj_set_style_bg_color(lv_obj_t *obj, lv_color_t c, uint32_t sel);
void lv_obj_set_style_bg_opa(lv_obj_t *obj, uint32_t opa, uint32_t sel);
lv_color_t lv_color_white(void);
lv_obj_t *lv_image_create(lv_obj_t *parent);
void lv_image_set_src(lv_obj_t *obj, const void *src);
void lv_image_set_inner_align(lv_obj_t *obj, uint32_t align);
void lv_obj_center(lv_obj_t *obj);
void *lv_obj_add_event_cb(lv_obj_t *obj, lv_event_cb_t cb, uint32_t filter, void *user_data);
void *lv_event_get_user_data(lv_event_t *e);
void lv_draw_wait_for_finish(void);
""",
    "src/misc/cache/instance/lv_image_cache.h": """#pragma once
void lv_image_cache_drop(const void *src);
""",
    "src/misc/cache/instance/lv_image_header_cache.h": """#pragma once
void lv_image_header_cache_drop(const void *src);
""",
    "icons/ui_icons.h": """#pragma once
#include "lvgl.h"
extern const lv_image_dsc_t ui_icon_bookshelf;
""",
    "mem_section.h": """#pragma once
#define L2_RET_BSS_SECT_BEGIN(x)
#define L2_RET_BSS_SECT(x)
#define L2_RET_BSS_SECT_END
""",
    "epd_image.h": """#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
bool epd_image_epic_gray_transform(const uint8_t *src, unsigned src_stride,
                                   unsigned sx, unsigned sy, unsigned sw, unsigned sh,
                                   uint8_t *dst, unsigned dst_w, unsigned dst_h,
                                   unsigned dst_stride, size_t dst_cap,
                                   bool pack4, bool dither,
                                   bool (*cancel)(void *), void *ctx);
""",
    "platform/epd_app.h": """#pragma once
#include "lvgl.h"
#include "epd_memory.h"
bool epd_app_refresh_done(void);
void epd_app_clean_draw_buffer(lv_draw_buf_t *buffer);
""",
    "dfs_posix.h": """#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#ifndef O_RDONLY
#define O_RDONLY 0
#endif
#ifndef S_IFMT
#define S_IFMT 0170000
#define S_IFREG 0100000
#endif
#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif
struct host_stat {
    uint32_t st_mode;
    size_t st_size;
};
struct host_dirent {
    char d_name[256];
};
typedef struct host_dir HOST_DIR;
#define stat host_stat
#define dirent host_dirent
#define DIR HOST_DIR
#define open host_vfs_open
#define read host_vfs_read
#define close host_vfs_close
#define fstat host_vfs_fstat
#define unlink host_vfs_unlink
#define mkdir host_vfs_mkdir
#define opendir host_vfs_opendir
#define readdir host_vfs_readdir
#define closedir host_vfs_closedir
int host_vfs_open(const char *path, int flags, ...);
int host_vfs_read(int fd, void *buf, size_t count);
int host_vfs_close(int fd);
int host_vfs_fstat(int fd, struct host_stat *st);
int host_stat(const char *path, struct host_stat *st);
int host_vfs_unlink(const char *path);
int host_vfs_mkdir(const char *path, unsigned mode);
HOST_DIR *host_vfs_opendir(const char *path);
struct host_dirent *host_vfs_readdir(HOST_DIR *dir);
int host_vfs_closedir(HOST_DIR *dir);
""",
    "strings.h": """#pragma once
#include <ctype.h>
static inline int host_strcasecmp(const char *a, const char *b) {
    for (; *a && *b; ++a, ++b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
    }
    return (unsigned char)*a - (unsigned char)*b;
}
#define strcasecmp host_strcasecmp
""",
}


def main():
    spec = importlib.util.spec_from_file_location("compiler", ROOT / "tests/reader_prefetch/cache_run.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    cc, env = mod.compiler_environment(os.environ.get("CC"))

    with tempfile.TemporaryDirectory(prefix="wallpaper-host-") as tmp:
        build = Path(tmp)
        for rel, content in STUB_HEADERS.items():
            p = build / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_text(content, encoding="utf-8")

        exe = build / ("wallpaper_host.exe" if os.name == "nt" else "wallpaper_host")
        includes = [
            build,
            ROOT / "src/services",
            ROOT / "src/platform",
            ROOT / "src/ui/platform",
            ROOT / "modules/common/image",
        ]
        sources = [
            HERE / "host.c",
            ROOT / "src/services/wallpaper.c",
        ]
        if Path(cc).stem.lower() == "cl":
            cmd = [
                cc, "/nologo", "/std:c11", "/utf-8", "/W4", "/WX",
                "/wd4100", "/wd4142", "/wd4244", "/wd4267",
                "/Od", "/RTC1", "/D_CRT_SECURE_NO_WARNINGS",
                *(f"/I{p}" for p in includes), *map(str, sources), f"/Fe:{exe}",
            ]
        else:
            cmd = [
                cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-Wno-type-limits", "-Wno-format-truncation",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                "-fno-omit-frame-pointer",
                *(f"-I{p}" for p in includes), *map(str, sources), "-o", str(exe),
            ]
        subprocess.run(cmd, cwd=build, env=env, check=True, timeout=60)
        subprocess.run([str(exe)], cwd=build, env=env, check=True, timeout=15)


if __name__ == "__main__":
    main()
