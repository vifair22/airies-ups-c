#include "monitor/power_events.h"

#include <stdio.h>

/* HID Back-UPS units report Discharging with ACPresent still set while
 * they run their own scheduled self-test, and do not flag the test. Mains
 * is only lost once AC is gone too, so both bits are needed to tell an
 * outage from a self-test. Modbus drivers never report the two together
 * in steady state. */
static int on_battery(uint32_t status)
{
    return (status & UPS_ST_ON_BATTERY) && !(status & UPS_ST_ONLINE);
}

/* A commanded self-test runs from battery for a few seconds and has its
 * own "Self-Test Started" event, so it must not warn. Edge case left
 * unhandled: if mains fails during a self-test and the UPS stays on
 * battery after UPS_ST_TEST clears, there is no new edge to warn on. */
int power_events_battery_edge(uint32_t prev, uint32_t status)
{
    return on_battery(status) && !on_battery(prev) && !(status & UPS_ST_TEST);
}

void power_events_emit(monitor_t *mon, uint32_t prev, uint32_t status,
                       uint16_t reason, const ups_data_t *dyn)
{
    uint32_t changed = (prev ^ status) & POWER_EVENT_BITS;
    uint32_t set     = changed & status;
    uint32_t cleared = changed & prev;

    if (power_events_battery_edge(prev, status)) {
        char msg[128];
        if (dyn)
            snprintf(msg, sizeof(msg),
                     "UPS switched to battery (charge %.0f%%, runtime %um%us)",
                     dyn->charge_pct, dyn->runtime_sec / 60,
                     dyn->runtime_sec % 60);
        else
            snprintf(msg, sizeof(msg), "UPS switched to battery");
        monitor_fire_event_with_reason(mon, "warning", "power",
                                       "On Battery", msg, reason);
    }
    if (on_battery(prev) && !on_battery(status))
        monitor_fire_event_with_reason(mon, "info", "power",
                                       "Utility Restored",
                                       "UPS returned to utility power", reason);

    if (set & UPS_ST_OUTPUT_OFF)
        monitor_fire_event_with_reason(mon, "error", "power", "Output Off",
                                       "UPS output has been turned off", reason);
    if (cleared & UPS_ST_OUTPUT_OFF)
        monitor_fire_event_with_reason(mon, "info", "power", "Output Restored",
                                       "UPS output has been restored", reason);

    /* Neutral wording: whether the bypass was commanded or fault-driven
     * is not in the status bits available here. */
    if (set & UPS_ST_BYPASS)
        monitor_fire_event_with_reason(mon, "warning", "mode", "Bypass Entered",
                                       "UPS transferred to bypass", reason);
    if (cleared & UPS_ST_BYPASS)
        monitor_fire_event_with_reason(mon, "info", "mode", "Bypass Exited",
                                       "UPS returned to normal operation from bypass",
                                       reason);

    if (set & (UPS_ST_FAULT | UPS_ST_FAULT_STATE))
        monitor_fire_event_with_reason(mon, "error", "fault", "Fault Detected",
                                       "UPS has entered a fault condition", reason);
    if (cleared & (UPS_ST_FAULT | UPS_ST_FAULT_STATE))
        monitor_fire_event_with_reason(mon, "info", "fault", "Fault Cleared",
                                       "UPS fault condition has been cleared", reason);

    if (set & UPS_ST_OVERLOAD)
        monitor_fire_event_with_reason(mon, "error", "fault", "Overload",
                                       "UPS output is overloaded", reason);
    if (cleared & UPS_ST_OVERLOAD)
        monitor_fire_event_with_reason(mon, "info", "fault", "Overload Cleared",
                                       "UPS overload condition has cleared", reason);
}
