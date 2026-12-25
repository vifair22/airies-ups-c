#include "weather/weather_policy.h"
#include <cutils/error.h>
#include <cutils/mem.h>

/* NWS documents are parsed with cJSON directly; see weather.c. */
#define CUTILS_CJSON_ALLOW
#include <cJSON.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Forecast periods (hours) considered. */
#define FORECAST_PERIODS 3

/* Case-insensitive substring search (strcasestr is a GNU extension) */
static const char *ci_strstr(const char *haystack, const char *needle)
{
    for (; *haystack; haystack++) {
        const char *h = haystack, *n = needle;
        while (*h && *n && tolower((unsigned char)*h) == tolower((unsigned char)*n)) {
            h++; n++;
        }
        if (!*n) return haystack;
    }
    return NULL;
}

/* The number of matches is up to NWS, so a full buffer truncates rather
 * than advancing past the end. */
static void append_reason(char *buf, size_t sz, const char *prefix, const char *text)
{
    size_t len = strlen(buf);
    if (len + 1 >= sz) return;
    snprintf(buf + len, sz - len, "%s%s%s", len > 0 ? "; " : "", prefix, text);
}

weather_obs_t weather_eval_alerts(const cJSON *doc, const char *alert_types,
                                  char *reasons, size_t reasons_sz)
{
    const cJSON *features = cJSON_GetObjectItem(doc, "features");
    if (!cJSON_IsArray(features)) return WX_UNKNOWN;

    weather_obs_t obs = WX_CLEAR;
    const cJSON *f;
    cJSON_ArrayForEach(f, features) {
        const cJSON *props = cJSON_GetObjectItem(f, "properties");
        const cJSON *event = cJSON_GetObjectItem(props, "event");
        if (!cJSON_IsString(event)) continue;
        if (strstr(alert_types, event->valuestring)) {
            obs = WX_SEVERE;
            append_reason(reasons, reasons_sz, "", event->valuestring);
        }
    }
    return obs;
}

static int matches_keyword(const char *forecast, const char *keywords)
{
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", keywords);

    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        while (*tok == ' ') tok++;
        /* "hail, " leaves an empty token, which would match everything. */
        if (*tok && ci_strstr(forecast, tok)) return 1;
    }
    return 0;
}

weather_obs_t weather_eval_forecast(const cJSON *doc, const char *keywords,
                                    int wind_mph,
                                    char *reasons, size_t reasons_sz)
{
    const cJSON *props   = cJSON_GetObjectItem(doc, "properties");
    const cJSON *periods = cJSON_GetObjectItem(props, "periods");
    if (!cJSON_IsArray(periods) || cJSON_GetArraySize(periods) == 0)
        return WX_UNKNOWN;

    weather_obs_t obs = WX_CLEAR;
    int max_wind = 0;
    int n = 0;
    const cJSON *p;
    cJSON_ArrayForEach(p, periods) {
        if (n++ >= FORECAST_PERIODS) break;

        /* "15 mph" or "10 to 20 mph"; the upper bound is what matters. */
        const cJSON *wind = cJSON_GetObjectItem(p, "windSpeed");
        if (cJSON_IsString(wind)) {
            const char *to = strstr(wind->valuestring, " to ");
            int speed = atoi(to ? to + 4 : wind->valuestring);
            if (speed > max_wind) max_wind = speed;
        }

        const cJSON *text = cJSON_GetObjectItem(p, "shortForecast");
        if (cJSON_IsString(text) && matches_keyword(text->valuestring, keywords)) {
            obs = WX_SEVERE;
            append_reason(reasons, reasons_sz, "Forecast: ", text->valuestring);
        }
    }

    if (max_wind >= wind_mph) {
        char wind_s[32];
        snprintf(wind_s, sizeof(wind_s), "%dmph", max_wind);
        obs = WX_SEVERE;
        append_reason(reasons, reasons_sz, "Wind ", wind_s);
    }
    return obs;
}

weather_obs_t weather_combine(weather_obs_t a, weather_obs_t b)
{
    if (a == WX_SEVERE  || b == WX_SEVERE)  return WX_SEVERE;
    if (a == WX_UNKNOWN || b == WX_UNKNOWN) return WX_UNKNOWN;
    return WX_CLEAR;
}

weather_action_t weather_hold_step(weather_hold_t *h, int active,
                                   weather_obs_t obs, int64_t now,
                                   int64_t hold_sec)
{
    if (!active || obs == WX_SEVERE) {
        h->clearing = 0;
        return (!active && obs == WX_SEVERE) ? WX_ACT_APPLY : WX_ACT_NONE;
    }

    /* Unknown neither starts, resets nor completes the hold: the clock
     * keeps running, but only a definite clear can end it. */
    if (obs == WX_UNKNOWN) return WX_ACT_NONE;

    if (!h->clearing) {
        h->clearing    = 1;
        h->clear_since = now;
    }
    if (now - h->clear_since < hold_sec) return WX_ACT_NONE;

    h->clearing = 0;
    return WX_ACT_RESTORE;
}

int weather_state_save(cutils_db_t *db, const char *reg,
                       int has_saved, uint16_t saved_value)
{
    char val[8];
    snprintf(val, sizeof(val), "%u", saved_value);

    /* NULL terminates the parameter list, so an unread value needs its
     * own statement rather than a NULL parameter. */
    const char *with_value[] = { reg, val, NULL };
    const char *no_value[]   = { reg, NULL };
    return db_execute_non_query(db,
        has_saved
            ? "INSERT OR REPLACE INTO weather_state (id, control_register, saved_value) "
              "VALUES (1, ?, ?)"
            : "INSERT OR REPLACE INTO weather_state (id, control_register, saved_value) "
              "VALUES (1, ?, NULL)",
        has_saved ? with_value : no_value, NULL);
}

int weather_state_load(cutils_db_t *db, char *reg, size_t reg_sz,
                       int *has_saved, uint16_t *saved_value)
{
    CUTILS_AUTO_DBRES db_result_t *res = NULL;
    int rc = db_execute(db,
        "SELECT control_register, saved_value FROM weather_state WHERE id = 1",
        NULL, &res);
    if (rc != CUTILS_OK) return rc;
    if (!res || res->nrows == 0) return 0;

    const char *val = res->rows[0][1];
    snprintf(reg, reg_sz, "%s", res->rows[0][0]);
    *has_saved   = val && val[0];
    *saved_value = *has_saved ? (uint16_t)atoi(val) : 0;
    return 1;
}

int weather_state_clear(cutils_db_t *db)
{
    return db_execute_non_query(db, "DELETE FROM weather_state", NULL, NULL);
}
