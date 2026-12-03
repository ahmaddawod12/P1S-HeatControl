#pragma once
/* Monitor P1S uses the printer's gcode_state to decide when heating is allowed. */
#include "printer_types.h"

#define PRINTER_MONITOR_WAIT_MS 3600000ULL    /* no print started → end */
#define PRINTER_MONITOR_RECOVERY_MS 300000ULL /* heat during unavailable state */
#define PRINTER_MONITOR_PERMIT_MS 5000ULL     /* runtime heat permit length */

void printer_monitor_init(printer_monitor_status_t *m);
bool printer_monitor_state_available(const printer_link_status_t *link);
/* False when already on, disconnected or the printer state is unknown. */
bool printer_monitor_start(printer_monitor_status_t *m,
                           const printer_link_status_t *link, uint64_t now_ms);
void printer_monitor_step(printer_monitor_status_t *m,
                          const printer_link_status_t *link, uint64_t now_ms);
void printer_monitor_stop(printer_monitor_status_t *m,
                          printer_monitor_end_t reason);
bool printer_monitor_heat_allowed(const printer_monitor_status_t *m);
bool printer_monitor_end_disables_heating(printer_monitor_end_t reason);
uint64_t printer_monitor_wait_remaining(const printer_monitor_status_t *m,
                                        uint64_t now_ms);
