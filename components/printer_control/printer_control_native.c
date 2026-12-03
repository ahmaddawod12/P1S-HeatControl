#include "app_runtime.h"
#include "device_config.h"
#include "esp_timer.h"
#include "printer_control.h"
#include "printer_link.h"
#include "printer_monitor.h"
#include <string.h>
static void heat(app_status_t *out, void *c) {
  (void)c;
  app_runtime_get_status(out);
}
static bool permit_link_is_current(const void *ctx) {
  const printer_link_status_t *expected = ctx;
  printer_link_status_t current;
  printer_link_get_status(&current);
  const bool state_available = printer_monitor_state_available(expected);
  if (printer_monitor_state_available(&current) != state_available ||
      current.started_prints != expected->started_prints ||
      current.completed_prints != expected->completed_prints ||
      current.last_job_change_from_report != expected->last_job_change_from_report ||
      current.print_state_losses != expected->print_state_losses ||
      current.job_id_current != expected->job_id_current ||
      strcmp(current.job_id, expected->job_id))
    return false;
  if (state_available)
    return current.connection_epoch == expected->connection_epoch &&
           current.state == expected->state;
  return current.last_known_state == expected->last_known_state &&
         current.has_estimated_finish == expected->has_estimated_finish &&
         (!current.has_estimated_finish || current.estimated_finish_ms == expected->estimated_finish_ms);
}
static esp_err_t begin(printer_monitor_phase_t phase, uint64_t until, uint64_t deadline,
                       const printer_link_status_t *link, void *c) {
  (void)c;
  return app_runtime_monitor_begin_if_current(phase, until, deadline,
                                             permit_link_is_current, link);
}
static esp_err_t permit(printer_monitor_phase_t phase, uint64_t until,
                       const printer_link_status_t *link, void *c) {
  (void)c;
  if (printer_monitor_state_available(link))
    return app_runtime_monitor_permit_if_current(phase, until, permit_link_is_current, link);
  return app_runtime_monitor_renew_if_current(phase, until, permit_link_is_current, link);
}
static esp_err_t suspend_recovery(void *c) {
  (void)c;
  return app_runtime_monitor_suspend_recovery();
}
static esp_err_t end_monitor(bool disable, uint64_t deadline,
    const app_runtime_enable_guard_t *guard, uint32_t revision, void *c) {
  (void)c;
  return app_runtime_monitor_end_until(disable, deadline, guard, revision);
}
static printer_monitor_phase_t monitor_phase(void *c) {
  (void)c;
  return app_runtime_monitor_phase();
}
static esp_err_t configure(const printer_connection_config_t *v, void *c) {
  (void)c;
  return printer_link_configure(v);
}
static void tick(uint64_t at, void *c) {
  (void)c;
  printer_link_tick(at);
}
static void link_status(printer_link_status_t *out, void *c) {
  (void)c;
  printer_link_get_status(out);
}
static esp_err_t load(printer_connection_config_t *out, void *c) {
  (void)c;
  return device_config_load_printer(out);
}
static esp_err_t save(const printer_connection_config_t *v, void *c) {
  (void)c;
  return device_config_save_printer(v);
}
static esp_err_t clear(void *c) {
  (void)c;
  return device_config_clear_printer();
}
static bool gate_begin(service_operation_t op, void *c) {
  (void)c;
  return service_operation_begin(op);
}
static void gate_end(service_operation_t op, void *c) {
  (void)c;
  service_operation_end(op);
}
static uint64_t now(void *c) {
  (void)c;
  return (uint64_t)(esp_timer_get_time() / 1000);
}
esp_err_t printer_control_start(void) {
  static bool ready;
  if (ready)
    return ESP_OK;
  esp_err_t result = printer_link_start();
  if (result != ESP_OK)
    return result;
  const printer_control_ops_t ops = {.heat_snapshot = heat,
                                     .monitor_begin = begin,
                                     .monitor_permit = permit,
                                     .monitor_suspend_recovery = suspend_recovery,
                                     .monitor_end = end_monitor,
                                     .monitor_phase = monitor_phase,
                                     .link_configure = configure,
                                     .link_tick = tick,
                                     .link_status = link_status,
                                     .load_config = load,
                                     .save_config = save,
                                     .clear_config = clear,
                                     .gate_begin = gate_begin,
                                     .gate_end = gate_end,
                                     .now_ms = now};
  result = printer_control_start_with_ops(&ops);
  ready = result == ESP_OK;
  return result;
}
