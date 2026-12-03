/* Printer link + native transport with synthetic ESP-MQTT/netif boundaries.
 * The link reads gcode_state and requests status when the state is unknown. */
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "host_freertos.h"
#include "mqtt_client.h"
#include "printer_link.h"
#include "printer_monitor.h"
#include "printer_transport.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint64_t now;
const char *WIFI_EVENT = "wifi", *IP_EVENT = "ip";
static esp_event_handler_t mqtt_handler;
static void *mqtt_arg;
static esp_event_handler_t ip_handler;
static void *ip_arg;
static int32_t ip_event_id;
static esp_mqtt_client_config_t recorded;
static unsigned aborted, inits, status_requests;
static const char *expected_report_topic, *expected_request_topic;
static int enqueue_result;
static uint64_t enqueue_delay_ms;
static struct esp_mqtt_client client;
static void (*mqtt_stopping)(void);
static enum { SUBSCRIBE_ACCEPT, SUBSCRIBE_SILENT, SUBSCRIBE_REJECT } subscription_reply;
static uint8_t station_mac[] = {0x02, 0x16, 0x3e, 0x10, 0x20, 0x30};
esp_err_t esp_wifi_get_mac(int interface, uint8_t mac[6]) {
  assert(interface == WIFI_IF_STA);
  memcpy(mac, station_mac, sizeof(station_mac));
  return ESP_OK;
}
const char printer_bambu_ca[] =
    "-----BEGIN CERTIFICATE-----\ntest CA\n-----END CERTIFICATE-----\n";
int64_t esp_timer_get_time(void) { return (int64_t)now * 1000; }
esp_mqtt_client_handle_t
esp_mqtt_client_init(const esp_mqtt_client_config_t *config) {
  recorded = *config;
  ++inits;
  return &client;
}
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, int32_t id,
                                         esp_event_handler_t h, void *arg) {
  assert(c == &client && id == ESP_EVENT_ANY_ID);
  mqtt_handler = h;
  mqtt_arg = arg;
  return ESP_OK;
}
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t c) {
  assert(c == &client);
  return ESP_OK;
}
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t c) {
  assert(c == &client);
  if (mqtt_stopping)
    mqtt_stopping();
  ++aborted;
  return ESP_OK;
}
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c) {
  assert(c == &client);
  return ESP_OK;
}
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t c, const char *topic,
                              int qos) {
  assert(c == &client && !strcmp(topic, expected_report_topic) && qos == 0);
  if (subscription_reply != SUBSCRIBE_SILENT) {
    esp_mqtt_error_codes_t result = {
        .error_type = subscription_reply == SUBSCRIBE_REJECT
            ? MQTT_ERROR_TYPE_SUBSCRIBE_FAILED : MQTT_ERROR_TYPE_NONE,
    };
    esp_mqtt_event_t event = {.client = c, .msg_id = 17, .error_handle = &result};
    mqtt_handler(mqtt_arg, "MQTT", MQTT_EVENT_SUBSCRIBED, &event);
  }
  return 17;
}
int esp_mqtt_client_publish(esp_mqtt_client_handle_t c, const char *topic,
                            const char *data, int len, int qos, int retain) {
  (void)c;
  (void)topic;
  (void)data;
  (void)len;
  (void)qos;
  (void)retain;
  assert(!"status requests must be queued");
  return -1;
}
int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t c, const char *topic,
                            const char *data, int len, int qos, int retain,
                            bool store) {
  static const char pushall[] = "{\"pushing\":{\"sequence_id\":\"0\","
      "\"command\":\"pushall\",\"version\":1,\"push_target\":1}}";
  assert(c == &client && !strcmp(topic, expected_request_topic));
  assert(len == (int)strlen(pushall) && !memcmp(data, pushall, (size_t)len));
  assert(qos == 0 && retain == 0 && store);
  ++status_requests;
  now += enqueue_delay_ms;
  return enqueue_result;
}
esp_err_t
esp_event_handler_instance_register(esp_event_base_t b, int32_t id,
                                    esp_event_handler_t h, void *arg,
                                    esp_event_handler_instance_t *inst) {
  if (b == IP_EVENT) {
    ip_handler = h;
    ip_arg = arg;
    ip_event_id = id;
  }
  *inst = (void *)1;
  return ESP_OK;
}
esp_err_t
esp_event_handler_instance_unregister(esp_event_base_t b, int32_t id,
                                      esp_event_handler_instance_t i) {
  (void)b;
  (void)id;
  (void)i;
  return ESP_OK;
}
esp_netif_t *esp_netif_get_handle_from_ifkey(const char *key) {
  assert(!strcmp(key, "WIFI_STA_DEF"));
  return (esp_netif_t *)1;
}
esp_err_t esp_netif_get_ip_info(esp_netif_t *net, esp_netif_ip_info_t *ip) {
  (void)net;
  ip->ip.addr = 1;
  return ESP_OK;
}
static void event(int id, const char *json) {
  esp_mqtt_event_t e = {.event_id = id, .client = &client, .msg_id = 17};
  if (json) {
    e.topic = (char *)expected_report_topic;
    e.topic_len = (int)strlen(e.topic);
    e.data = (char *)json;
    e.data_len = e.total_data_len = (int)strlen(json);
  }
  mqtt_handler(mqtt_arg, "MQTT", id, &e);
}
static printer_link_status_t status(void) {
  printer_link_status_t s;
  printer_link_get_status(&s);
  return s;
}
static void tick_at(uint64_t t) {
  now = t;
  printer_link_tick(now);
}
static void connect_events(void) {
  event(MQTT_EVENT_CONNECTED, NULL);
  printer_link_tick(now);
  printer_link_tick(now);
  assert(status().connected);
}
static void report_state(const char *state) {
  char json[128];
  snprintf(json, sizeof(json),
           "{\"print\":{\"command\":\"push_status\",\"gcode_state\":\"%s\"}}", state);
  event(MQTT_EVENT_DATA, json);
}
static void report_job(const char *state, const char *job_id) {
  char json[192];
  snprintf(json, sizeof(json), "{\"print\":{\"command\":\"push_status\",\"gcode_state\":\"%s\","
           "\"subtask_id\":\"%s\",\"gcode_file\":\"part.3mf\"}}", state, job_id);
  event(MQTT_EVENT_DATA, json);
}
static void start_link(void) {
  now = 0;
  aborted = inits = status_requests = 0;
  expected_report_topic = "device/SERIAL123/report";
  expected_request_topic = "device/SERIAL123/request";
  enqueue_result = 0;
  enqueue_delay_ms = 0;
  assert(printer_link_start() == ESP_OK);
  const printer_connection_config_t config = {.enabled = true,
                                             .ipv4 = "192.168.1.20",
                                             .serial = "SERIAL123",
                                             .access_code = "Secret"};
  assert(printer_link_configure(&config) == ESP_OK);
  printer_link_tick(now);
}
/* Fresh link subscribed at t=0, before the first report. */
static void start_connected(void) {
  start_link();
  connect_events();
}
/* Disconnect, then let the 1 s retry delay elapse so the link reconnects at t. */
static void reconnect_at(uint64_t t) {
  event(MQTT_EVENT_DISCONNECTED, NULL);
  tick_at(t - 1000);
  tick_at(t);
  connect_events();
}
static void refresh_at(uint64_t due) {
  const unsigned previous_requests = status_requests;
  const unsigned previous_clients = inits;
  tick_at(due - 1);
  assert(status().connected && status_requests == previous_requests);
  tick_at(due);
  assert(!status().connected);
  tick_at(due);
  tick_at(due + 1000);
  assert(inits == previous_clients + 1 && status_requests == previous_requests);
  connect_events();
  assert(status_requests == previous_requests + 1);
}

static void first_connect_subscribes_and_waits_for_state(void) {
  start_connected();
  assert(recorded.broker.address.port == 8883);
  assert(recorded.broker.address.transport == MQTT_TRANSPORT_OVER_SSL);
  assert(!strcmp(recorded.broker.address.hostname, "192.168.1.20"));
  assert(!strcmp(recorded.credentials.username, "bblp"));
  assert(strlen(recorded.credentials.client_id) == 23);
  assert(!strncmp(recorded.credentials.client_id, "p1s02163e102030", 15));
  assert(!strcmp(recorded.credentials.authentication.password, "Secret"));
  assert(recorded.broker.verification.certificate == printer_bambu_ca);
  assert(!recorded.broker.verification.skip_cert_common_name_check);
  assert(!strcmp(recorded.broker.verification.common_name, "SERIAL123"));
  assert(recorded.network.disable_auto_reconnect);
  assert(recorded.network.timeout_ms == 10000);
  printer_link_status_t s = status();
  assert(s.connected && !s.state_known && s.reconnects == 0);
  assert(status_requests == 1);
  report_state("PAUSE");
  printer_link_tick(now);
  s = status();
  assert(s.state_known && s.state == PRINTER_RUN_PAUSED && s.received_ms == now);
}
static void connect_timeout_retries(void) {
  start_link();
  tick_at(29999);
  assert(inits == 1 && aborted == 0 && !status().connected);
  tick_at(30000);
  assert(status().failure == PRINTER_LINK_FAILURE_TIMEOUT);
  tick_at(30001);
  assert(inits == 1 && aborted == 1 && !status().connected);
  tick_at(31001);
  assert(inits == 2);
  connect_events();
  assert(status().failure == PRINTER_LINK_FAILURE_NONE);
}
static void subscribe_timeout_retries(void) {
  subscription_reply = SUBSCRIBE_SILENT;
  start_link();
  event(MQTT_EVENT_CONNECTED, NULL);
  tick_at(2000);
  tick_at(16999);
  assert(inits == 1 && aborted == 0 && !status().connected);
  assert(status_requests == 0);
  tick_at(17000);
  assert(status().failure == PRINTER_LINK_FAILURE_SUBSCRIPTION);
  tick_at(17001);
  assert(inits == 1 && aborted == 1 && !status().connected);
  tick_at(18001);
  assert(inits == 2);
  subscription_reply = SUBSCRIBE_ACCEPT;
  connect_events();
}
static void rejected_subscription_retries_with_backoff(void) {
  subscription_reply = SUBSCRIBE_REJECT;
  start_link();
  event(MQTT_EVENT_CONNECTED, NULL);
  tick_at(0);
  assert(!status().connected);
  assert(status().failure == PRINTER_LINK_FAILURE_SUBSCRIPTION);
  tick_at(1);
  assert(aborted == 1 && inits == 1);
  tick_at(1001);
  assert(inits == 2);
  event(MQTT_EVENT_CONNECTED, NULL);
  tick_at(1001);
  tick_at(1002);
  assert(aborted == 2 && !status().connected);
  assert(status_requests == 0);
  tick_at(2002);
  assert(inits == 2);
  tick_at(3002);
  assert(inits == 3);
  subscription_reply = SUBSCRIBE_ACCEPT;
  connect_events();
}
static void client_id_uses_the_controller_address(void) {
  start_connected();
  char first_id[24];
  memcpy(first_id, recorded.credentials.client_id, sizeof(first_id));
  station_mac[5] = 0x31;
  reconnect_at(11000);
  assert(strncmp(first_id, recorded.credentials.client_id, 15) != 0);
  assert(!strncmp(recorded.credentials.client_id, "p1s02163e102031", 15));
}
static void known_state_keeps_receiving_deltas(void) {
  start_connected();
  report_state("RUNNING");
  for (uint64_t t = 1000; t <= 600000; t += 1000) {
    tick_at(t);
    if (t % 20000 == 0)
      event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"mc_percent\":5}}");
  }
  assert(status().state_known && status().state == PRINTER_RUN_RUNNING);
  assert(aborted == 0 && status_requests == 2); /* One extra full report for the missing job ID. */
}
static void reconnect_waits_for_print_state(void) {
  start_connected();
  report_job("RUNNING", "17001");
  printer_link_tick(now);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  reconnect_at(3000);
  now = 3100;
  event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"mc_percent\":5}}");
  tick_at(now);
  link = status();
  assert(link.connected && !link.state_known && link.received_ms == now);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));

  now = 3200;
  report_job("RUNNING", "17001");
  tick_at(now);
  link = status();
  assert(link.state_known && link.state == PRINTER_RUN_RUNNING);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));
}

static void reconnect_distinguishes_jobs_with_the_same_filename(void) {
  start_connected();
  now = 1000;
  report_job("RUNNING", "17001");
  tick_at(now);
  printer_link_status_t link = status();
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(link.job_id_current && printer_monitor_start(&monitor, &link, now));

  reconnect_at(302000);
  report_job("PREPARE", "17001"); /* This can be left over from the previous job. */
  link = status();
  assert(link.state_known && !link.job_id_current && !strcmp(link.job_id, "17001"));
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED && !printer_monitor_heat_allowed(&monitor));

  ++now;
  report_job("RUNNING", "0");
  link = status();
  assert(link.state_known && !link.job_id_current && !strcmp(link.job_id, "17001"));
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED && !printer_monitor_heat_allowed(&monitor));

  ++now;
  event(MQTT_EVENT_DATA, "{\"print\":{\"subtask_id\":\"17001\"}}");
  link = status();
  assert(link.job_id_current);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));

  reconnect_at(605000);
  report_job("RUNNING", "17002");
  report_job("RUNNING", "17001"); /* A later report can hide the job change before a poll. */
  link = status();
  assert(link.state_known && link.job_id_current && !link.completed_prints && link.last_job_change_from_report > 0);
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_OFF && monitor.last_end == PRINTER_MONITOR_END_JOB_CHANGED);
  assert(printer_monitor_end_disables_heating(monitor.last_end));
}

static printer_monitor_status_t start_watch_before_job_id(void) {
  start_connected();
  now = 1000;
  report_job("RUNNING", "17001");
  reconnect_at(3000);
  ++now;
  report_state("RUNNING");
  const printer_link_status_t link = status();
  assert(link.state_known && !link.job_id_current && !strcmp(link.job_id, "17001"));
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(printer_monitor_start(&monitor, &link, now));
  assert(printer_monitor_heat_allowed(&monitor));
  return monitor;
}

static void fresh_watch_accepts_first_job_id_after_reconnect(void) {
  printer_monitor_status_t monitor = start_watch_before_job_id();
  ++now;
  report_job("RUNNING", "17002");
  printer_link_status_t link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));
  assert(!strcmp(monitor.job_id, "17002"));
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WATCHING);

  ++now;
  report_job("RUNNING", "17003");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.last_end == PRINTER_MONITOR_END_JOB_CHANGED);
  assert(printer_monitor_end_disables_heating(monitor.last_end));
}

static void fresh_watch_detects_job_change_hidden_by_a_burst(void) {
  printer_monitor_status_t monitor = start_watch_before_job_id();
  ++now;
  report_job("RUNNING", "17001");
  report_job("RUNNING", "17002");
  report_job("RUNNING", "17001");
  const printer_link_status_t link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.last_end == PRINTER_MONITOR_END_JOB_CHANGED);
  assert(printer_monitor_end_disables_heating(monitor.last_end));
}

static void fresh_watch_checks_when_a_cached_id_was_confirmed(bool confirmed_before_loss) {
  printer_monitor_status_t monitor = start_watch_before_job_id();
  ++now;
  if (confirmed_before_loss)
    report_job("RUNNING", "17001");
  report_state("UNKNOWN");
  report_job("RUNNING", "17001");
  const printer_link_status_t link = status();
  assert(link.state_known && link.job_id_current);
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WATCHING);
  assert(printer_monitor_heat_allowed(&monitor) == confirmed_before_loss);
  assert(monitor.hold == (confirmed_before_loss ? PRINTER_HOLD_NONE : PRINTER_HOLD_JOB_UNVERIFIED));
}

static void report_without_state_updates_received(void) {
  start_connected();
  report_state("RUNNING");
  tick_at(1000);
  now = 5000;
  event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"mc_percent\":7}}");
  printer_link_tick(now);
  const printer_link_status_t s = status();
  assert(s.received_ms == 5000 && s.state_known && s.state == PRINTER_RUN_RUNNING);
}
static void malformed_report_reconnects(void) {
  start_connected();
  report_job("RUNNING", "17001");
  tick_at(1000);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"gcode_state\":\"RUN");
  assert(status().connected && !status().state_known);
  tick_at(2000);
  link = status();
  assert(!link.state_known && !link.connected);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));

  tick_at(2001);
  tick_at(3001);
  assert(inits == 2 && aborted == 1 && status_requests == 1);
  connect_events();
  assert(!status().state_known && status_requests == 1);
  tick_at(30000);
  assert(status_requests == 2 && !status().state_known);
  now = 30100;
  report_job("RUNNING", "17001");
  tick_at(now);
  link = status();
  assert(link.state_known);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));

  esp_mqtt_event_t oversized = {
      .client = &client, .topic = "device/SERIAL123/report",
      .topic_len = (int)strlen("device/SERIAL123/report"),
      .data = "{", .data_len = 1, .total_data_len = PRINTER_REPORT_MAX + 1,
  };
  mqtt_handler(mqtt_arg, "MQTT", MQTT_EVENT_DATA, &oversized);
  link = status();
  assert(link.connected && !link.state_known);
}
static void report_burst_never_reconnects(void) {
  start_connected();
  for (unsigned i = 0; i < 200; ++i) {
    if (i == 199)
      report_state("FINISH");
    else if (i % 2)
      report_state("RUNNING");
    else
      event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"layer_num\":3}}");
  }
  printer_link_tick(now);
  const printer_link_status_t s = status();
  assert(s.state_known && s.state == PRINTER_RUN_FINISHED);
  assert(aborted == 0 && inits == 1 && s.connected);
}
static void monitor_observes_completion_burst(const char *scenario) {
  start_connected();
  report_state(!strcmp(scenario, "waiting_burst") ? "FINISH" : "RUNNING");
  tick_at(1000);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));

  now = 2000;
  report_state("RUNNING");
  report_state("FINISH");
  if (!strcmp(scenario, "watching_burst"))
    report_state("RUNNING");
  else if (!strcmp(scenario, "completed_unknown"))
    event(MQTT_EVENT_DATA, "{malformed");
  else if (!strcmp(scenario, "completed_reconnect")) {
    reconnect_at(4000);
    report_state("RUNNING");
  }
  printer_link_tick(now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_OFF);
  assert(monitor.last_end == PRINTER_MONITOR_END_FINISHED);
  assert(!printer_monitor_heat_allowed(&monitor));
  assert(printer_monitor_end_disables_heating(monitor.last_end));
}
static void monitor_retains_start_when_latest_state_is_lost(const char *scenario) {
  const bool disconnected = !strcmp(scenario, "started_disconnect");
  const bool malformed = !strcmp(scenario, "started_malformed");
  start_connected();
  report_state("FINISH");
  tick_at(1000);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  assert(monitor.phase == PRINTER_MONITOR_WAITING);

  /* The start arrives just before the no-print deadline, then is hidden
   * before the coordinator can observe it. */
  now = 3600000;
  report_state(disconnected ? "RUNNING" : malformed ? "PAUSE" : "PREPARE");
  if (disconnected)
    event(MQTT_EVENT_DISCONNECTED, NULL);
  else if (malformed)
    event(MQTT_EVENT_DATA, "{malformed");
  else
    report_state("UNKNOWN");
  printer_link_tick(now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(!printer_monitor_heat_allowed(&monitor));
  assert(monitor.hold == PRINTER_HOLD_DISCONNECTED);
  printer_link_tick(now);

  now = 3601000;
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WATCHING);
  assert(monitor.last_end == PRINTER_MONITOR_END_NONE);
  assert(!printer_monitor_heat_allowed(&monitor));

  printer_link_tick(now);
  connect_events();
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WATCHING);
  assert(monitor.hold == PRINTER_HOLD_UNKNOWN);
  assert(!printer_monitor_heat_allowed(&monitor));
  now = 3602000;
  report_job("RUNNING", "17001");
  printer_link_tick(now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WATCHING);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED && !printer_monitor_heat_allowed(&monitor));

  now = 3603000;
  report_state("FINISH");
  printer_link_tick(now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_OFF);
  assert(monitor.last_end == PRINTER_MONITOR_END_FINISHED);
  assert(printer_monitor_end_disables_heating(monitor.last_end));
}
static void monitor_requires_original_job_after_hidden_state_loss(bool silent) {
  start_connected();
  now = 1000;
  report_state("RUNNING");
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  assert(printer_monitor_heat_allowed(&monitor));

  if (silent) {
    now += PRINTER_REPORT_SILENCE_MS;
  } else {
    ++now;
    report_state("UNKNOWN");
  }
  ++now;
  if (silent)
    report_job("RUNNING", "17001");
  else
    report_state("RUNNING");
  link = status();
  assert(link.connected && link.state_known);
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED && monitor.permit_until_ms == 0);

  ++now;
  report_job("RUNNING", "17001");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED && monitor.permit_until_ms == 0);
}
static void waiting_monitor_keeps_job_id_observed_before_state_loss(void) {
  start_connected();
  now = 1000;
  report_state("IDLE");
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  assert(monitor.phase == PRINTER_MONITOR_WAITING);

  now = 2000;
  report_job("RUNNING", "17001");
  report_state("UNKNOWN");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WATCHING);
  assert(!strcmp(monitor.job_id, "17001"));

  reconnect_at(3000);
  report_state("RUNNING");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED && monitor.permit_until_ms == 0);

  report_job("RUNNING", "17001");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor) && monitor.permit_until_ms > now);
}
static void prior_completion_does_not_end_new_monitor(void) {
  start_connected();
  report_state("RUNNING");
  report_state("FINISH");
  tick_at(1000);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  assert(monitor.phase == PRINTER_MONITOR_WAITING);
  report_state("FINISH");
  tick_at(2000);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WAITING);
  assert(printer_monitor_heat_allowed(&monitor));

  event(MQTT_EVENT_DISCONNECTED, NULL);
  tick_at(3000);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WAITING);
  assert(printer_monitor_heat_allowed(&monitor));
  tick_at(4000);
  connect_events();
  report_state("FINISH");
  printer_link_tick(now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WAITING);
  assert(printer_monitor_heat_allowed(&monitor));
  report_state("RUNNING");
  report_state("FAILED");
  tick_at(5000);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_OFF);
  assert(monitor.last_end == PRINTER_MONITOR_END_FAILED);
}
static void unrecognized_state_waits_for_known_report(void) {
  start_connected();
  report_job("RUNNING", "17001");
  tick_at(1000);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));

  now = 2000;
  report_state("UNKNOWN");
  link = status();
  assert(link.connected && !link.state_known && link.state == PRINTER_RUN_UNKNOWN);
  tick_at(now);
  link = status();
  assert(!link.connected);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));

  tick_at(2001);
  tick_at(3001);
  connect_events();
  now = 3100;
  report_job("RUNNING", "17001");
  tick_at(now);
  link = status();
  assert(link.state_known && link.state == PRINTER_RUN_RUNNING);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));

  now = 4000;
  report_state("PAUSE");
  event(MQTT_EVENT_DISCONNECTED, NULL);
  tick_at(now);
  link = status();
  assert(!link.connected && !link.state_known && link.last_known_state == PRINTER_RUN_PAUSED);
  printer_monitor_step(&monitor, &link, now);
  assert(!printer_monitor_heat_allowed(&monitor));
}
static void pending_completion_before_start_is_historical(void) {
  start_connected();
  report_state("FINISH");
  tick_at(1000);
  now = 2000;
  report_state("RUNNING");
  report_state("FINISH");
  /* Start before the worker has drained the two reports above. */
  printer_link_status_t link = status();
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(printer_monitor_start(&monitor, &link, now));
  tick_at(2100);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_WAITING);
  assert(printer_monitor_heat_allowed(&monitor));
}
static void reconnect_counter(void) {
  start_connected();
  reconnect_at(10000);
  reconnect_at(20000);
  assert(status().reconnects == 2 && inits == 3);
}
static void disconnect_clears_state(void) {
  start_connected();
  report_state("RUNNING");
  printer_link_tick(now);
  event(MQTT_EVENT_DISCONNECTED, NULL);
  report_state("FINISH");
  printer_link_status_t s = status();
  assert(!s.connected && !s.state_known && s.state == PRINTER_RUN_UNKNOWN);
  assert(s.last_known_state == PRINTER_RUN_RUNNING);
  assert(s.completed_prints == 0);
  printer_link_tick(now);
  s = status();
  assert(!s.connected && !s.state_known && s.received_ms == 0);
  assert(s.last_known_state == PRINTER_RUN_RUNNING);
}
static void report_silence_requires_fresh_state(bool late_delta) {
  start_connected();
  now = 1000;
  report_job(late_delta ? "RUNNING" : "PREPARE", "17001");
  tick_at(now);
  printer_link_status_t link = status();
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(printer_monitor_start(&monitor, &link, now));
  const uint64_t cutoff = now + PRINTER_REPORT_SILENCE_MS;
  const unsigned requests = status_requests;
  now = cutoff - 1;
  link = status();
  assert(link.connected && link.state_known);
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.permit_until_ms == cutoff);

  now = cutoff;
  const char *delta = "{\"print\":{\"mc_percent\":70}}";
  if (late_delta)
    event(MQTT_EVENT_DATA, delta); /* The worker has yet to see the cutoff. */
  link = status();
  assert(link.connected && !link.state_known && link.state == PRINTER_RUN_UNKNOWN);
  printer_monitor_step(&monitor, &link, now);
  assert(!printer_monitor_heat_allowed(&monitor) && monitor.permit_until_ms == 0);

  tick_at(now);
  assert(!status().connected);
  tick_at(now);
  tick_at(now + 1000);
  connect_events();
  assert(status_requests == requests + 1);
  event(MQTT_EVENT_DATA, delta);
  link = status();
  assert(link.connected && !link.state_known);
  printer_monitor_step(&monitor, &link, now);
  assert(!printer_monitor_heat_allowed(&monitor));

  report_job("RUNNING", "17001");
  link = status();
  assert(link.connected && link.state_known && link.state == PRINTER_RUN_RUNNING);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor) == late_delta);
  if (!late_delta) assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED);
}
static void unknown_state_requests_status_after_reconnect(void) {
  start_connected();
  now = 100;
  report_state("RUNNING");
  tick_at(now);
  reconnect_at(4000);
  assert(status().connected && !status().state_known);
  tick_at(29999);
  assert(status_requests == 1);
  tick_at(30000);
  assert(status_requests == 2);

  now = 30250;
  event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"msg\":0,"
                         "\"gcode_state\":\"RUNNING\",\"mc_percent\":41}}");
  tick_at(now);
  assert(status().state_known && status().state == PRINTER_RUN_RUNNING);

  reconnect_at(60000);
  assert(status().connected && !status().state_known && status_requests == 3);
}
static void deliver_pause_before_reconnect(void) {
  report_state("PAUSE");
}
static void deliver_completion_during_stop(void) {
  report_state("FINISH");
}
static void reconnect_preserves_print_history_until_stop(void) {
  start_connected();
  now = 100;
  report_state("RUNNING");
  tick_at(now);
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  now = 200;
  report_state("UNKNOWN");

  /* The first release applies pending settings. The second releases the
   * mailbox after reading the report and deciding whether to reconnect. */
  host_after_semaphore_releases(2, deliver_pause_before_reconnect);
  tick_at(now);
  link = status();
  assert(!link.connected && !link.state_known);
  assert(link.last_known_state == PRINTER_RUN_PAUSED);
  printer_monitor_step(&monitor, &link, now);
  assert(!printer_monitor_heat_allowed(&monitor));

  mqtt_stopping = deliver_completion_during_stop;
  tick_at(201);
  mqtt_stopping = NULL;
  assert(status().completed_prints == monitor.completed_prints_at_start + 1);
  tick_at(1201);
  connect_events();
  report_state("RUNNING");
  link = status();
  assert(link.state_known && link.state == PRINTER_RUN_RUNNING);
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.phase == PRINTER_MONITOR_OFF);
  assert(monitor.last_end == PRINTER_MONITOR_END_FINISHED);
}
static void unknown_state_retries_with_increasing_delays(void) {
  start_connected();
  now = 1000;
  event(MQTT_EVENT_DATA, "{\"print\":{\"command\":\"push_status\",\"mc_percent\":5}}");
  tick_at(now);
  assert(!status().state_known);
  uint64_t last_request = 0;
  for (uint64_t delay = 30000; delay <= 300000; delay += 15000) {
    refresh_at(last_request + delay);
    last_request = now;
  }
  refresh_at(last_request + 300000);
  last_request = now;

  now += 100;
  report_state("RUNNING");
  tick_at(now);
  assert(status().state_known);
  const unsigned previous_requests = status_requests;
  reconnect_at(now + 2000);
  tick_at(last_request + 29999);
  assert(status_requests == previous_requests);
  tick_at(last_request + 30000);
  assert(status_requests == previous_requests + 1);
}
static void accepted_state_resets_backoff_across_disconnect(void) {
  start_connected();
  refresh_at(30000);
  const uint64_t last_request = now;
  const unsigned previous_requests = status_requests;

  now += 100;
  report_state("RUNNING");
  const printer_link_status_t link = status();
  assert(link.connected && link.state_known && link.state == PRINTER_RUN_RUNNING);
  /* Disconnect before the link worker has polled the recovered state. */
  reconnect_at(now + 2000);
  tick_at(last_request + 29999);
  assert(status_requests == previous_requests);
  tick_at(last_request + 30000);
  assert(status_requests == previous_requests + 1);
}
static void failed_status_request_respects_cooldown(void) {
  start_link();
  enqueue_result = -2;
  enqueue_delay_ms = 25;
  connect_events();
  assert(status_requests == 1);
  assert(status().connected && aborted == 0);
  enqueue_result = 0;
  enqueue_delay_ms = 0;
  refresh_at(30025);
}
static void failed_job_id_request_retries_on_the_same_connection(void) {
  start_connected();
  now = 1000;
  report_job("RUNNING", "17001");
  tick_at(now);
  printer_link_status_t link = status();
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(link.job_id_current && printer_monitor_start(&monitor, &link, now));

  reconnect_at(12000);
  report_state("RUNNING");
  tick_at(now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED);

  const unsigned previous_requests = status_requests;
  const unsigned previous_clients = inits;
  enqueue_result = -2;
  tick_at(30000);
  assert(status_requests == previous_requests + 1);

  enqueue_result = 0;
  tick_at(45000);
  report_state("RUNNING");
  tick_at(59999);
  assert(status_requests == previous_requests + 1);
  tick_at(60000);
  assert(status_requests == previous_requests + 2);
  tick_at(90000);
  assert(status_requests == previous_requests + 2 && inits == previous_clients);

  report_job("RUNNING", "17001");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));
}
static void new_printer_gets_new_status_backoff(void) {
  start_connected();
  refresh_at(30000);
  const unsigned previous_requests = status_requests;
  const uint64_t configured_at = now + 1;
  const printer_connection_config_t replacement = {.enabled = true,
                                                  .ipv4 = "192.168.1.21",
                                                  .serial = "SERIAL456",
                                                  .access_code = "Secret"};
  assert(printer_link_configure(&replacement) == ESP_OK);
  expected_report_topic = "device/SERIAL456/report";
  expected_request_topic = "device/SERIAL456/request";
  tick_at(configured_at);
  tick_at(configured_at + 1000);
  assert(status_requests == previous_requests);
  connect_events();
  assert(status_requests == previous_requests + 1 && !status().state_known);
  refresh_at(now + 30000);
}
static void mqtt_transport_error_reconnects(void) {
  start_connected();
  event(MQTT_EVENT_ERROR, NULL);
  assert(!status().connected);
  assert(status().failure == PRINTER_LINK_FAILURE_CONNECTION);
  tick_at(100);
  tick_at(1100);
  assert(aborted == 1 && inits == 2 && status_requests == 1);
  connect_events();
  assert(status().failure == PRINTER_LINK_FAILURE_NONE);
  tick_at(30000);
  assert(status_requests == 2);

  esp_mqtt_error_codes_t error = {.error_type = MQTT_ERROR_TYPE_CONNECTION_REFUSED,
                                 .connect_return_code = MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED};
  esp_mqtt_event_t failure = {.client = &client, .error_handle = &error};
  mqtt_handler(mqtt_arg, "MQTT", MQTT_EVENT_ERROR, &failure);
  event(MQTT_EVENT_DISCONNECTED, NULL);
  assert(!status().connected && status().failure == PRINTER_LINK_FAILURE_LOGIN);
  tick_at(30100);
  tick_at(31100);
  assert(!status().connected && status().failure == PRINTER_LINK_FAILURE_LOGIN);
  connect_events();
  assert(status().failure == PRINTER_LINK_FAILURE_NONE);

  error = (esp_mqtt_error_codes_t) {.error_type = MQTT_ERROR_TYPE_TCP_TRANSPORT, .esp_tls_cert_verify_flags = 1};
  mqtt_handler(mqtt_arg, "MQTT", MQTT_EVENT_ERROR, &failure);
  assert(!status().connected && status().failure == PRINTER_LINK_FAILURE_CERTIFICATE);
}
static void remaining_time_is_preserved_until_state_recovers(void) {
  start_connected();
  now = 1000;
  event(MQTT_EVENT_DATA, "{\"print\":{\"gcode_state\":\"RUNNING\",\"mc_remaining_time\":7}}");
  tick_at(now);
  assert(status().has_estimated_finish && status().estimated_finish_ms == 421000);
  now = 2000;
  event(MQTT_EVENT_DATA, "{\"print\":{\"mc_remaining_time\":1}}");
  tick_at(now);
  printer_link_status_t link = status();
  assert(link.state_known && link.has_estimated_finish && link.estimated_finish_ms == 62000);

  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(printer_monitor_start(&monitor, &link, now));
  reconnect_at(4000);
  now = 4100;
  event(MQTT_EVENT_DATA, "{\"print\":{\"mc_remaining_time\":100}}");
  tick_at(now);
  link = status();
  assert(link.connected && !link.state_known);
  assert(link.has_estimated_finish && link.estimated_finish_ms == 62000);
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor) && monitor.recovery_until_ms == 62000);

  now = 4200;
  report_state("PAUSE");
  tick_at(now);
  link = status();
  assert(link.state_known && !link.has_estimated_finish);
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.hold == PRINTER_HOLD_PAUSED && monitor.permit_until_ms == 0);
}
static void monitor_checks_wait_deadline_against_start_report(bool in_time) {
  start_connected();
  now = 1000;
  report_state("IDLE");
  const uint64_t deadline = now + PRINTER_MONITOR_WAIT_MS;
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  assert(monitor.phase == PRINTER_MONITOR_WAITING);

  now = deadline - 50;
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.permit_until_ms == deadline);

  const uint64_t first_active_report = in_time ? deadline - 1 : deadline + 1;
  now = first_active_report;
  report_job("RUNNING", "17001");
  now = deadline + 2;
  report_state("RUNNING");
  link = status();
  assert(link.last_started_ms == first_active_report && link.received_ms == now);
  printer_monitor_step(&monitor, &link, now);
  if (in_time) {
    assert(monitor.phase == PRINTER_MONITOR_WATCHING && monitor.permit_until_ms > now);
  } else {
    assert(monitor.last_end == PRINTER_MONITOR_END_NO_PRINT);
    assert(monitor.phase == PRINTER_MONITOR_OFF && monitor.permit_until_ms == 0);
  }
}
static void monitor_uses_estimate_at_first_state_loss(bool original_has_id, const char *identity_loss) {
  start_connected();
  now = 1000;
  event(MQTT_EVENT_DATA, original_has_id
      ? "{\"print\":{\"gcode_state\":\"RUNNING\",\"subtask_id\":\"17001\",\"mc_remaining_time\":1}}"
      : "{\"print\":{\"gcode_state\":\"RUNNING\",\"mc_remaining_time\":1}}");
  const uint64_t original_finish = now + 60000;

  now = original_finish - 100;
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  printer_link_status_t link = status();
  assert(printer_monitor_start(&monitor, &link, now));
  assert(monitor.permit_until_ms > original_finish);

  /* The monitor sees only the last report in this burst. */
  ++now;
  if (identity_loss) {
    event(MQTT_EVENT_DATA, identity_loss);
  } else {
    report_state("UNKNOWN");
    ++now;
    event(MQTT_EVENT_DATA, original_has_id
        ? "{\"print\":{\"gcode_state\":\"RUNNING\",\"mc_remaining_time\":10}}"
        : "{\"print\":{\"gcode_state\":\"RUNNING\",\"subtask_id\":\"17001\",\"mc_remaining_time\":10}}");
  }
  ++now;
  report_state("UNKNOWN");
  now = original_finish;
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(monitor.recovery_until_ms == original_finish);
  assert(!printer_monitor_heat_allowed(&monitor) && monitor.permit_until_ms == 0);

  now += 100;
  event(MQTT_EVENT_DATA,
        "{\"print\":{\"gcode_state\":\"RUNNING\",\"subtask_id\":\"17001\",\"mc_remaining_time\":2}}");
  const uint64_t updated_finish = now + 120000;
  link = status();
  printer_monitor_step(&monitor, &link, now);
  if (!original_has_id) {
    /* The first ID after loss cannot verify the original watch. */
    assert(monitor.hold == PRINTER_HOLD_JOB_UNVERIFIED);
    printer_monitor_stop(&monitor, PRINTER_MONITOR_END_STOPPED);
    assert(printer_monitor_start(&monitor, &link, now));
  }
  assert(printer_monitor_heat_allowed(&monitor));

  ++now;
  report_state("UNKNOWN");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));
  assert(monitor.recovery_until_ms == updated_finish);
}
static void monitor_holds_when_the_first_loss_is_overwritten(void) {
  start_connected();
  now = 1000;
  report_job("RUNNING", "17001");
  printer_link_status_t link = status();
  printer_monitor_status_t monitor;
  printer_monitor_init(&monitor);
  assert(printer_monitor_start(&monitor, &link, now));

  for (unsigned i = 0; i < PRINTER_JOB_LOSS_HISTORY; ++i) {
    ++now;
    report_state("UNKNOWN");
    ++now;
    report_state("RUNNING");
  }
  ++now;
  report_state("UNKNOWN");
  assert(monitor.permit_until_ms > now);
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(!printer_monitor_heat_allowed(&monitor) && monitor.permit_until_ms == 0);

  ++now;
  report_job("RUNNING", "17001");
  link = status();
  printer_monitor_step(&monitor, &link, now);
  assert(printer_monitor_heat_allowed(&monitor));
}
static void network_event(int32_t id) {
  start_connected();
  report_state("RUNNING");
  printer_link_tick(now);
  assert(ip_handler && (ip_event_id == ESP_EVENT_ANY_ID || ip_event_id == id));
  ip_handler(ip_arg, IP_EVENT, id, NULL);
  if (id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
    assert(status().connected);
  } else {
    assert(!status().connected);
    const unsigned previous_clients = inits;
    printer_link_tick(now);
    assert(!status().state_known);
    if (id == IP_EVENT_STA_GOT_IP)
      assert(inits == previous_clients + 1);
  }
}
int main(int argc, char **argv) {
  if (argc == 2) {
    if (!strcmp(argv[1], "network_ap"))
      network_event(IP_EVENT_ASSIGNED_IP_TO_CLIENT);
    else if (!strcmp(argv[1], "network_got_ip"))
      network_event(IP_EVENT_STA_GOT_IP);
    else if (!strcmp(argv[1], "network_lost_ip"))
      network_event(IP_EVENT_STA_LOST_IP);
    else if (!strcmp(argv[1], "first_connect"))
      first_connect_subscribes_and_waits_for_state();
    else if (!strcmp(argv[1], "connect_timeout"))
      connect_timeout_retries();
    else if (!strcmp(argv[1], "subscribe_timeout"))
      subscribe_timeout_retries();
    else if (!strcmp(argv[1], "subscribe_rejected"))
      rejected_subscription_retries_with_backoff();
    else if (!strcmp(argv[1], "client_id"))
      client_id_uses_the_controller_address();
    else if (!strcmp(argv[1], "known_state"))
      known_state_keeps_receiving_deltas();
    else if (!strcmp(argv[1], "reconnect_waits_for_report"))
      reconnect_waits_for_print_state();
    else if (!strcmp(argv[1], "reconnect_job_id"))
      reconnect_distinguishes_jobs_with_the_same_filename();
    else if (!strcmp(argv[1], "fresh_watch_job_id"))
      fresh_watch_accepts_first_job_id_after_reconnect();
    else if (!strcmp(argv[1], "fresh_watch_hidden_job_change"))
      fresh_watch_detects_job_change_hidden_by_a_burst();
    else if (!strcmp(argv[1], "fresh_watch_job_id_before_loss") || !strcmp(argv[1], "fresh_watch_job_id_after_loss"))
      fresh_watch_checks_when_a_cached_id_was_confirmed(!strcmp(argv[1], "fresh_watch_job_id_before_loss"));
    else if (!strcmp(argv[1], "report_without_state"))
      report_without_state_updates_received();
    else if (!strcmp(argv[1], "malformed"))
      malformed_report_reconnects();
    else if (!strcmp(argv[1], "burst"))
      report_burst_never_reconnects();
    else if (!strcmp(argv[1], "waiting_burst") ||
             !strcmp(argv[1], "watching_burst") ||
             !strcmp(argv[1], "completed_unknown") ||
             !strcmp(argv[1], "completed_reconnect"))
      monitor_observes_completion_burst(argv[1]);
    else if (!strcmp(argv[1], "started_disconnect") ||
             !strcmp(argv[1], "started_unknown") ||
             !strcmp(argv[1], "started_malformed"))
      monitor_retains_start_when_latest_state_is_lost(argv[1]);
    else if (!strcmp(argv[1], "hidden_unknown") || !strcmp(argv[1], "hidden_report_silence"))
      monitor_requires_original_job_after_hidden_state_loss(!strcmp(argv[1], "hidden_report_silence"));
    else if (!strcmp(argv[1], "waiting_job_id_recovery"))
      waiting_monitor_keeps_job_id_observed_before_state_loss();
    else if (!strcmp(argv[1], "prior_completion"))
      prior_completion_does_not_end_new_monitor();
    else if (!strcmp(argv[1], "pending_completion"))
      pending_completion_before_start_is_historical();
    else if (!strcmp(argv[1], "unknown_recovery"))
      unrecognized_state_waits_for_known_report();
    else if (!strcmp(argv[1], "reconnect_counter"))
      reconnect_counter();
    else if (!strcmp(argv[1], "disconnect"))
      disconnect_clears_state();
    else if (!strcmp(argv[1], "report_silence") || !strcmp(argv[1], "late_delta"))
      report_silence_requires_fresh_state(!strcmp(argv[1], "late_delta"));
    else if (!strcmp(argv[1], "pushall_reconnect"))
      unknown_state_requests_status_after_reconnect();
    else if (!strcmp(argv[1], "recovery_report_during_reconnect"))
      reconnect_preserves_print_history_until_stop();
    else if (!strcmp(argv[1], "pushall_backoff"))
      unknown_state_retries_with_increasing_delays();
    else if (!strcmp(argv[1], "pushall_backoff_after_disconnect"))
      accepted_state_resets_backoff_across_disconnect();
    else if (!strcmp(argv[1], "pushall_queue_failure"))
      failed_status_request_respects_cooldown();
    else if (!strcmp(argv[1], "pushall_job_id_queue_failure"))
      failed_job_id_request_retries_on_the_same_connection();
    else if (!strcmp(argv[1], "pushall_new_printer"))
      new_printer_gets_new_status_backoff();
    else if (!strcmp(argv[1], "mqtt_error"))
      mqtt_transport_error_reconnects();
    else if (!strcmp(argv[1], "remaining_time"))
      remaining_time_is_preserved_until_state_recovers();
    else if (!strcmp(argv[1], "wait_start_before_deadline") ||
             !strcmp(argv[1], "wait_start_after_deadline"))
      monitor_checks_wait_deadline_against_start_report(!strcmp(argv[1], "wait_start_before_deadline"));
    else if (!strcmp(argv[1], "remaining_time_loss_burst") ||
             !strcmp(argv[1], "remaining_time_loss_before_id"))
      monitor_uses_estimate_at_first_state_loss(!strcmp(argv[1], "remaining_time_loss_burst"), NULL);
    else if (!strcmp(argv[1], "remaining_time_loss_missing_id"))
      monitor_uses_estimate_at_first_state_loss(true,
          "{\"print\":{\"gcode_state\":\"RUNNING\",\"subtask_id\":\"0\",\"mc_remaining_time\":10}}");
    else if (!strcmp(argv[1], "remaining_time_loss_prepare"))
      monitor_uses_estimate_at_first_state_loss(true,
          "{\"print\":{\"gcode_state\":\"PREPARE\",\"subtask_id\":\"17001\"}}");
    else if (!strcmp(argv[1], "remaining_time_loss_history"))
      monitor_holds_when_the_first_loss_is_overwritten();
    else
      assert(!"unknown printer link case");
    puts("printer_link: PASS");
    return 0;
  }
  assert(!"pass a case name");
  return 1;
}
