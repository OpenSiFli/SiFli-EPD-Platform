/* SPDX-License-Identifier: Apache-2.0 */
#include "oobe_store.h"
#include "storage_file.h"
#include "system_reset_guard.h"
#include "ui/platform/app_recovery.h"
#include <dfs_posix.h>
#include <errno.h>
#include <stdint.h>

#define OOBE_STORE_PATH STORAGE_FLASH_ROOT "/system/oobe.bin"
#define OOBE_LEGACY_SETTINGS_PATH STORAGE_FLASH_ROOT "/system/settings.bin"
#define OOBE_LEGACY_LAYOUT_PATH STORAGE_FLASH_ROOT "/system/home_layout.bin"

#define OOBE_STORE_MAGIC 0x4F4F4245u /* "OOBE" */
#define OOBE_STORE_VERSION 1u

#define OOBE_SOURCE_USER 1u
#define OOBE_SOURCE_LEGACY_OTA 2u

typedef struct
{
    uint8_t completed;
    uint8_t source;
    uint8_t reserved[2];
} oobe_record_t;

_Static_assert(sizeof(oobe_record_t) == 4u, "oobe_record_t must be 4 bytes");

typedef struct
{
    bool initialized;
    bool completed;
} oobe_state_t;

static oobe_state_t s_oobe;

static bool file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool oobe_init(void)
{
    if (s_oobe.initialized) return true;
#if defined(EPD_SKIP_OOBE) && EPD_SKIP_OOBE
    s_oobe.completed = true;
    s_oobe.initialized = true;
    return true;
#endif
    if (system_reset_blocks_apps() || app_recovery_active())
    {
        s_oobe.completed = false;
        s_oobe.initialized = true;
        return true;
    }

    bool completed = false;
    storage_lock();
    if (!s_oobe.initialized &&
        storage_path_available(OOBE_STORE_PATH) &&
        storage_file_recover(OOBE_STORE_PATH))
    {
        struct stat st;
        errno = 0;
        if (stat(OOBE_STORE_PATH, &st) == 0)
        {
            oobe_record_t record;
            if (S_ISREG(st.st_mode) &&
                storage_record_load(OOBE_STORE_PATH, OOBE_STORE_MAGIC,
                                    OOBE_STORE_VERSION, &record, sizeof(record)) &&
                record.completed == 1u)
            {
                completed = true;
            }
        }
        else if (errno == ENOENT || errno == -ENOENT)
        {
            static const oobe_record_t pending = {0u, 0u, {0u, 0u}};
            static const oobe_record_t migrated = {1u, OOBE_SOURCE_LEGACY_OTA, {0u, 0u}};
            completed = file_exists(OOBE_LEGACY_SETTINGS_PATH) ||
                        file_exists(OOBE_LEGACY_LAYOUT_PATH);
            (void)storage_record_save(OOBE_STORE_PATH, OOBE_STORE_MAGIC,
                                      OOBE_STORE_VERSION,
                                      completed ? &migrated : &pending, sizeof(pending));
        }
    }
    if (!s_oobe.initialized)
    {
        s_oobe.completed = completed;
        s_oobe.initialized = true;
    }
    storage_unlock();
    return true;
}

bool oobe_blocks_apps(void)
{
    return s_oobe.initialized && !s_oobe.completed &&
           !system_reset_blocks_apps() && !app_recovery_active();
}

bool oobe_is_completed(void)
{
    return s_oobe.initialized && s_oobe.completed;
}

rt_err_t oobe_mark_complete(void)
{
    static const oobe_record_t record = {1u, OOBE_SOURCE_USER, {0u, 0u}};
    storage_lock();
    bool saved = storage_record_save(OOBE_STORE_PATH, OOBE_STORE_MAGIC,
                                     OOBE_STORE_VERSION, &record, sizeof(record));
    if (saved)
    {
        s_oobe.completed = true;
        s_oobe.initialized = true;
    }
    storage_unlock();
    return saved ? RT_EOK : -RT_EIO;
}
