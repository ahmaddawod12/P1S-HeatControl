#include "printer_control.h"
#include "device_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "printer_control_engine.h"
#include "printer_monitor.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
static struct {
  printer_control_ops_t ops;
  printer_connection_config_t config, pending;
  printer_control_status_t status;
  printer_monitor_status_t monitor;
  SemaphoreHandle_t lock;
  unsigned command;
  uint64_t config_deadline_ms;
  bool configured;
} s;
static atomic_bool started;
static bool lock(void) {
  return xSemaphoreTake(s.lock, pdMS_TO_TICKS(100)) == pdTRUE;
}
static void unlock(void) { xSemaphoreGive(s.lock); }
static void redacted_config(void) {
  s.status.configured = s.configured;
  s.status.enabled = s.configured && s.config.enabled;
  s.status.access_code_set = s.configured && s.config.access_code[0];
  strcpy(s.status.ipv4, s.config.ipv4);
  strcpy(s.status.serial, s.config.serial);
}
static const char *reason_for(const app_status_t *heat) {
  const printer_link_status_t *link = &s.status.link;
  if (!s.configured)
    return "configuration_required";
  if (!s.config.enabled)
    return "printer_disabled";
  if (s.status.applying)
    return "configuration_pending";
  if (s.monitor.phase != PRINTER_MONITOR_OFF)
    return "monitoring";
  if (!link->connected)
    return "disconnected";
  if (!printer_monitor_state_available(link))
    return "state_unknown";
  if (!heat->enabled || heat->state == HEAT_STATE_FAULT ||
      heat->fault != HEAT_FAULT_NONE)
    return "heating_off";
  return "ready";
}
/* Caller holds the lock. */
static void publish(const app_status_t *heat, uint64_t now) {
  s.status.monitor = s.monitor;
  s.status.wait_remaining_ms = printer_monitor_wait_remaining(&s.monitor, now);
  snprintf(s.status.reason, sizeof(s.status.reason), "%s", reason_for(heat));
  s.status.can_monitor = !strcmp(s.status.reason, "ready");
}
#ifndef PRINTER_CONTROL_MANUAL_POLL
static void link_worker(void *ctx) {
  (void)ctx;
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  while (true) {
    s.ops.link_tick(s.ops.now_ms(s.ops.ctx), s.ops.ctx);
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}
static void worker(void *ctx) {
  (void)ctx;
  while (true) {
    printer_control_poll();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}
#endif
esp_err_t printer_control_start_with_ops(const printer_control_ops_t *ops) {
  if (!ops || !ops->heat_snapshot || !ops->monitor_begin ||
      !ops->monitor_permit || !ops->monitor_suspend_recovery ||
      !ops->monitor_end || !ops->monitor_phase ||
      !ops->link_configure || !ops->link_tick || !ops->link_status ||
      !ops->load_config || !ops->save_config || !ops->clear_config ||
      !ops->gate_begin || !ops->gate_end || !ops->now_ms)
    return ESP_ERR_INVALID_ARG;
#ifndef PRINTER_CONTROL_MANUAL_POLL
  if (atomic_load(&started))
    return ESP_OK;
#endif
  if (!s.lock)
    s.lock = xSemaphoreCreateMutex();
  if (!s.lock)
    return ESP_ERR_NO_MEM;
  s.ops = *ops;
  memset(&s.status, 0, sizeof(s.status));
  memset(&s.config, 0, sizeof(s.config));
  printer_monitor_init(&s.monitor);
  s.command = 0;
  s.configured = ops->load_config(&s.config, ops->ctx) == ESP_OK;
  if (s.configured)
    (void)ops->link_configure(&s.config, ops->ctx);
  else
    memset(&s.config, 0, sizeof(s.config));
  redacted_config();
  const uint64_t now = ops->now_ms(ops->ctx);
  if (ops->monitor_phase(ops->ctx) != PRINTER_MONITOR_OFF) {
    /* A fresh link provides state only. Its first report could be from any job. */
    (void)ops->monitor_end(true, 0, NULL, 0, ops->ctx);
    printer_monitor_stop(&s.monitor, PRINTER_MONITOR_END_HEATING_OFF);
  }
  app_status_t heat;
  ops->heat_snapshot(&heat, ops->ctx);
  publish(&heat, now);
#ifndef PRINTER_CONTROL_MANUAL_POLL
  /* MQTT teardown can wait on the socket. Keep permit renewals independent. */
  TaskHandle_t link_task;
  if (xTaskCreate(link_worker, "printer_link", 6144, NULL, 3, &link_task) != pdPASS)
    return ESP_ERR_NO_MEM;
  if (xTaskCreate(worker, "printer_control", 6144, NULL, 3, NULL) != pdPASS) {
    vTaskDelete(link_task);
    return ESP_ERR_NO_MEM;
  }
  atomic_store(&started, true);
  xTaskNotifyGive(link_task);
#else
  atomic_store(&started, true);
#endif
  return ESP_OK;
}
esp_err_t printer_control_monitor_start_until(uint64_t deadline_ms) {
  if (!atomic_load(&started))
    return ESP_ERR_INVALID_STATE;
  /* Only admission is serialized: monitoring itself never owns the service
   * gate. OTA can check runtime activity without racing a new monitor start. */
  if (!s.ops.gate_begin(SERVICE_OPERATION_PRINTER_MONITOR, s.ops.ctx))
    return ESP_ERR_NOT_ALLOWED;
  if (!lock()) {
    s.ops.gate_end(SERVICE_OPERATION_PRINTER_MONITOR, s.ops.ctx);
    return ESP_ERR_TIMEOUT;
  }
  /* Establish the session baseline from reports already received at the press,
   * including those not yet consumed by the worker. */
  s.ops.link_status(&s.status.link, s.ops.ctx);
  app_status_t heat;
  s.ops.heat_snapshot(&heat, s.ops.ctx);
  const uint64_t now = s.ops.now_ms(s.ops.ctx);
  publish(&heat, now);
  const bool expired = deadline_ms && now >= deadline_ms;
  esp_err_t result = expired ? ESP_ERR_TIMEOUT : ESP_ERR_NOT_ALLOWED;
  const printer_monitor_status_t previous = s.monitor;
  if (!expired && s.status.can_monitor &&
      printer_monitor_start(&s.monitor, &s.status.link, now)) {
    result = s.ops.monitor_begin(s.monitor.phase, s.monitor.permit_until_ms,
                                 deadline_ms, &s.status.link, s.ops.ctx);
    if (result != ESP_OK) {
      s.monitor = previous;
      s.ops.link_status(&s.status.link, s.ops.ctx);
      s.ops.heat_snapshot(&heat, s.ops.ctx);
    }
  }
  publish(&heat, s.ops.now_ms(s.ops.ctx));
  unlock();
  s.ops.gate_end(SERVICE_OPERATION_PRINTER_MONITOR, s.ops.ctx);
  return result;
}
esp_err_t printer_control_monitor_start(void) {
  return printer_control_monitor_start_until(0);
}
esp_err_t printer_control_monitor_stop_until(uint64_t deadline_ms,
    const struct app_runtime_enable_guard *guard, uint32_t revision) {
  if (!atomic_load(&started))
    return ESP_ERR_INVALID_STATE;
  if (!lock())
    return ESP_ERR_TIMEOUT;
  if (deadline_ms && s.ops.now_ms(s.ops.ctx) >= deadline_ms) {
    unlock();
    return ESP_ERR_TIMEOUT;
  }
  esp_err_t result = ESP_OK;
  if (s.monitor.phase != PRINTER_MONITOR_OFF) {
    result = s.ops.monitor_end(false, deadline_ms, guard, revision, s.ops.ctx);
    if (result == ESP_OK)
      printer_monitor_stop(&s.monitor, PRINTER_MONITOR_END_STOPPED);
    else if (s.ops.monitor_phase(s.ops.ctx) == PRINTER_MONITOR_OFF)
      printer_monitor_stop(&s.monitor, PRINTER_MONITOR_END_HEATING_OFF);
  }
  app_status_t heat;
  s.ops.heat_snapshot(&heat, s.ops.ctx);
  publish(&heat, s.ops.now_ms(s.ops.ctx));
  unlock();
  return result;
}
esp_err_t printer_control_monitor_stop(void) {
  return printer_control_monitor_stop_until(0, NULL, 0);
}
static esp_err_t config_admit(const printer_config_request_t *request,
                              bool forget, uint64_t deadline_ms, uint32_t *save_id) {
  if (!atomic_load(&started))
    return ESP_ERR_INVALID_STATE;
  if (!forget && !request)
    return ESP_ERR_INVALID_ARG;
  if (!s.ops.gate_begin(SERVICE_OPERATION_PRINTER_CONFIG, s.ops.ctx))
    return ESP_ERR_NOT_ALLOWED;
  if (!lock()) {
    s.ops.gate_end(SERVICE_OPERATION_PRINTER_CONFIG, s.ops.ctx);
    return ESP_ERR_TIMEOUT;
  }
  printer_connection_config_t candidate = {0};
  esp_err_t result = ESP_OK;
  if (!forget && request->expected_revision != s.status.config_revision) {
    result = ESP_ERR_INVALID_VERSION;
  } else if (!forget) {
    candidate = request->value;
    if (!request->access_code_present && s.configured &&
        !strcmp(candidate.serial, s.config.serial))
      strcpy(candidate.access_code, s.config.access_code);
    if (!printer_config_valid(&candidate))
      result = ESP_ERR_INVALID_ARG;
  }
  if (s.command)
    result = ESP_ERR_NOT_ALLOWED;
  if (deadline_ms && s.ops.now_ms(s.ops.ctx) >= deadline_ms)
    result = ESP_ERR_TIMEOUT;
  if (result == ESP_OK) {
    s.pending = candidate;
    s.command = forget ? 2 : 1;
    s.config_deadline_ms = deadline_ms;
    s.status.applying = true;
    s.status.can_monitor = false;
    strcpy(s.status.config_result, "pending");
    if (++s.status.config_save_id == 0)
      ++s.status.config_save_id;
    if (save_id)
      *save_id = s.status.config_save_id;
  }
  unlock();
  if (result != ESP_OK)
    s.ops.gate_end(SERVICE_OPERATION_PRINTER_CONFIG, s.ops.ctx);
  return result;
}
esp_err_t
printer_control_request_config(const printer_config_request_t *request, uint32_t *save_id) {
  return printer_control_request_config_until(request, 0, save_id);
}
esp_err_t printer_control_request_config_until(const printer_config_request_t *request,
                                               uint64_t deadline_ms, uint32_t *save_id) {
  return config_admit(request, false, deadline_ms, save_id);
}
esp_err_t printer_control_forget_config(void) {
  return config_admit(NULL, true, 0, NULL);
}
/* On a storage error, make sure the saved record still represents the active
 * connection before allowing the next permit to save the session again. */
static bool stored_config_matches(void) {
  printer_connection_config_t saved;
  return s.ops.load_config(&saved, s.ops.ctx) == ESP_OK &&
         saved.enabled == s.config.enabled &&
         !strcmp(saved.ipv4, s.config.ipv4) &&
         !strcmp(saved.serial, s.config.serial) &&
         !strcmp(saved.access_code, s.config.access_code);
}
void printer_control_poll(void) {
  if (!atomic_load(&started))
    return;
  unsigned command = 0;
  uint64_t deadline_ms = 0;
  printer_connection_config_t pending = {0};
  esp_err_t result = ESP_OK;
  if (lock()) {
    command = s.command;
    s.command = 0;
    if (command) {
      pending = s.pending;
      memset(&s.pending, 0, sizeof(s.pending));
      deadline_ms = s.config_deadline_ms;
      /* Clear the saved session before changing the printer record. A reset
       * between the writes must not attach the old session to another printer. */
      result = deadline_ms && s.ops.now_ms(s.ops.ctx) >= deadline_ms
          ? ESP_ERR_TIMEOUT : s.ops.monitor_suspend_recovery(s.ops.ctx);
    }
    unlock();
  }
  if (command) {
    const bool recovery_suspended = result == ESP_OK;
    if (recovery_suspended) {
      if (deadline_ms && s.ops.now_ms(s.ops.ctx) >= deadline_ms)
        result = ESP_ERR_TIMEOUT;
      else
        result = command == 1 ? s.ops.save_config(&pending, s.ops.ctx)
                              : s.ops.clear_config(s.ops.ctx);
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    if (recovery_suspended && s.monitor.phase != PRINTER_MONITOR_OFF &&
        (result == ESP_OK || !stored_config_matches())) {
      (void)s.ops.monitor_end(true, 0, NULL, 0, s.ops.ctx);
      printer_monitor_stop(&s.monitor, PRINTER_MONITOR_END_SETTINGS);
    }
    /* Keep the working link until persistence has succeeded. */
    if (result == ESP_OK) {
      (void)s.ops.link_configure(&pending, s.ops.ctx);
      s.config = pending;
      s.configured = command == 1;
      ++s.status.config_revision;
      redacted_config();
    }
    s.status.applying = false;
    strcpy(s.status.config_result,
           result == ESP_OK ? "saved" : result == ESP_ERR_TIMEOUT ? "expired" : "save_failed");
    unlock();
    s.ops.gate_end(SERVICE_OPERATION_PRINTER_CONFIG, s.ops.ctx);
  }
#ifdef PRINTER_CONTROL_MANUAL_POLL
  s.ops.link_tick(s.ops.now_ms(s.ops.ctx), s.ops.ctx);
#endif
  printer_link_status_t link;
  if (!lock())
    return;
  /* Serialize this snapshot with start so an older poll cannot precede a newer
   * session baseline and then be applied to that session. */
  s.ops.link_status(&link, s.ops.ctx);
  const uint64_t now = s.ops.now_ms(s.ops.ctx);
  app_status_t heat;
  s.ops.heat_snapshot(&heat, s.ops.ctx);
  s.status.link = link;
  if (s.monitor.phase != PRINTER_MONITOR_OFF) {
    if (s.ops.monitor_phase(s.ops.ctx) == PRINTER_MONITOR_OFF) {
      /* Disable, a fault or maintenance turned heating off in the runtime. */
      printer_monitor_stop(&s.monitor, PRINTER_MONITOR_END_HEATING_OFF);
    } else {
      const uint64_t previous_permit = s.monitor.permit_until_ms;
      const uint64_t previous_recovery = s.monitor.recovery_until_ms;
      printer_monitor_step(&s.monitor, &link, now);
      if (s.monitor.phase == PRINTER_MONITOR_OFF) {
        (void)s.ops.monitor_end(
            printer_monitor_end_disables_heating(s.monitor.last_end), 0, NULL, 0, s.ops.ctx);
      } else {
        const esp_err_t permit_result = s.ops.monitor_permit(
            s.monitor.phase, s.monitor.permit_until_ms, &link, s.ops.ctx);
        if (permit_result == ESP_ERR_INVALID_STATE) {
          printer_monitor_stop(&s.monitor, PRINTER_MONITOR_END_HEATING_OFF);
        } else if (permit_result != ESP_OK) {
          /* Recovery can use the deadlines the runtime already authorized. */
          if (s.monitor.permit_until_ms > previous_permit)
            s.monitor.permit_until_ms = previous_permit;
          if (s.monitor.recovery_until_ms > previous_recovery)
            s.monitor.recovery_until_ms = previous_recovery;
        }
      }
    }
  }
  publish(&heat, now);
  unlock();
}
void printer_control_get_status(printer_control_status_t *out) {
  if (!out)
    return;
  memset(out, 0, sizeof(*out));
  if (!atomic_load(&started) || !lock()) {
    strcpy(out->reason, "unavailable");
    return;
  }
  *out = s.status;
  unlock();
}
