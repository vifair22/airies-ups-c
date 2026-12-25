/* Monitor event tests, run against real monitor threads with a scripted
 * UPS. The point of most of them is which loop reports power events: a
 * driver without read_transfer_reason (HID) gets no fast loop, and its
 * outages still have to reach the journal. */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>
#include <cmocka.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cutils/db.h>

#include "monitor/monitor.h"
#include "monitor/power_events.h"
#include "ups/ups_driver.h"

#define TEST_DB "/tmp/test_monitor.db"

static const char *SCHEMA =
    "CREATE TABLE events (id INTEGER PRIMARY KEY, timestamp TEXT, severity TEXT,"
    " category TEXT, title TEXT, message TEXT);"
    "CREATE TABLE ups_config (id INTEGER PRIMARY KEY, register_name TEXT,"
    " raw_value INTEGER, display_value TEXT, timestamp TEXT, source TEXT);"
    "CREATE TABLE xfer_history (id INTEGER PRIMARY KEY, timestamp TEXT,"
    " reason_code INTEGER, reason_str TEXT, status_bits INTEGER);"
    "CREATE TABLE ups_status_snapshot (id INTEGER PRIMARY KEY CHECK (id = 1),"
    " status INTEGER NOT NULL, bat_system_error INTEGER NOT NULL,"
    " general_error INTEGER NOT NULL, power_system_error INTEGER NOT NULL,"
    " bat_lifetime_status INTEGER NOT NULL, updated_at TEXT NOT NULL);";

/* --- Scripted UPS ---
 *
 * The status a poll sees. A sequence rather than a timer keeps the slow
 * loop tests independent of scheduling. */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_status;
static int      g_reads;
static int      g_read_fails;
static int      g_link_up;
static int      g_dynamic_fails;
static uint16_t g_test_result;

static void set_status(uint32_t st)
{
    pthread_mutex_lock(&g_mu);
    g_status = st;
    pthread_mutex_unlock(&g_mu);
}

static int reads(void)
{
    pthread_mutex_lock(&g_mu);
    int n = g_reads;
    pthread_mutex_unlock(&g_mu);
    return n;
}

int ups_read_status(ups_t *ups, ups_data_t *data)
{
    (void)ups;
    pthread_mutex_lock(&g_mu);
    data->status = g_status;
    data->transfer_reason = UPS_TRANSFER_REASON_UNKNOWN;
    data->bat_test_status = g_test_result;
    int rc = g_read_fails ? -1 : 0;
    g_reads++;
    pthread_mutex_unlock(&g_mu);
    return rc;
}

int ups_read_dynamic(ups_t *ups, ups_data_t *data)
{
    (void)ups;
    data->charge_pct  = 87.0;
    data->runtime_sec = 605;
    return g_dynamic_fails ? -1 : 0;
}

int ups_read_transfer_reason(ups_t *ups, uint16_t *out)
{
    (void)ups;
    *out = 1;
    return 0;
}

static int fake_xfer(void *t, uint16_t *out) { (void)t; *out = 1; return 0; }

int ups_is_connected(const ups_t *ups) { (void)ups; return g_link_up; }
const char *ups_driver_name(const ups_t *ups) { (void)ups; return "fake"; }
int ups_has_cap(const ups_t *ups, ups_cap_t cap) { (void)ups; (void)cap; return 0; }
const ups_config_reg_t *ups_get_config_regs(const ups_t *ups, size_t *count)
{
    static const ups_config_reg_t regs[] = {
        { .name = "delay",   .unit = "s", .scale = 1,  .category = UPS_REG_CATEGORY_CONFIG },
        { .name = "voltage", .unit = "V", .scale = 10, .category = UPS_REG_CATEGORY_CONFIG },
        { .name = "load",    .unit = "%", .scale = 1,  .category = UPS_REG_CATEGORY_MEASUREMENT },
        { .name = "broken",  .scale = 1,  .category = UPS_REG_CATEGORY_CONFIG },
    };
    (void)ups;
    *count = sizeof(regs) / sizeof(regs[0]);
    return regs;
}
int ups_config_read(ups_t *ups, const ups_config_reg_t *reg, uint32_t *raw,
                    char *str, size_t len)
{
    (void)ups; (void)str; (void)len;
    *raw = 1205;
    return strcmp(reg->name, "broken") == 0 ? -1 : 0;
}

/* --- Captured events --- */

#define MAX_EV 32
static struct { char title[48]; char msg[256]; char sev[16]; } g_ev[MAX_EV];
static int g_nev;

static void on_event(const char *severity, const char *category,
                     const char *title, const char *message, void *ud)
{
    (void)category; (void)ud;
    pthread_mutex_lock(&g_mu);
    if (g_nev < MAX_EV) {
        snprintf(g_ev[g_nev].title, sizeof(g_ev[0].title), "%s", title);
        snprintf(g_ev[g_nev].msg,   sizeof(g_ev[0].msg),   "%s", message);
        snprintf(g_ev[g_nev].sev,   sizeof(g_ev[0].sev),   "%s", severity);
        g_nev++;
    }
    pthread_mutex_unlock(&g_mu);
}

static int count_ev(const char *title)
{
    int n = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nev; i++)
        if (strcmp(g_ev[i].title, title) == 0) n++;
    pthread_mutex_unlock(&g_mu);
    return n;
}

static void nap_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Wait until two further reads complete: the second read starting proves
 * the first one's events have been emitted. */
static void settle(void)
{
    int target = reads() + 2;
    for (int i = 0; i < 1000 && reads() < target; i++) nap_ms(10);
    assert_true(reads() >= target);
}

static void wait_ev(const char *title, int n)
{
    for (int i = 0; i < 600 && count_ev(title) < n; i++) nap_ms(10);
    assert_int_equal(count_ev(title), n);
}

typedef struct { cutils_db_t *db; monitor_t *mon; ups_driver_t drv; ups_t ups; } ctx_t;

static int start(void **state, int with_fast)
{
    ctx_t *c = calloc(1, sizeof(*c));
    unlink(TEST_DB);
    if (!c || db_open(&c->db, TEST_DB) != 0 || db_exec_raw(c->db, SCHEMA) != 0)
        return -1;
    g_nev = 0; g_reads = 0; g_read_fails = 0; g_dynamic_fails = 0; g_test_result = 0; g_link_up = 1;
    g_status = UPS_ST_ONLINE;
    c->drv.name = "fake";
    c->drv.read_transfer_reason = with_fast ? fake_xfer : NULL;
    c->ups.driver = &c->drv;
    c->ups.has_inventory = with_fast;
    c->mon = monitor_create(&c->ups, c->db, 1);
    if (!c->mon) return -1;
    monitor_on_event(c->mon, on_event, NULL);
    *state = c;
    return monitor_start(c->mon);
}
static int setup_hid(void **state)    { return start(state, 0); }
static int setup_modbus(void **state) { return start(state, 1); }

static int teardown(void **state)
{
    ctx_t *c = *state;
    monitor_stop(c->mon);
    db_close(c->db);
    unlink(TEST_DB);
    free(c);
    return 0;
}

/* --- Slow loop only (HID) --- */

static void test_hid_outage_is_reported(void **state)
{
    ctx_t *c = *state;
    wait_ev("Monitor Started", 1);
    set_status(UPS_ST_ON_BATTERY);
    wait_ev("On Battery", 1);
    set_status(UPS_ST_ONLINE);
    wait_ev("Utility Restored", 1);
    settle();
    assert_int_equal(count_ev("On Battery"), 1);
    assert_int_equal(count_ev("Utility Restored"), 1);

    CUTILS_AUTO_DBRES db_result_t *r = NULL;
    assert_int_equal(db_execute(c->db,
        "SELECT severity, message FROM events WHERE title = 'On Battery'", NULL, &r), 0);
    assert_int_equal(r->nrows, 1);
    assert_string_equal(r->rows[0][0], "warning");
    assert_string_equal(r->rows[0][1],
        "UPS switched to battery (charge 87%, runtime 10m5s)");
}

/* Fault and overload come from the alert engine on the same poll. */
static void test_hid_no_duplicate_of_alert_engine(void **state)
{
    (void)state;
    wait_ev("Monitor Started", 1);
    set_status(UPS_ST_ONLINE | UPS_ST_FAULT | UPS_ST_OVERLOAD | UPS_ST_BYPASS);
    wait_ev("Bypass Entered", 1);
    settle();
    assert_int_equal(count_ev("Fault Detected"), 0);
    assert_int_equal(count_ev("Overload"), 0);
}

static void test_link_loss_and_recovery(void **state)
{
    ctx_t *c = *state;
    wait_ev("Monitor Started", 1);
    assert_true(monitor_is_connected(c->mon));
    pthread_mutex_lock(&g_mu);
    g_read_fails = 1; g_link_up = 0;
    pthread_mutex_unlock(&g_mu);
    wait_ev("UPS Disconnected", 1);
    assert_false(monitor_is_connected(c->mon));
    pthread_mutex_lock(&g_mu);
    g_read_fails = 0; g_link_up = 1;
    pthread_mutex_unlock(&g_mu);
    wait_ev("UPS Reconnected", 1);
}

/* First poll records a baseline for readable config registers only. */
static void test_config_baseline_recorded(void **state)
{
    ctx_t *c = *state;
    wait_ev("Monitor Started", 1);
    settle();
    settle();
    CUTILS_AUTO_DBRES db_result_t *r = NULL;
    assert_int_equal(db_execute(c->db,
        "SELECT register_name, display_value, source FROM ups_config ORDER BY id",
        NULL, &r), 0);
    assert_int_equal(r->nrows, 2);
    assert_string_equal(r->rows[0][1], "1205 s");
    assert_string_equal(r->rows[1][1], "120.5 V");
    assert_string_equal(r->rows[1][2], "baseline");
}

static void run_self_test(uint16_t result, const char *title)
{
    set_status(UPS_ST_ONLINE | UPS_ST_TEST);
    settle();
    pthread_mutex_lock(&g_mu);
    g_test_result = result;
    g_status = UPS_ST_ONLINE;
    pthread_mutex_unlock(&g_mu);
    wait_ev(title, 1);
}

static void test_self_test_outcomes(void **state)
{
    (void)state;
    wait_ev("Monitor Started", 1);
    run_self_test(1u << 2, "Self-Test Passed");
    run_self_test(1u << 3, "Self-Test Failed");
    run_self_test(0,       "Self-Test Ended");
}

/* --- Both loops (Modbus) --- */

static void test_modbus_outage_reported_once(void **state)
{
    (void)state;
    wait_ev("Monitor Started", 1);
    nap_ms(450);                     /* fast loop takes its baseline */
    set_status(UPS_ST_ON_BATTERY);
    wait_ev("On Battery", 1);
    nap_ms(1300);                    /* a slow poll passes over the same edge */
    assert_int_equal(count_ev("On Battery"), 1);
}

static void test_self_test_and_he_events(void **state)
{
    ctx_t *c = *state;
    wait_ev("Monitor Started", 1);
    nap_ms(450);
    set_status(UPS_ST_ON_BATTERY | UPS_ST_TEST);
    wait_ev("Self-Test Started", 1);
    set_status(UPS_ST_ONLINE | UPS_ST_HE_MODE);
    wait_ev("HE Mode Entered", 1);
    assert_int_equal(count_ev("On Battery"), 0);
    set_status(UPS_ST_ONLINE);
    wait_ev("HE Mode Exited", 1);

    ups_data_t d;
    ups_inventory_t inv;
    assert_int_equal(monitor_get_status(c->mon, &d), 0);
    assert_int_equal(monitor_get_inventory(c->mon, &inv), 0);
    assert_string_equal(monitor_driver_name(c->mon), "fake");
}

/* --- Edge rules --- */

static void test_battery_edge_rules(void **state)
{
    (void)state;
    const uint32_t on = UPS_ST_ONLINE, bat = UPS_ST_ON_BATTERY;
    assert_true (power_events_battery_edge(on, bat));
    assert_false(power_events_battery_edge(bat, bat));
    assert_false(power_events_battery_edge(on, bat | UPS_ST_TEST));
    /* Back-UPS scheduled self-test: discharging with AC still present */
    assert_false(power_events_battery_edge(on, on | bat));
    /* ...and mains failing while it runs */
    assert_true (power_events_battery_edge(on | bat, bat));
}

static void test_every_power_event(void **state)
{
    ctx_t *c = *state;
    wait_ev("Monitor Started", 1);
    const uint32_t all = UPS_ST_ON_BATTERY | UPS_ST_OUTPUT_OFF | UPS_ST_BYPASS |
                         UPS_ST_FAULT | UPS_ST_OVERLOAD;
    power_events_emit(c->mon, UPS_ST_ONLINE, all, UPS_TRANSFER_REASON_UNKNOWN, NULL);
    power_events_emit(c->mon, all, UPS_ST_ONLINE, UPS_TRANSFER_REASON_UNKNOWN, NULL);
    static const char *want[] = {
        "On Battery", "Utility Restored", "Output Off", "Output Restored",
        "Bypass Entered", "Bypass Exited", "Fault Detected", "Fault Cleared",
        "Overload", "Overload Cleared"
    };
    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
        assert_int_equal(count_ev(want[i]), 1);
}

int main(void)
{
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_battery_edge_rules),
        cmocka_unit_test_setup_teardown(test_hid_outage_is_reported, setup_hid, teardown),
        cmocka_unit_test_setup_teardown(test_hid_no_duplicate_of_alert_engine, setup_hid, teardown),
        cmocka_unit_test_setup_teardown(test_link_loss_and_recovery, setup_hid, teardown),
        cmocka_unit_test_setup_teardown(test_config_baseline_recorded, setup_hid, teardown),
        cmocka_unit_test_setup_teardown(test_self_test_outcomes, setup_hid, teardown),
        cmocka_unit_test_setup_teardown(test_every_power_event, setup_hid, teardown),
        cmocka_unit_test_setup_teardown(test_modbus_outage_reported_once, setup_modbus, teardown),
        cmocka_unit_test_setup_teardown(test_self_test_and_he_events, setup_modbus, teardown),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
