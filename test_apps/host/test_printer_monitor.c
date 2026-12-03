/* Monitor P1S state transitions and heat permits. */
#include "printer_monitor.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static printer_link_status_t link(bool connected, bool known,
                                  printer_run_state_t state, uint64_t received) {
  printer_link_status_t l = {.connected = connected, .state_known = known,
                             .state = state, .received_ms = received};
  if (known && (state == PRINTER_RUN_RUNNING || state == PRINTER_RUN_PAUSED)) {
    strcpy(l.job_id, "17001");
    l.job_id_current = true;
  }
  return l;
}
static printer_link_status_t at(printer_run_state_t state, uint64_t received) {
  return link(true, true, state, received);
}
static printer_monitor_status_t started(printer_run_state_t state, uint64_t now) {
  printer_monitor_status_t m;
  printer_monitor_init(&m);
  const printer_link_status_t l = at(state, now);
  assert(printer_monitor_start(&m, &l, now));
  return m;
}
static void step(printer_monitor_status_t *m, printer_run_state_t state, uint64_t now) {
  const printer_link_status_t l = at(state, now);
  printer_monitor_step(m, &l, now);
}

static void start_refused_when_disconnected_or_unknown(void) {
  printer_monitor_status_t m;
  printer_monitor_init(&m);
  printer_link_status_t l = link(false, true, PRINTER_RUN_RUNNING, 0);
  assert(!printer_monitor_start(&m, &l, 10));
  l = link(true, false, PRINTER_RUN_UNKNOWN, 0);
  assert(!printer_monitor_start(&m, &l, 10));
  l = link(true, true, PRINTER_RUN_UNKNOWN, 0);
  assert(!printer_monitor_start(&m, &l, 10));
  assert(m.phase == PRINTER_MONITOR_OFF);
}
static void start_refused_when_already_on(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  const printer_link_status_t l = at(PRINTER_RUN_RUNNING, 5);
  assert(!printer_monitor_start(&m, &l, 5));
}
static void start_states(void) {
  const printer_run_state_t waiting[] = {PRINTER_RUN_FINISHED, PRINTER_RUN_FAILED,
                                         PRINTER_RUN_IDLE};
  for (unsigned i = 0; i < 3; ++i) {
    printer_monitor_status_t m = started(waiting[i], 100);
    assert(m.phase == PRINTER_MONITOR_WAITING && m.hold == PRINTER_HOLD_NONE);
    assert(m.last_end == PRINTER_MONITOR_END_NONE && m.started_ms == 100);
    assert(printer_monitor_heat_allowed(&m));
  }
  printer_monitor_status_t m = started(PRINTER_RUN_PREPARING, 0);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_NONE);
  m = started(PRINTER_RUN_RUNNING, 0);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_NONE);
  m = started(PRINTER_RUN_PAUSED, 0);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_PAUSED);
  assert(!printer_monitor_heat_allowed(&m));
}
static void leftover_finish_then_new_print(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_FINISHED, 0);
  step(&m, PRINTER_RUN_FINISHED, 1000);
  assert(m.phase == PRINTER_MONITOR_WAITING && printer_monitor_heat_allowed(&m));
  step(&m, PRINTER_RUN_PREPARING, 2000);
  assert(m.phase == PRINTER_MONITOR_WATCHING && printer_monitor_heat_allowed(&m));
  step(&m, PRINTER_RUN_RUNNING, 3000);
  assert(printer_monitor_heat_allowed(&m));
  step(&m, PRINTER_RUN_FINISHED, 4000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_FINISHED);
  assert(!printer_monitor_heat_allowed(&m));
  assert(printer_monitor_end_disables_heating(m.last_end));
}
static void pause_holds_and_resumes(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  step(&m, PRINTER_RUN_PAUSED, 1000);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_PAUSED);
  assert(!printer_monitor_heat_allowed(&m));
  step(&m, PRINTER_RUN_RUNNING, 2000);
  assert(m.hold == PRINTER_HOLD_NONE && printer_monitor_heat_allowed(&m));
}
static void failed_from_paused_and_prepare(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  step(&m, PRINTER_RUN_PAUSED, 1000);
  step(&m, PRINTER_RUN_FAILED, 2000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_FAILED);
  m = started(PRINTER_RUN_FINISHED, 0);
  step(&m, PRINTER_RUN_PREPARING, 1000);
  step(&m, PRINTER_RUN_FAILED, 2000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_FAILED);
}
static void idle_after_active_ends(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  step(&m, PRINTER_RUN_IDLE, 1000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_IDLE);
  assert(printer_monitor_end_disables_heating(m.last_end));
}
static void wait_timeout(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_IDLE, 0);
  step(&m, PRINTER_RUN_IDLE, 3599999);
  assert(m.phase == PRINTER_MONITOR_WAITING);
  assert(printer_monitor_wait_remaining(&m, 3599999) == 1);
  step(&m, PRINTER_RUN_IDLE, 3600000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_NO_PRINT);
  assert(printer_monitor_end_disables_heating(m.last_end));
  assert(printer_monitor_wait_remaining(&m, 3600000) == 0);

  m = started(PRINTER_RUN_IDLE, 0);
  const printer_link_status_t down = link(false, false, PRINTER_RUN_UNKNOWN, 0);
  printer_monitor_step(&m, &down, 3600000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_NO_PRINT);

  m = started(PRINTER_RUN_RUNNING, 0);
  step(&m, PRINTER_RUN_RUNNING, 7200000);
  assert(m.phase == PRINTER_MONITOR_WATCHING);
  assert(printer_monitor_wait_remaining(&m, 7200000) == 0);
}
static void disconnect_keeps_an_existing_permit(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  const printer_link_status_t down = link(false, false, PRINTER_RUN_UNKNOWN, 0);
  printer_monitor_step(&m, &down, 1000);
  assert(m.phase == PRINTER_MONITOR_WATCHING && printer_monitor_heat_allowed(&m));
  assert(m.permit_until_ms == 1000 + PRINTER_MONITOR_PERMIT_MS);
  step(&m, PRINTER_RUN_RUNNING, 2000);
  assert(m.hold == PRINTER_HOLD_NONE && printer_monitor_heat_allowed(&m));

  m = started(PRINTER_RUN_FINISHED, 0);
  const uint64_t deadline = 1000 + PRINTER_MONITOR_RECOVERY_MS;
  for (uint64_t t = 1000; t < deadline; t += 1000) {
    printer_monitor_step(&m, &down, t);
    assert(printer_monitor_heat_allowed(&m));
  }
  assert(m.permit_until_ms == deadline);
  printer_monitor_step(&m, &down, deadline);
  assert(m.phase == PRINTER_MONITOR_WAITING && m.hold == PRINTER_HOLD_DISCONNECTED);
  step(&m, PRINTER_RUN_FINISHED, deadline + 1000);
  assert(m.phase == PRINTER_MONITOR_WAITING && printer_monitor_heat_allowed(&m));
}
static void finish_seen_after_reconnect(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  const printer_link_status_t down = link(false, false, PRINTER_RUN_UNKNOWN, 0);
  printer_monitor_step(&m, &down, 1000);
  step(&m, PRINTER_RUN_FINISHED, 600000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_FINISHED);
}

static void reconnect_checks_the_original_job(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 1000);
  printer_link_status_t l = at(PRINTER_RUN_RUNNING, 302000);
  /* The coordinator never saw the intermediate disconnected status. */
  l.connection_epoch = 1;
  l.job_id_current = false;
  printer_monitor_step(&m, &l, 302000);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_JOB_UNVERIFIED);
  assert(!printer_monitor_heat_allowed(&m) && m.permit_until_ms == 0);

  l.job_id_current = true;
  printer_monitor_step(&m, &l, 303000);
  assert(printer_monitor_heat_allowed(&m));

  l.connection_epoch = 2;
  strcpy(l.job_id, "17002");
  printer_monitor_step(&m, &l, 304000);
  assert(m.phase == PRINTER_MONITOR_OFF && m.last_end == PRINTER_MONITOR_END_JOB_CHANGED);
  assert(printer_monitor_end_disables_heating(m.last_end));
}

static void later_id_cannot_prove_a_print_that_started_unidentified(void) {
  printer_monitor_status_t m;
  printer_monitor_init(&m);
  printer_link_status_t l = at(PRINTER_RUN_RUNNING, 1000);
  l.job_id_current = false;
  l.job_id[0] = '\0';
  assert(printer_monitor_start(&m, &l, 1000) && printer_monitor_heat_allowed(&m));

  l = at(PRINTER_RUN_RUNNING, 302000);
  l.connection_epoch = 1;
  printer_monitor_step(&m, &l, 302000);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_JOB_UNVERIFIED);
  assert(!printer_monitor_heat_allowed(&m) && m.permit_until_ms == 0);
}
static void reconnects_and_deltas_do_not_extend_recovery(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 1000);
  printer_link_status_t l = link(false, false, PRINTER_RUN_UNKNOWN, 0);
  l.last_known_state = PRINTER_RUN_RUNNING;
  const uint64_t deadline = 1000 + PRINTER_REPORT_SILENCE_MS;
  for (uint64_t t = 2000; t < deadline; t += 1000) {
    if (t % 30000 == 0) {
      l.connected = !l.connected;
      ++l.connection_epoch;
    }
    l.received_ms = t;
    printer_monitor_step(&m, &l, t);
    assert(m.phase == PRINTER_MONITOR_WATCHING && printer_monitor_heat_allowed(&m));
  }
  assert(m.permit_until_ms == deadline);
  l.connected = true;
  printer_monitor_step(&m, &l, deadline);
  assert(m.hold == PRINTER_HOLD_UNKNOWN && !printer_monitor_heat_allowed(&m));
  ++l.connection_epoch;
  printer_monitor_step(&m, &l, deadline + 1000);
  assert(m.permit_until_ms == 0);
  step(&m, PRINTER_RUN_RUNNING, deadline + 2000);
  assert(printer_monitor_heat_allowed(&m));
}
static void near_finish_shortens_recovery(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 1000);
  printer_link_status_t down = link(false, false, PRINTER_RUN_UNKNOWN, 0);
  down.has_estimated_finish = true;
  down.estimated_finish_ms = 62000;
  for (uint64_t t = 2000; t < 62000; t += 1000) {
    printer_monitor_step(&m, &down, t);
    assert(printer_monitor_heat_allowed(&m));
  }
  assert(m.permit_until_ms == 62000);
  down.estimated_finish_ms = 122000;
  printer_monitor_step(&m, &down, 62000);
  assert(m.hold == PRINTER_HOLD_DISCONNECTED && m.permit_until_ms == 0);
  step(&m, PRINTER_RUN_RUNNING, 63000);
  assert(printer_monitor_heat_allowed(&m));
}
static void unknown_does_not_restart_after_permit_expires(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  const printer_link_status_t unknown = link(true, false, PRINTER_RUN_UNKNOWN, 0);
  printer_monitor_step(&m, &unknown, PRINTER_MONITOR_PERMIT_MS + 1);
  assert(!printer_monitor_heat_allowed(&m) && m.permit_until_ms == 0);

  m = started(PRINTER_RUN_PAUSED, 0);
  printer_monitor_step(&m, &unknown, 1000);
  assert(!printer_monitor_heat_allowed(&m) && m.permit_until_ms == 0);
}
static void hidden_start_retains_the_preheat_deadline(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_IDLE, 0);
  const uint64_t deadline = PRINTER_MONITOR_WAIT_MS;
  step(&m, PRINTER_RUN_IDLE, deadline - 2000);
  printer_link_status_t unknown = link(true, false, PRINTER_RUN_UNKNOWN, deadline - 1000);
  unknown.last_known_state = PRINTER_RUN_PREPARING;
  unknown.started_prints = 1;
  printer_monitor_step(&m, &unknown, deadline - 1000);
  assert(m.phase == PRINTER_MONITOR_WATCHING && printer_monitor_heat_allowed(&m));
  assert(m.permit_until_ms == deadline);
  printer_monitor_step(&m, &unknown, deadline);
  assert(m.phase == PRINTER_MONITOR_WATCHING && m.hold == PRINTER_HOLD_UNKNOWN);
}
static void silence_rule(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 1000);
  printer_link_status_t l = at(PRINTER_RUN_RUNNING, 1000);
  printer_monitor_step(&m, &l, 300999);
  assert(m.hold == PRINTER_HOLD_NONE);
  assert(m.permit_until_ms == 301000);
  printer_monitor_step(&m, &l, 301000);
  assert(m.hold == PRINTER_HOLD_DISCONNECTED && m.phase == PRINTER_MONITOR_WATCHING);
  l.received_ms = 301500;
  printer_monitor_step(&m, &l, 302000);
  assert(m.hold == PRINTER_HOLD_NONE);

  m = started(PRINTER_RUN_PAUSED, 1000);
  l = at(PRINTER_RUN_PAUSED, 1000);
  printer_monitor_step(&m, &l, 900000);
  assert(m.hold == PRINTER_HOLD_PAUSED);
}
static void stop_reasons(void) {
  printer_monitor_status_t m = started(PRINTER_RUN_RUNNING, 0);
  printer_monitor_stop(&m, PRINTER_MONITOR_END_STOPPED);
  assert(m.phase == PRINTER_MONITOR_OFF && m.hold == PRINTER_HOLD_NONE);
  assert(m.last_end == PRINTER_MONITOR_END_STOPPED);
  step(&m, PRINTER_RUN_FINISHED, 1000);
  assert(m.last_end == PRINTER_MONITOR_END_STOPPED);
  assert(!printer_monitor_end_disables_heating(PRINTER_MONITOR_END_STOPPED));
  assert(!printer_monitor_end_disables_heating(PRINTER_MONITOR_END_HEATING_OFF));
  assert(!printer_monitor_end_disables_heating(PRINTER_MONITOR_END_NONE));
  assert(printer_monitor_end_disables_heating(PRINTER_MONITOR_END_SETTINGS));
  assert(printer_monitor_end_disables_heating(PRINTER_MONITOR_END_FAILED));
}

int main(void) {
  start_refused_when_disconnected_or_unknown();
  start_refused_when_already_on();
  start_states();
  leftover_finish_then_new_print();
  pause_holds_and_resumes();
  failed_from_paused_and_prepare();
  idle_after_active_ends();
  wait_timeout();
  disconnect_keeps_an_existing_permit();
  finish_seen_after_reconnect();
  reconnect_checks_the_original_job();
  later_id_cannot_prove_a_print_that_started_unidentified();
  reconnects_and_deltas_do_not_extend_recovery();
  near_finish_shortens_recovery();
  unknown_does_not_restart_after_permit_expires();
  hidden_start_retains_the_preheat_deadline();
  silence_rule();
  stop_reasons();
  puts("printer_monitor: PASS");
  return 0;
}
