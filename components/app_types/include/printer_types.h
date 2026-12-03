#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PRINTER_REPORT_MAX 32768U
#define PRINTER_REPORT_SILENCE_MS 300000ULL
#define PRINTER_JOB_ID_BYTES 65U
#define PRINTER_JOB_LOSS_HISTORY 8U
#define PRINTER_IPV4_BYTES 16U
#define PRINTER_SERIAL_BYTES 33U
#define PRINTER_ACCESS_CODE_BYTES 65U
typedef enum {
  PRINTER_RUN_UNKNOWN,
  PRINTER_RUN_IDLE,
  PRINTER_RUN_PREPARING,
  PRINTER_RUN_RUNNING,
  PRINTER_RUN_PAUSED,
  PRINTER_RUN_FINISHED,
  PRINTER_RUN_FAILED
} printer_run_state_t;
static inline bool printer_run_is_active(printer_run_state_t state) {
  return state == PRINTER_RUN_PREPARING || state == PRINTER_RUN_RUNNING ||
         state == PRINTER_RUN_PAUSED;
}
typedef struct {
  bool enabled;
  char ipv4[PRINTER_IPV4_BYTES], serial[PRINTER_SERIAL_BYTES], access_code[PRINTER_ACCESS_CODE_BYTES];
} printer_connection_config_t;
typedef enum {
  PRINTER_LINK_FAILURE_NONE,
  PRINTER_LINK_FAILURE_CONNECTION,
  PRINTER_LINK_FAILURE_LOGIN,
  PRINTER_LINK_FAILURE_CERTIFICATE,
  PRINTER_LINK_FAILURE_SUBSCRIPTION,
  PRINTER_LINK_FAILURE_TIMEOUT,
} printer_link_failure_t;
typedef struct {
  uint64_t job_id_reports;
  uint64_t estimated_finish_ms; /* UINT64_MAX when no estimate was available */
} printer_state_loss_t;
/* What Monitor P1S needs from the printer connection. */
typedef struct {
  bool connected, state_known, has_estimated_finish, job_id_current;
  printer_run_state_t state;
  printer_link_failure_t failure;
  printer_run_state_t last_known_state; /* retained across reconnects to this printer */
  char job_id[PRINTER_JOB_ID_BYTES]; /* latest observed job ID, even across state loss */
  uint64_t received_ms; /* last push_status report of any content; 0 = none */
  uint64_t estimated_finish_ms; /* monotonic estimate from the running print */
  uint32_t reconnects, connection_epoch;
  /* Monotonic across reconnects; retain starts and active -> terminal
   * transitions even when later reports hide the current state before a poll. */
  uint64_t started_prints, completed_prints;
  uint64_t last_started_ms; /* arrival time of the report that counted the last start */
  uint64_t print_state_losses; /* active state or job identity losses, even between polls */
  uint64_t job_id_reports; /* sequence number of the latest positive job ID report */
  uint64_t last_job_change_from_report; /* last report of the ID replaced at the most recent change */
  uint64_t job_id_first_report, job_id_first_loss_count; /* first observation of the cached ID */
  printer_state_loss_t state_loss_history[PRINTER_JOB_LOSS_HISTORY]; /* indexed by the count before each loss */
  printer_run_state_t last_completed_state;
} printer_link_status_t;
typedef enum {
  PRINTER_MONITOR_OFF,
  PRINTER_MONITOR_WAITING,
  PRINTER_MONITOR_WATCHING
} printer_monitor_phase_t;
typedef enum {
  PRINTER_HOLD_NONE,
  PRINTER_HOLD_PAUSED,
  PRINTER_HOLD_DISCONNECTED,
  PRINTER_HOLD_UNKNOWN,
  PRINTER_HOLD_JOB_UNVERIFIED
} printer_hold_t;
typedef enum {
  PRINTER_MONITOR_END_NONE,
  PRINTER_MONITOR_END_FINISHED,
  PRINTER_MONITOR_END_FAILED,
  PRINTER_MONITOR_END_IDLE,
  PRINTER_MONITOR_END_NO_PRINT,
  PRINTER_MONITOR_END_STOPPED,
  PRINTER_MONITOR_END_HEATING_OFF,
  PRINTER_MONITOR_END_SETTINGS,
  PRINTER_MONITOR_END_JOB_CHANGED
} printer_monitor_end_t;
typedef struct {
  printer_monitor_phase_t phase;
  printer_hold_t hold;
  printer_monitor_end_t last_end;
  uint64_t permit_until_ms;
  uint64_t recovery_until_ms; /* upper limit for renewing a permit after state loss */
  uint64_t started_ms;
  uint64_t started_prints_at_start;
  uint64_t completed_prints_at_start;
  uint64_t first_job_id_report; /* oldest observation that can belong to this watch */
  uint64_t confirmed_loss_count;
  uint32_t watch_epoch;
  bool needs_job_confirmation;
  char job_id[PRINTER_JOB_ID_BYTES];
} printer_monitor_status_t;
typedef struct {
  printer_connection_config_t value;
  bool access_code_present;
  uint32_t expected_revision;
} printer_config_request_t;
/* Print state, identity, and estimated time remaining from one push_status report. */
typedef struct {
  bool has_state, has_remaining_minutes, has_job_id;
  printer_run_state_t state;
  uint32_t remaining_minutes;
  char job_id[PRINTER_JOB_ID_BYTES]; /* empty for an explicitly unidentifiable job */
} printer_report_t;
typedef struct {
  bool configured, enabled, access_code_set, applying, can_monitor;
  char ipv4[PRINTER_IPV4_BYTES], serial[PRINTER_SERIAL_BYTES], reason[48], config_result[32];
  uint32_t config_save_id, config_revision; /* Revision changes on a successful save within this boot. */
  printer_link_status_t link;
  printer_monitor_status_t monitor;
  uint64_t wait_remaining_ms;
} printer_control_status_t;
