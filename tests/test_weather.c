/* Weather override tests. NWS responses are canned, time is passed in, and
 * the UPS is one fake register, so whole storms run instantly. */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cutils/db.h>
#include <cutils/mem.h>

#define CUTILS_CJSON_ALLOW
#include <cJSON.h>

#include "weather/weather_internal.h"
#include "ups/ups.h"

#define TEST_DB "/tmp/test_weather.db"
#define NORMAL  1
#define SEVERE  16
#define MIN     60

/* Column order and defaults follow migrations 005 to 017. */
static const char *SCHEMA =
    "CREATE TABLE weather_config (id INTEGER PRIMARY KEY, enabled INTEGER,"
    " latitude REAL, longitude REAL, alert_zones TEXT, alert_types TEXT,"
    " wind_speed_mph INTEGER, severe_keywords TEXT, poll_interval INTEGER,"
    " control_register TEXT, severe_raw_value INTEGER, normal_raw_value INTEGER,"
    " clear_hold_min INTEGER NOT NULL DEFAULT 60);"
    "INSERT INTO weather_config VALUES (1, 1, 35.0, -97.0, 'OKC1', 'Wind Advisory,Tornado Warning',"
    " 40, 'Thunderstorms', 300, 'freq_tolerance', 16, 1, 60);"
    "CREATE TABLE weather_state (id INTEGER PRIMARY KEY CHECK (id = 1),"
    " control_register TEXT NOT NULL, saved_value INTEGER);";

/* --- Fakes: monitor, UPS, NWS --- */

static int  g_inhibit;
static char g_source[32];
static int  g_severe_ev, g_clear_ev;

int monitor_he_inhibit_active(monitor_t *m) { (void)m; return g_inhibit; }
const char *monitor_he_inhibit_source(monitor_t *m) { (void)m; return g_source; }
void monitor_he_inhibit_set(monitor_t *m, const char *src)
{ (void)m; g_inhibit = 1; snprintf(g_source, sizeof(g_source), "%s", src); }
void monitor_he_inhibit_clear(monitor_t *m) { (void)m; g_inhibit = 0; g_source[0] = '\0'; }
void monitor_fire_event(monitor_t *m, const char *sev, const char *cat,
                        const char *title, const char *msg)
{
    (void)m; (void)sev; (void)cat; (void)msg;
    if (strcmp(title, "Weather: Severe") == 0) g_severe_ev++;
    if (strcmp(title, "Weather: Clear") == 0)  g_clear_ev++;
}

static uint16_t g_reg;
static const ups_config_reg_t FREQ = { .name = "freq_tolerance", .writable = 1 };

const ups_config_reg_t *ups_find_config_reg(const ups_t *u, const char *name)
{ (void)u; return strcmp(name, "freq_tolerance") == 0 ? &FREQ : NULL; }
int ups_config_read(ups_t *u, const ups_config_reg_t *r, uint32_t *raw, char *s, size_t n)
{ (void)u; (void)r; (void)s; (void)n; *raw = g_reg; return 0; }
int ups_config_write(ups_t *u, const ups_config_reg_t *r, uint16_t v)
{ (void)u; (void)r; g_reg = v; return 0; }

#define NO_ALERTS  "{\"features\":[]}"
#define ADVISORY   "{\"features\":[{\"properties\":{\"event\":\"Wind Advisory\"," \
                   "\"headline\":\"h\",\"severity\":\"Moderate\",\"urgency\":\"Expected\"}}]}"
#define FAIR       "{\"properties\":{\"periods\":[{\"windSpeed\":\"5 to 10 mph\"," \
                   "\"shortForecast\":\"Sunny\",\"temperature\":70}]}}"
#define STORMS     "{\"properties\":{\"periods\":[{\"windSpeed\":\"5 mph\"," \
                   "\"shortForecast\":\"Chance Showers And thunderstorms\"}]}}"
#define ERROR_BODY "{\"title\":\"Unexpected Problem\",\"status\":500}"

static const char *g_alerts, *g_forecast;
static int g_points_ok;

static cJSON *fake_fetch(const char *url)
{
    if (strstr(url, "/points/"))
        return g_points_ok
            ? cJSON_Parse("{\"properties\":{\"forecastHourly\":\"http://x/hourly\"}}") : NULL;
    const char *body = strstr(url, "/alerts/") ? g_alerts : g_forecast;
    return body ? cJSON_Parse(body) : NULL;
}

typedef struct { cutils_db_t *db; weather_t *w; } ctx_t;

static void boot(ctx_t *c)
{
    g_inhibit = 0; g_source[0] = '\0';
    c->w = weather_create(c->db, NULL, NULL);
    assert_non_null(c->w);
    c->w->fetch = fake_fetch;
}

static void reboot(ctx_t *c) { free(c->w); boot(c); }

static int setup(void **state)
{
    ctx_t *c = calloc(1, sizeof(*c));
    unlink(TEST_DB);
    if (!c || db_open(&c->db, TEST_DB) != 0 || db_exec_raw(c->db, SCHEMA) != 0)
        return -1;
    g_reg = NORMAL; g_severe_ev = g_clear_ev = 0;
    g_alerts = NO_ALERTS; g_forecast = FAIR; g_points_ok = 1;
    *state = c;
    boot(c);
    return 0;
}

static int teardown(void **state)
{
    ctx_t *c = *state;
    free(c->w);
    db_close(c->db);
    unlink(TEST_DB);
    free(c);
    return 0;
}

/* --- Failed fetches --- */

static void test_failed_fetch_keeps_override(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    g_alerts = ADVISORY;
    weather_poll(w, 0);
    assert_int_equal(g_reg, SEVERE);

    static const char *bad[] = { NULL, ERROR_BODY };
    for (int i = 0; i < 2; i++) {
        g_alerts = bad[i];
        for (int t = 1; t < 100; t++) weather_poll(w, t * 5 * MIN);
        assert_int_equal(g_reg, SEVERE);
        assert_int_equal(g_clear_ev, 0);
        assert_true(w->stale);
        assert_true(w->severe);
        assert_string_equal(w->reasons, "Wind Advisory");
    }
}

static void test_failed_fetch_does_not_trigger(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    g_alerts = NULL; g_forecast = NULL;
    weather_poll(w, 0);
    assert_int_equal(g_reg, NORMAL);
    assert_true(w->stale);
}

static void test_severe_source_wins_over_failed_one(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    g_alerts = NULL; g_forecast = STORMS;
    weather_poll(w, 0);
    assert_int_equal(g_reg, SEVERE);
}

static void test_gridpoint_lookup_is_retried(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    g_points_ok = 0; g_forecast = STORMS;
    weather_poll(w, 0);
    assert_int_equal(g_reg, NORMAL);
    assert_true(w->stale);
    g_points_ok = 1;
    weather_poll(w, 5 * MIN);
    assert_int_equal(g_reg, SEVERE);
}

/* --- Hold --- */

static void test_short_gap_does_not_release(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    int m = 0;
    for (int cycle = 0; cycle < 4; cycle++) {
        g_forecast = STORMS;
        weather_poll(w, m * MIN); m += 5;
        g_forecast = FAIR;             /* 55 minutes, as the hourly window rolls */
        for (int i = 0; i < 11; i++) { weather_poll(w, m * MIN); m += 5; }
        assert_true(w->holding);
    }
    assert_int_equal(g_reg, SEVERE);
    assert_int_equal(g_severe_ev, 1);
    assert_int_equal(g_clear_ev, 0);
}

static void test_releases_after_hold(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    g_alerts = ADVISORY;
    weather_poll(w, 0);
    g_alerts = NO_ALERTS;
    weather_poll(w, 5 * MIN);
    weather_poll(w, 64 * MIN);
    assert_int_equal(g_reg, SEVERE);
    g_alerts = NULL;                   /* hold expires during an NWS failure */
    weather_poll(w, 70 * MIN);
    assert_int_equal(g_reg, SEVERE);
    g_alerts = NO_ALERTS;
    weather_poll(w, 75 * MIN);
    assert_int_equal(g_reg, NORMAL);
    assert_int_equal(g_clear_ev, 1);
    assert_false(w->holding);
}

static void test_zero_hold_releases_at_once(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    w->clear_hold_min = 0;
    g_alerts = ADVISORY;  weather_poll(w, 0);
    g_alerts = NO_ALERTS; weather_poll(w, 5 * MIN);
    assert_int_equal(g_reg, NORMAL);
}

/* --- Restart --- */

static void test_restart_during_hold_still_restores(void **state)
{
    ctx_t *c = *state;
    /* Restore "previous value", so the saved value has to survive too. */
    assert_int_equal(db_exec_raw(c->db,
        "UPDATE weather_config SET normal_raw_value = -1"), 0);
    reboot(c);
    g_reg = 4;
    g_alerts = ADVISORY;  weather_poll(c->w, 0);
    g_alerts = NO_ALERTS; weather_poll(c->w, 5 * MIN);

    reboot(c);
    assert_true(c->w->holding);
    weather_poll(c->w, 10 * MIN);
    assert_int_equal(g_reg, SEVERE);
    weather_poll(c->w, 70 * MIN);
    assert_int_equal(g_reg, 4);

    reboot(c);
    assert_int_equal(g_inhibit, 0);
}

static void test_restart_after_register_change_forgets(void **state)
{
    ctx_t *c = *state;
    g_alerts = ADVISORY; weather_poll(c->w, 0);
    assert_int_equal(db_exec_raw(c->db,
        "UPDATE weather_config SET control_register = 'sensitivity'"), 0);
    reboot(c);
    assert_int_equal(g_inhibit, 0);
}

static void test_external_release_drops_state(void **state)
{
    ctx_t *c = *state;
    g_alerts = ADVISORY; weather_poll(c->w, 0);
    monitor_he_inhibit_clear(NULL);    /* UPS went back to HE by itself */
    g_alerts = NO_ALERTS; weather_poll(c->w, 5 * MIN);
    reboot(c);
    assert_int_equal(g_inhibit, 0);
}

static void test_state_without_saved_value(void **state)
{
    ctx_t *c = *state;
    char reg[64]; int has = 1; uint16_t v = 9;
    assert_int_equal(weather_state_load(c->db, reg, sizeof(reg), &has, &v), 0);
    assert_int_equal(weather_state_save(c->db, "r", 0, 0), 0);
    assert_int_equal(weather_state_load(c->db, reg, sizeof(reg), &has, &v), 1);
    assert_int_equal(has, 0);
    assert_string_equal(reg, "r");
}

/* --- Simulation --- */

static void test_simulation_skips_hold(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    weather_simulate_severe(w, "drill");
    weather_poll(w, 0);
    assert_int_equal(g_reg, SEVERE);
    assert_true(w->sim_active);
    weather_poll(w, 5 * MIN);
    assert_int_equal(g_reg, NORMAL);

    g_alerts = ADVISORY; weather_poll(w, 10 * MIN);
    weather_simulate_clear(w);
    weather_poll(w, 15 * MIN);
    assert_int_equal(g_reg, NORMAL);
}

/* --- Parsing --- */

static void test_forecast_wind_and_keywords(void **state)
{
    (void)state;
    char r[64] = "";
    cJSON *d = cJSON_Parse("{\"properties\":{\"periods\":[{\"windSpeed\":\"20 to 45 mph\","
                           "\"shortForecast\":\"Sunny\"}]}}");
    assert_int_equal(weather_eval_forecast(d, "hail, ", 46, r, sizeof(r)), WX_CLEAR);
    assert_int_equal(weather_eval_forecast(d, "", 45, r, sizeof(r)), WX_SEVERE);
    assert_string_equal(r, "Wind 45mph");
    cJSON_Delete(d);
}

static void test_many_alerts_do_not_overflow(void **state)
{
    (void)state;
    cJSON *d = cJSON_CreateObject();
    cJSON *f = cJSON_AddArrayToObject(d, "features");
    for (int i = 0; i < 100; i++) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(cJSON_AddObjectToObject(a, "properties"),
                                "event", "Tornado Warning");
        cJSON_AddItemToArray(f, a);
    }
    struct { char r[64]; char guard[64]; } b;
    memset(&b, 'x', sizeof(b));
    b.r[0] = '\0';
    assert_int_equal(weather_eval_alerts(d, "Tornado Warning", b.r, sizeof(b.r)), WX_SEVERE);
    assert_int_equal(strlen(b.r), sizeof(b.r) - 1);
    for (size_t i = 0; i < sizeof(b.guard); i++) assert_int_equal(b.guard[i], 'x');
    cJSON_Delete(d);
}

/* --- JSON and lifecycle --- */

static void test_status_and_report_json(void **state)
{
    weather_t *w = ((ctx_t *)*state)->w;
    g_alerts = ADVISORY;  weather_poll(w, 0);
    g_alerts = NO_ALERTS; weather_poll(w, 5 * MIN);
    CUTILS_AUTOFREE char *s = weather_status_json(w);
    cJSON *j = cJSON_Parse(s);
    assert_true (cJSON_IsTrue(cJSON_GetObjectItem(j, "holding")));
    assert_false(cJSON_IsTrue(cJSON_GetObjectItem(j, "severe")));
    assert_false(cJSON_IsTrue(cJSON_GetObjectItem(j, "stale")));
    cJSON_Delete(j);

    g_alerts = ADVISORY;
    CUTILS_AUTOFREE char *rep = weather_report_json(w);
    j = cJSON_Parse(rep);
    assert_int_equal(cJSON_GetArraySize(cJSON_GetObjectItem(j, "alerts")), 1);
    assert_int_equal(cJSON_GetArraySize(cJSON_GetObjectItem(j, "forecast")), 1);
    cJSON_Delete(j);

    CUTILS_AUTOFREE char *off = weather_status_json(NULL);
    assert_non_null(strstr(off, "false"));
    CUTILS_AUTOFREE char *none = weather_report_json(NULL);
    assert_non_null(strstr(none, "not running"));
}

static void test_thread_start_stop_and_disabled(void **state)
{
    ctx_t *c = *state;
    assert_int_equal(weather_start(c->w), 0);
    weather_stop(c->w);
    c->w = NULL;
    assert_int_equal(db_exec_raw(c->db, "UPDATE weather_config SET enabled = 0"), 0);
    assert_null(weather_create(c->db, NULL, NULL));
}

int main(void)
{
#define T(f) cmocka_unit_test_setup_teardown(f, setup, teardown)
    const struct CMUnitTest tests[] = {
        T(test_failed_fetch_keeps_override), T(test_failed_fetch_does_not_trigger),
        T(test_severe_source_wins_over_failed_one), T(test_gridpoint_lookup_is_retried),
        T(test_short_gap_does_not_release), T(test_releases_after_hold),
        T(test_zero_hold_releases_at_once), T(test_restart_during_hold_still_restores),
        T(test_restart_after_register_change_forgets), T(test_external_release_drops_state),
        T(test_state_without_saved_value), T(test_simulation_skips_hold),
        T(test_forecast_wind_and_keywords), T(test_many_alerts_do_not_overflow),
        T(test_status_and_report_json), T(test_thread_start_stop_and_disabled),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
