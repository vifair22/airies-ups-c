#ifndef WEATHER_POLICY_H
#define WEATHER_POLICY_H

#include <cutils/db.h>
#include <stddef.h>
#include <stdint.h>

struct cJSON;

/* --- Weather decision logic ---
 *
 * Everything about the weather override that is not network or UPS I/O:
 * reading NWS documents, deciding when to apply and lift the override,
 * and remembering it across restarts. */

/* WX_UNKNOWN means NWS could not be read. It is never evidence that the
 * weather is clear, so it must not lift an active override. */
typedef enum {
    WX_CLEAR = 0,
    WX_SEVERE,
    WX_UNKNOWN
} weather_obs_t;

/* Evaluate an NWS document. NULL or a document of the wrong shape (NWS
 * serves JSON error bodies) gives WX_UNKNOWN. Matches are appended to
 * reasons, which must already be NUL-terminated. */
weather_obs_t weather_eval_alerts(const struct cJSON *doc, const char *alert_types,
                                  char *reasons, size_t reasons_sz);
weather_obs_t weather_eval_forecast(const struct cJSON *doc, const char *keywords,
                                    int wind_mph,
                                    char *reasons, size_t reasons_sz);

/* Severe from either source wins; otherwise any unknown makes the result
 * unknown. */
weather_obs_t weather_combine(weather_obs_t a, weather_obs_t b);

typedef enum {
    WX_ACT_NONE = 0,
    WX_ACT_APPLY,
    WX_ACT_RESTORE
} weather_action_t;

typedef struct {
    int     clearing;     /* clear has been observed, hold is running */
    int64_t clear_since;  /* monotonic seconds of that first clear */
} weather_hold_t;

/* Advance the hold by one poll. active says whether the override is in
 * place; now is monotonic seconds. Restores only on a definite clear at
 * least hold_sec after the first one, with no severe result in between. */
weather_action_t weather_hold_step(weather_hold_t *h, int active,
                                   weather_obs_t obs, int64_t now,
                                   int64_t hold_sec);

/* Persisted override. load returns 1 when an override is recorded, 0 when
 * none is, negative on error. */
int weather_state_save(cutils_db_t *db, const char *reg,
                       int has_saved, uint16_t saved_value);
int weather_state_load(cutils_db_t *db, char *reg, size_t reg_sz,
                       int *has_saved, uint16_t *saved_value);
int weather_state_clear(cutils_db_t *db);

#endif
