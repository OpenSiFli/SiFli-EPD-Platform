#ifndef WEATHER_STORE_H
#define WEATHER_STORE_H
#include "weather.h"
#include "weather_retry.h"

typedef enum
{
    WEATHER_SHARED_NOT_FOUND = 0,
    WEATHER_SHARED_OK,
    WEATHER_SHARED_CLEARED,
    WEATHER_SHARED_INVALID
} weather_shared_status_t;

/* Called by the weather worker only, except for loading before its startup. */
bool weather_store_load(weather_config_t *config, weather_info_t *info);
bool weather_store_save(const weather_config_t *config, const weather_info_t *info);
bool weather_store_import(weather_config_t *config, weather_result_code_t *error);
weather_shared_status_t weather_store_shared_load(char *host, size_t host_cap,
                                                  char *key, size_t key_cap);
bool weather_store_shared_save(const char *host, const char *key);
bool weather_config_valid(const weather_config_t *config);
bool weather_store_retry_load(const weather_config_t *config, weather_retry_t *states, rt_tick_t *last_period);
bool weather_store_retry_save(const weather_config_t *config, const weather_retry_t *states, rt_tick_t last_period);
#endif
