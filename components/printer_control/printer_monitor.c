#include "printer_monitor.h"
#include <string.h>

bool printer_monitor_state_available(const printer_link_status_t *link) {
  return link->connected && link->state_known && link->state != PRINTER_RUN_UNKNOWN;
}
static printer_monitor_end_t end_reason(printer_run_state_t state) {
  return state == PRINTER_RUN_FINISHED ? PRINTER_MONITOR_END_FINISHED
       : state == PRINTER_RUN_FAILED ? PRINTER_MONITOR_END_FAILED
                                    : PRINTER_MONITOR_END_IDLE;
}
void printer_monitor_init(printer_monitor_status_t *m) {
  memset(m, 0, sizeof(*m));
}
bool printer_monitor_start(printer_monitor_status_t *m,
                           const printer_link_status_t *link, uint64_t now_ms) {
  if (!m || !link || m->phase != PRINTER_MONITOR_OFF ||
      !printer_monitor_state_available(link))
    return false;
  /* A FINISH/FAILED/IDLE showing now is left over from the previous print. */
  m->phase = printer_run_is_active(link->state) ? PRINTER_MONITOR_WATCHING
                                                : PRINTER_MONITOR_WAITING;
  m->last_end = PRINTER_MONITOR_END_NONE;
  m->started_ms = now_ms;
  m->started_prints_at_start = link->started_prints;
  m->completed_prints_at_start = link->completed_prints;
  /* Include an ID already confirmed at the start of this watch. */
  m->first_job_id_report = link->job_id_reports + (link->job_id_current ? 0U : 1U);
  m->confirmed_loss_count = link->print_state_losses;
  m->watch_epoch = link->connection_epoch;
  m->needs_job_confirmation = false;
  m->job_id[0] = '\0';
  printer_monitor_step(m, link, now_ms);
  return true;
}
void printer_monitor_stop(printer_monitor_status_t *m,
                          printer_monitor_end_t reason) {
  m->phase = PRINTER_MONITOR_OFF;
  m->hold = PRINTER_HOLD_NONE;
  m->last_end = reason;
  m->permit_until_ms = 0;
  m->recovery_until_ms = 0;
}
static bool job_observed_before_loss(const printer_monitor_status_t *m,
                                     const printer_link_status_t *link,
                                     uint64_t losses) {
  if (!link->job_id[0])
    return false;
  if (losses > PRINTER_JOB_LOSS_HISTORY) {
    /* The first observation survives after the loss history wraps. */
    return link->job_id_first_loss_count == m->confirmed_loss_count &&
           link->job_id_first_report >= m->first_job_id_report;
  }
  /* The link can become unavailable before it has counted the loss. */
  const size_t first_loss = m->confirmed_loss_count % PRINTER_JOB_LOSS_HISTORY;
  const uint64_t last_report = losses ? link->state_loss_history[first_loss].job_id_reports
                                     : link->job_id_reports;
  return last_report >= m->first_job_id_report;
}
void printer_monitor_step(printer_monitor_status_t *m,
                          const printer_link_status_t *link, uint64_t now_ms) {
  if (!m || !link || m->phase == PRINTER_MONITOR_OFF)
    return;
  /* A completed print can be hidden by a later state in the same report burst.
   * Only completions after this session's baseline may end monitoring. */
  if (link->completed_prints != m->completed_prints_at_start) {
    printer_monitor_stop(m, end_reason(link->last_completed_state));
    return;
  }
  if ((link->last_job_change_from_report &&
       link->last_job_change_from_report >= m->first_job_id_report) ||
      (m->job_id[0] && link->job_id[0] && strcmp(m->job_id, link->job_id))) {
    printer_monitor_stop(m, PRINTER_MONITOR_END_JOB_CHANGED);
    return;
  }
  const bool was_watching = m->phase == PRINTER_MONITOR_WATCHING;
  if (m->phase == PRINTER_MONITOR_WAITING) {
    const uint64_t wait_deadline = m->started_ms + PRINTER_MONITOR_WAIT_MS;
    /* A start received before the cutoff counts even if a newer report hides it. */
    const bool started_in_time = link->started_prints != m->started_prints_at_start &&
                                 link->last_started_ms < wait_deadline;
    if (started_in_time) {
      m->phase = PRINTER_MONITOR_WATCHING;
    } else if (now_ms >= wait_deadline) {
      printer_monitor_stop(m, PRINTER_MONITOR_END_NO_PRINT);
      return;
    }
  }
  const printer_run_state_t s = link->state;
  const bool state_available = printer_monitor_state_available(link);
  const uint64_t losses = link->print_state_losses - m->confirmed_loss_count;
  if (m->phase == PRINTER_MONITOR_WATCHING && (!state_available || losses ||
      (was_watching && (m->watch_epoch != link->connection_epoch ||
                        (m->job_id[0] && !link->job_id_current))))) {
    /* A report burst can supply the original ID and then lose state before a
     * poll. An ID first seen after that loss cannot identify the prior job. */
    if ((!state_available || losses) && !m->job_id[0] && job_observed_before_loss(m, link, losses))
      strcpy(m->job_id, link->job_id);
    m->needs_job_confirmation = true;
  }
  const uint64_t silence_deadline = link->received_ms + PRINTER_REPORT_SILENCE_MS;
  if (!state_available) {
    /* Renew an existing permit only. Reconnects can only shorten its deadline. */
    const uint64_t recovery_deadline = now_ms + PRINTER_MONITOR_RECOVERY_MS;
    if (recovery_deadline < m->recovery_until_ms)
      m->recovery_until_ms = recovery_deadline;
    if (m->phase == PRINTER_MONITOR_WATCHING) {
      /* Use the estimate that preceded the first loss, even if later reports
       * briefly supplied an estimate for an unverified job. */
      uint64_t finish_deadline = link->has_estimated_finish ? link->estimated_finish_ms : UINT64_MAX;
      if (losses > PRINTER_JOB_LOSS_HISTORY) {
        finish_deadline = now_ms; /* The estimate at the first loss is no longer available. */
      } else if (losses) {
        const size_t first_loss = m->confirmed_loss_count % PRINTER_JOB_LOSS_HISTORY;
        finish_deadline = link->state_loss_history[first_loss].estimated_finish_ms;
      }
      if (finish_deadline < m->recovery_until_ms)
        m->recovery_until_ms = finish_deadline;
    }
    if (now_ms >= m->permit_until_ms || now_ms >= m->recovery_until_ms ||
        link->last_known_state == PRINTER_RUN_PAUSED)
      m->hold = link->connected ? PRINTER_HOLD_UNKNOWN : PRINTER_HOLD_DISCONNECTED;
  } else if (printer_run_is_active(s)) {
    m->phase = PRINTER_MONITOR_WATCHING;
    if (s != PRINTER_RUN_PAUSED && now_ms >= silence_deadline) {
      m->needs_job_confirmation = true;
      m->hold = PRINTER_HOLD_DISCONNECTED;
    } else if (m->needs_job_confirmation && (!m->job_id[0] || !link->job_id_current)) {
      m->hold = s == PRINTER_RUN_PAUSED ? PRINTER_HOLD_PAUSED : PRINTER_HOLD_JOB_UNVERIFIED;
    } else {
      m->needs_job_confirmation = false;
      m->confirmed_loss_count = link->print_state_losses;
      m->watch_epoch = link->connection_epoch;
      if (link->job_id_current)
        strcpy(m->job_id, link->job_id);
      m->hold = s == PRINTER_RUN_PAUSED ? PRINTER_HOLD_PAUSED : PRINTER_HOLD_NONE;
    }
  } else if (m->phase == PRINTER_MONITOR_WATCHING) {
    printer_monitor_stop(m, end_reason(s));
    return;
  } else {
    m->hold = PRINTER_HOLD_NONE;
  }
  if (m->hold != PRINTER_HOLD_NONE) {
    m->permit_until_ms = 0;
  } else {
    if (state_available)
      m->recovery_until_ms = m->phase == PRINTER_MONITOR_WAITING
          ? m->started_ms + PRINTER_MONITOR_WAIT_MS : silence_deadline;
    const uint64_t permit_deadline = now_ms + PRINTER_MONITOR_PERMIT_MS;
    m->permit_until_ms = permit_deadline < m->recovery_until_ms
        ? permit_deadline : m->recovery_until_ms;
  }
}
bool printer_monitor_heat_allowed(const printer_monitor_status_t *m) {
  return m && m->phase != PRINTER_MONITOR_OFF && m->hold == PRINTER_HOLD_NONE;
}
bool printer_monitor_end_disables_heating(printer_monitor_end_t reason) {
  return reason == PRINTER_MONITOR_END_FINISHED ||
         reason == PRINTER_MONITOR_END_FAILED ||
         reason == PRINTER_MONITOR_END_IDLE ||
         reason == PRINTER_MONITOR_END_NO_PRINT ||
         reason == PRINTER_MONITOR_END_SETTINGS ||
         reason == PRINTER_MONITOR_END_JOB_CHANGED;
}
uint64_t printer_monitor_wait_remaining(const printer_monitor_status_t *m,
                                        uint64_t now_ms) {
  if (!m || m->phase != PRINTER_MONITOR_WAITING)
    return 0;
  const uint64_t elapsed = now_ms > m->started_ms ? now_ms - m->started_ms : 0;
  return elapsed >= PRINTER_MONITOR_WAIT_MS ? 0 : PRINTER_MONITOR_WAIT_MS - elapsed;
}
