/* SPDX-License-Identifier: Apache-2.0 */
#ifndef EPD_WEATHER_CONFIG_H
#define EPD_WEATHER_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <rtthread.h>
#include "storage.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WEATHER_SERVICE_CONFIG_PATH STORAGE_FLASH_ROOT "/config/weather-service.json"
#define WEATHER_CONFIG_HOST_MAX     128u
#define WEATHER_CONFIG_KEY_MAX      128u
#define WEATHER_CONFIG_ERR_MANAGED  (-EACCES)

typedef struct
{
    bool initialized;
    bool configured;
    bool managed;
    bool has_key;
    uint32_t revision;
    char api_host[WEATHER_CONFIG_HOST_MAX];
} weather_config_snapshot_t;

void weather_config_snapshot(weather_config_snapshot_t *out);
rt_err_t weather_config_save(const char *api_host, const char *api_key, bool keep_key);
rt_err_t weather_config_remove(void);
void weather_config_reset_cache(void);

#ifdef __cplusplus
}
#endif

#endif
