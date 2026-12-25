#ifndef MONITOR_POWER_EVENTS_H
#define MONITOR_POWER_EVENTS_H

#include "monitor/monitor.h"
#include "ups/ups.h"
#include <stdint.h>

/* --- Power-state transition events ---
 *
 * Shared by both monitor loops so the event wording and the suppression
 * rules cannot drift apart. The fast loop owns these events when the
 * driver can feed it. Drivers without read_transfer_reason (HID) never
 * get a fast loop, so the slow loop has to emit them instead. */

/* Events are derived from this subset of UPS_ST_* bits. */
#define POWER_EVENT_BITS (UPS_ST_ON_BATTERY | UPS_ST_OUTPUT_OFF | \
                          UPS_ST_BYPASS     | UPS_ST_FAULT      | \
                          UPS_ST_FAULT_STATE| UPS_ST_OVERLOAD)

/* True when prev -> status should raise the "On Battery" warning. Exposed
 * so the fast loop only pays for a dynamic-block read when it needs the
 * charge and runtime for the message. */
int power_events_battery_edge(uint32_t prev, uint32_t status);

/* Emit one event per power-state transition between prev and status.
 * dyn supplies charge/runtime for the "On Battery" text; pass NULL when
 * unavailable. reason is appended when known. */
void power_events_emit(monitor_t *mon, uint32_t prev, uint32_t status,
                       uint16_t reason, const ups_data_t *dyn);

#endif /* MONITOR_POWER_EVENTS_H */
