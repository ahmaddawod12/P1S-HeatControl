#include "printer_link.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "printer_report.h"
#include "printer_transport.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define CONNECT_TIMEOUT_MS 30000U
#define SUBSCRIBE_TIMEOUT_MS 15000U
#define STATUS_RETRY_INITIAL_MS 30000U
#define STATUS_RETRY_STEP_MS 15000U
#define STATUS_RETRY_MAX_MS 300000U

enum { EVENT_CONNECTED = 1, EVENT_SUBSCRIBED = 2 };
typedef struct {
  uint32_t epoch;
  unsigned type;
} link_event_t;
/* Reports from the MQTT task merge here without a queue. Print history
 * survives newer states, unreadable reports and reconnects; memory is bounded. */
typedef struct {
  uint32_t epoch;
  bool saw_known_state, has_estimated_finish, job_id_current;
  bool known_state_pending; /* retained across reconnects until consumed by the worker */
  printer_run_state_t state, last_known_state;
  uint64_t at, estimated_finish_ms;
  bool print_active;
  char job_id[PRINTER_JOB_ID_BYTES];
  uint64_t started_prints, completed_prints, print_state_losses, last_started_ms;
  uint64_t job_id_reports, last_job_change_from_report;
  uint64_t job_id_first_report, job_id_first_loss_count;
  printer_state_loss_t state_loss_history[PRINTER_JOB_LOSS_HISTORY];
  printer_run_state_t last_completed_state;
} mailbox_t;
static struct {
  printer_link_ops_t ops;
  printer_connection_config_t config, pending_config;
  printer_link_status_t status;
  QueueHandle_t events;
  SemaphoreHandle_t mailbox_lock;
  mailbox_t mailbox;
  uint32_t epoch, connections;
  uint64_t retry_at, attempt_deadline;
  uint64_t next_status_request, status_requested_at;
  unsigned backoff, status_retry_ms;
  bool configured, config_pending, attempting, connected, subscribed, status_requested;
  bool status_reconnect_pending, job_id_requested, network_restored;
} s;
static atomic_uint generation;
static atomic_bool suspended, resources;
uint32_t printer_link_generation(void) { return atomic_load(&generation); }
bool printer_link_cancelled(uint32_t epoch) {
  return atomic_load(&suspended) || epoch != printer_link_generation();
}
static bool invalidate_generation(uint32_t epoch) {
  unsigned expected = epoch;
  return atomic_compare_exchange_strong(&generation, &expected, epoch + 1);
}
void printer_link_invalidate(uint32_t epoch) {
  (void)invalidate_generation(epoch);
}
void printer_link_network_changed(bool restored) {
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  s.network_restored = restored;
  atomic_fetch_add(&generation, 1);
  xSemaphoreGive(s.mailbox_lock);
}
void printer_link_event_failure(uint32_t epoch, printer_link_failure_t failure) {
  if (printer_link_cancelled(epoch))
    return;
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  if (!atomic_load(&suspended) && invalidate_generation(epoch))
    s.status.failure = failure;
  xSemaphoreGive(s.mailbox_lock);
}
static void enqueue(uint32_t epoch, unsigned type) {
  if (printer_link_cancelled(epoch))
    return;
  link_event_t e = {.epoch = epoch, .type = type};
  if (xQueueSend(s.events, &e, 0) != pdTRUE)
    printer_link_invalidate(epoch);
}
void printer_link_event_connected(uint32_t epoch) {
  enqueue(epoch, EVENT_CONNECTED);
}
void printer_link_event_subscribed(uint32_t epoch) {
  enqueue(epoch, EVENT_SUBSCRIBED);
}
static bool report_stream_silent(const mailbox_t *m, uint64_t now) {
  return (m->state == PRINTER_RUN_PREPARING || m->state == PRINTER_RUN_RUNNING) &&
         now >= m->at && now - m->at >= PRINTER_REPORT_SILENCE_MS;
}
static bool job_identity_state(printer_run_state_t state) {
  return state == PRINTER_RUN_RUNNING || state == PRINTER_RUN_PAUSED;
}
static void record_state_loss(mailbox_t *m) {
  const size_t index = m->print_state_losses % PRINTER_JOB_LOSS_HISTORY;
  m->state_loss_history[index] = (printer_state_loss_t){
      .job_id_reports = m->job_id_reports,
      .estimated_finish_ms = m->has_estimated_finish ? m->estimated_finish_ms : UINT64_MAX,
  };
  ++m->print_state_losses;
}
static void lose_state(mailbox_t *m) {
  if (printer_run_is_active(m->state))
    record_state_loss(m);
  m->state = PRINTER_RUN_UNKNOWN;
  m->job_id_current = false;
}
static void mailbox_put(uint32_t epoch, const printer_report_t *report,
                        uint64_t now) {
  if (printer_link_cancelled(epoch) ||
      xSemaphoreTake(s.mailbox_lock, portMAX_DELAY) != pdTRUE)
    return;
  mailbox_t *m = &s.mailbox;
  if (printer_link_cancelled(epoch)) {
    xSemaphoreGive(s.mailbox_lock);
    return;
  }
  if (m->epoch != epoch) {
    m->epoch = epoch;
    lose_state(m);
    m->at = 0;
    m->saw_known_state = false;
  }
  if (!report || report_stream_silent(m, now) ||
      (report->has_state && report->state == PRINTER_RUN_UNKNOWN))
    lose_state(m);
  if (report) {
    const printer_run_state_t next_state = report->has_state ? report->state : m->state;
    /* A previously identified job can lose its ID while the state is readable. */
    const bool loses_job_id = next_state == PRINTER_RUN_PREPARING ||
        (job_identity_state(next_state) && report->has_job_id && !report->job_id[0]);
    if (m->job_id_current && loses_job_id)
      record_state_loss(m);
    if (report->has_state && report->state != PRINTER_RUN_UNKNOWN) {
      m->state = report->state;
      m->saw_known_state = true;
      m->known_state_pending = true;
      m->last_known_state = report->state;
      if (report->state != PRINTER_RUN_RUNNING)
        m->has_estimated_finish = false;
      if (printer_run_is_active(report->state)) {
        if (!m->print_active) {
          ++m->started_prints;
          m->last_started_ms = now;
        }
        m->print_active = true;
      } else {
        if (m->print_active) {
          ++m->completed_prints;
          m->last_completed_state = report->state;
          m->print_active = false;
        }
        m->job_id[0] = '\0';
      }
    }
    /* PREPARE may precede the identity of the job being started. */
    if (!job_identity_state(m->state)) {
      m->job_id_current = false;
    } else if (report->has_job_id) {
      m->job_id_current = report->job_id[0] != '\0';
      if (m->job_id_current) {
        const uint64_t previous_report = m->job_id_reports;
        ++m->job_id_reports;
        if (strcmp(m->job_id, report->job_id)) {
          if (m->job_id[0]) {
            m->last_job_change_from_report = previous_report;
            m->has_estimated_finish = false;
          }
          strcpy(m->job_id, report->job_id);
          m->job_id_first_report = m->job_id_reports;
          m->job_id_first_loss_count = m->print_state_losses;
        }
      }
    }
    m->at = now;
    /* Deltas can update the estimate while the running state is known. */
    if (m->state == PRINTER_RUN_RUNNING && report->has_remaining_minutes) {
      m->has_estimated_finish = true;
      m->estimated_finish_ms = now + report->remaining_minutes * 60000ULL;
    }
  }
  xSemaphoreGive(s.mailbox_lock);
}
void printer_link_event_report(uint32_t epoch, const char *json, size_t len,
                               uint64_t now) {
  printer_report_t report;
  const esp_err_t err = printer_report_parse(json, len, &report);
  if (err == ESP_OK)
    mailbox_put(epoch, &report, now);
  else if (err != ESP_ERR_NOT_FOUND)
    mailbox_put(epoch, NULL, now);
}
void printer_link_event_report_rejected(uint32_t epoch) {
  mailbox_put(epoch, NULL, 0);
}
static void reset_status(void) {
  const uint32_t reconnects = s.connections > 1 ? s.connections - 1 : 0;
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  s.status = (printer_link_status_t){
      .failure = s.status.failure,
      .reconnects = reconnects,
      .connection_epoch = s.epoch,
      .started_prints = s.status.started_prints,
      .last_started_ms = s.status.last_started_ms,
      .completed_prints = s.status.completed_prints,
      .last_completed_state = s.status.last_completed_state};
  xSemaphoreGive(s.mailbox_lock);
}
static void reset_status_backoff(void) {
  s.status_retry_ms = STATUS_RETRY_INITIAL_MS;
  s.next_status_request = s.status_requested_at = 0;
}
esp_err_t printer_link_start_with_ops(const printer_link_ops_t *ops) {
  if (!ops || !ops->connect || !ops->subscribe || !ops->request_status ||
      !ops->abort)
    return ESP_ERR_INVALID_ARG;
  if (!s.events)
    s.events = xQueueCreate(4, sizeof(link_event_t));
  if (!s.mailbox_lock)
    s.mailbox_lock = xSemaphoreCreateMutex();
  if (!s.events || !s.mailbox_lock)
    return ESP_ERR_NO_MEM;
  s.ops = *ops;
  s.epoch = atomic_fetch_add(&generation, 1) + 1;
  s.configured = s.attempting = s.connected = s.subscribed = false;
  s.config_pending = false;
  s.network_restored = false;
  s.status_requested = s.status_reconnect_pending = s.job_id_requested = false;
  s.config = (printer_connection_config_t){0};
  s.connections = 0;
  s.backoff = 0;
  s.retry_at = 0;
  reset_status_backoff();
  s.mailbox = (mailbox_t){0};
  memset(&s.status, 0, sizeof(s.status));
  atomic_store(&suspended, false);
  atomic_store(&resources, false);
  xQueueReset(s.events);
  reset_status();
  return ESP_OK;
}
esp_err_t printer_link_start(void) {
  return printer_link_start_with_ops(printer_transport_ops());
}
esp_err_t printer_link_configure(const printer_connection_config_t *config) {
  if (!s.events || !config)
    return ESP_ERR_INVALID_ARG;
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  s.pending_config = *config;
  s.config_pending = true;
  s.status.failure = PRINTER_LINK_FAILURE_NONE;
  printer_link_invalidate(printer_link_generation());
  xSemaphoreGive(s.mailbox_lock);
  return ESP_OK;
}
void printer_link_suspend(bool value) {
  if (atomic_exchange(&suspended, value) != value)
    printer_link_invalidate(printer_link_generation());
}
bool printer_link_quiescent(void) { return !atomic_load(&resources); }
static void retry(uint64_t now) {
  static const unsigned delays[] = {1000, 2000, 4000, 8000, 30000};
  s.retry_at = now + delays[s.backoff];
  if (s.backoff < 4)
    ++s.backoff;
}
/* Caller holds mailbox_lock. Used by the worker and the live start snapshot. */
static void merge_mailbox(printer_link_status_t *status, mailbox_t *m,
                          uint64_t now) {
  if (report_stream_silent(m, now))
    lose_state(m);
  status->started_prints = m->started_prints;
  status->last_started_ms = m->last_started_ms;
  status->completed_prints = m->completed_prints;
  status->print_state_losses = m->print_state_losses;
  status->job_id_reports = m->job_id_reports;
  status->last_job_change_from_report = m->last_job_change_from_report;
  status->job_id_first_report = m->job_id_first_report;
  status->job_id_first_loss_count = m->job_id_first_loss_count;
  memcpy(status->state_loss_history, m->state_loss_history, sizeof(status->state_loss_history));
  status->last_completed_state = m->last_completed_state;
  status->last_known_state = m->last_known_state;
  status->has_estimated_finish = m->has_estimated_finish;
  status->estimated_finish_ms = m->estimated_finish_ms;
  strcpy(status->job_id, m->job_id);
  status->job_id_current = false;
  if (m->epoch != status->connection_epoch)
    return;
  status->state = m->state;
  status->state_known = status->state != PRINTER_RUN_UNKNOWN;
  status->job_id_current = status->state_known && m->job_id_current;
  status->received_ms = m->at;
}
/* Caller holds mailbox_lock so a reconnect decision cannot race report acceptance. */
static bool status_request_due(uint64_t now) {
  if (s.mailbox.known_state_pending && s.status_retry_ms != STATUS_RETRY_INITIAL_MS) {
    s.status_retry_ms = STATUS_RETRY_INITIAL_MS;
    s.next_status_request = s.status_requested_at + STATUS_RETRY_INITIAL_MS;
  }
  s.mailbox.known_state_pending = false;
  if (!s.status.connected)
    return false;

  const bool retry_due = now >= s.next_status_request;
  /* One full report can fill in a job ID missing from the first active delta. */
  if (s.status.state_known)
    return job_identity_state(s.status.state) && !s.status.job_id_current &&
           !s.job_id_requested && retry_due;

  const bool lost_known_state = s.mailbox.epoch == s.epoch && s.mailbox.saw_known_state;
  /* Use a fresh subscription after state loss or before a second request. */
  if (lost_known_state || (retry_due && s.status_requested)) {
    /* Reports can still deliver a completion until the old client stops. */
    s.status.connected = false;
    s.status_reconnect_pending = true;
    return false;
  }
  return retry_due;
}
/* Pair the worker's settings with their generation before doing network I/O. */
static uint32_t apply_pending_config(bool *network_restored) {
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  if (s.config_pending) {
    if (strcmp(s.config.serial, s.pending_config.serial)) {
      s.mailbox.print_active = false;
      s.mailbox.known_state_pending = false;
      s.mailbox.last_known_state = PRINTER_RUN_UNKNOWN;
      s.mailbox.has_estimated_finish = false;
      s.mailbox.job_id_current = false;
      s.mailbox.job_id[0] = '\0';
      reset_status_backoff();
    }
    s.config = s.pending_config;
    memset(&s.pending_config, 0, sizeof(s.pending_config));
    s.config_pending = false;
    s.configured = true;
    s.backoff = 0;
    s.retry_at = 0;
  }
  if (s.network_restored) {
    *network_restored = true;
    s.network_restored = false;
  }
  const uint32_t epoch = printer_link_generation();
  xSemaphoreGive(s.mailbox_lock);
  return epoch;
}
void printer_link_tick(uint64_t now) {
  if (!s.events)
    return;
  bool network_restored = false;
  uint32_t epoch = apply_pending_config(&network_restored);
  if (s.epoch != epoch || s.status_reconnect_pending) {
    const bool was_attempting = s.attempting;
    s.ops.abort(s.ops.ctx);
    if (s.status_reconnect_pending) {
      printer_link_invalidate(s.epoch);
      s.status_reconnect_pending = false;
      epoch = apply_pending_config(&network_restored);
    }
    atomic_store(&resources, false);
    s.epoch = epoch;
    s.attempting = s.connected = s.subscribed = false;
    s.status_requested = s.job_id_requested = false;
    reset_status();
    xQueueReset(s.events);
    if (was_attempting && !network_restored)
      retry(now);
  }
  if (network_restored) {
    s.backoff = 0;
    s.retry_at = 0;
  }
  if (printer_link_cancelled(s.epoch) || !s.configured || !s.config.enabled)
    return;
  if (!s.attempting && now >= s.retry_at) {
    s.attempting = true;
    s.attempt_deadline = now + CONNECT_TIMEOUT_MS;
    atomic_store(&resources, true);
    if (s.ops.connect(&s.config, s.epoch, s.ops.ctx) != ESP_OK) {
      printer_link_event_failure(s.epoch, PRINTER_LINK_FAILURE_CONNECTION);
      return;
    }
  }
  link_event_t e;
  while (xQueueReceive(s.events, &e, 0) == pdTRUE) {
    if (e.epoch != s.epoch || printer_link_cancelled(s.epoch))
      continue;
    if (e.type == EVENT_CONNECTED && !s.connected) {
      char topic[64];
      snprintf(topic, sizeof(topic), "device/%s/report", s.config.serial);
      s.connected = true;
      s.attempt_deadline = now + SUBSCRIBE_TIMEOUT_MS;
      ++s.connections;
      reset_status();
      if (s.ops.subscribe(topic, s.ops.ctx) != ESP_OK)
        printer_link_event_failure(s.epoch, PRINTER_LINK_FAILURE_SUBSCRIPTION);
    } else if (e.type == EVENT_SUBSCRIBED && s.connected && !s.subscribed) {
      s.subscribed = true;
      s.backoff = 0;
    }
  }
  if (s.attempting && !s.subscribed && now >= s.attempt_deadline)
    printer_link_event_failure(s.epoch, s.connected ? PRINTER_LINK_FAILURE_SUBSCRIPTION : PRINTER_LINK_FAILURE_TIMEOUT);
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  merge_mailbox(&s.status, &s.mailbox, now);
  s.status.connected =
      s.connected && s.subscribed && !printer_link_cancelled(s.epoch);
  if (s.status.connected)
    s.status.failure = PRINTER_LINK_FAILURE_NONE;
  const bool request_due = status_request_due(now);
  const bool requesting_job_id = s.status.state_known;
  xSemaphoreGive(s.mailbox_lock);
  if (!request_due)
    return;
  /* MQTT callbacks also take mailbox_lock. Failed sends count toward the interval. */
  if (s.ops.request_status(s.ops.ctx) == ESP_OK && requesting_job_id)
    s.job_id_requested = true;
  s.status_requested = true;
  s.status_requested_at = (uint64_t)(esp_timer_get_time() / 1000);
  s.next_status_request = s.status_requested_at + s.status_retry_ms;
  if (s.status_retry_ms < STATUS_RETRY_MAX_MS)
    s.status_retry_ms += STATUS_RETRY_STEP_MS;
}
void printer_link_get_status(printer_link_status_t *out) {
  if (!out)
    return;
  memset(out, 0, sizeof(*out));
  if (!s.mailbox_lock)
    return;
  xSemaphoreTake(s.mailbox_lock, portMAX_DELAY);
  *out = s.status;
  /* Include reports received before this snapshot, even before the next tick.
   * This is the boundary between historical and newly monitored transitions. */
  merge_mailbox(out, &s.mailbox, (uint64_t)(esp_timer_get_time() / 1000));
  xSemaphoreGive(s.mailbox_lock);
  if (printer_link_cancelled(out->connection_epoch))
    out->connected = false;
  if (!out->connected) {
    out->state_known = false;
    out->state = PRINTER_RUN_UNKNOWN;
    out->job_id_current = false;
  }
}
