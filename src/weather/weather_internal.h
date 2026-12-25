#ifndef WEATHER_INTERNAL_H
#define WEATHER_INTERNAL_H

/* Private to the weather module and its tests. */

#include "weather/weather.h"
#include "weather/weather_policy.h"
#include <pthread.h>

struct weather {
    struct cJSON *(*fetch)(const char *url);  /* replaced in tests */
    cutils_db_t *db;
    monitor_t   *monitor;
    ups_t       *ups;
    pthread_t    thread;
    volatile int running;

    /* Config (loaded from DB) */
    int     enabled;
    double  latitude;
    double  longitude;
    char    alert_zones[256];
    char    alert_types[1024];
    int     wind_speed_mph;
    char    severe_keywords[256];
    int     poll_interval;
    int     clear_hold_min;         /* minutes clear before the override lifts */

    /* Generic parameter control */
    char     control_register[64];  /* config register name to control */
    uint16_t severe_raw_value;      /* value to write during severe weather */
    uint16_t normal_raw_value;      /* fallback restore value */

    /* Saved register state for restore */
    uint16_t saved_value;           /* register value before we wrote severe */
    int      has_saved;             /* true if we read and saved a value */

    /* State */
    int     severe;
    int     stale;                  /* last poll could not read NWS */
    int     holding;                /* clear, but override still held */
    int     overriding;             /* override applied and persisted */
    weather_hold_t hold;
    char    reasons[512];
    char    forecast_url[256];

    /* Simulation (injected via API, consumed by next poll cycle) */
    volatile int  sim_severe;       /* 1 = inject severe, -1 = force clear, 0 = normal */
    int           sim_active;       /* 1 = current severe state originated from simulation */
    char          sim_reasons[256];
};

/* Run one poll cycle. now is monotonic seconds. */
void weather_poll(weather_t *w, int64_t now);

#endif
