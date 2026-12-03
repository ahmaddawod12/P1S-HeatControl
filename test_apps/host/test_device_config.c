#include "device_config.h"
#include "nvs.h"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Only replace the external flash boundary; exercise the real record codec,
 * validation, seed precedence and failure propagation. */
typedef struct {
  char key[16];
  unsigned char bytes[sizeof(device_firebase_session_t) + 4];
  size_t size;
} record_t;
static record_t records[6], pending;
static char erase_key[16];
static esp_err_t init_result, commit_result;

esp_err_t nvs_flash_init_partition(const char *label) {
  assert(strcmp(label, "device_cfg") == 0);
  return init_result;
}
esp_err_t nvs_open_from_partition(const char *p, const char *ns,
                                  nvs_open_mode_t m, nvs_handle_t *h) {
  assert(strcmp(p, "device_cfg") == 0);
  assert(strcmp(ns, "p1s_device_v1") == 0);
  *h = m + 1;
  return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out,
                       size_t *size) {
  (void)h;
  for (unsigned i = 0; i < 6; ++i)
    if (strcmp(records[i].key, key) == 0) {
      if (out && *size < records[i].size)
        return ESP_ERR_NVS_INVALID_LENGTH;
      if (out)
        memcpy(out, records[i].bytes, records[i].size);
      *size = records[i].size;
      return ESP_OK;
    }
  return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value,
                       size_t size) {
  assert(h == NVS_READWRITE + 1);
  assert(size <= sizeof(pending.bytes));
  strcpy(pending.key, key);
  memcpy(pending.bytes, value, size);
  pending.size = size;
  return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
  (void)h;
  for (unsigned i = 0; i < 6; i++)
    if (!strcmp(records[i].key, key)) {
      strcpy(erase_key, key);
      return ESP_OK;
    }
  return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_commit(nvs_handle_t h) {
  (void)h;
  if (commit_result != ESP_OK)
    return commit_result;
  if (erase_key[0]) {
    for (unsigned i = 0; i < 6; i++)
      if (!strcmp(records[i].key, erase_key))
        memset(&records[i], 0, sizeof(records[i]));
    return ESP_OK;
  }
  for (unsigned i = 0; i < 6; ++i)
    if (records[i].key[0] == 0 || strcmp(records[i].key, pending.key) == 0) {
      records[i] = pending;
      return ESP_OK;
    }
  return ESP_FAIL;
}
void nvs_close(nvs_handle_t h) {
  (void)h;
  memset(&pending, 0, sizeof(pending));
  erase_key[0] = 0;
}

static void test_firebase_session_survives_rotation_failure(void)
{
    memset(records, 0, sizeof(records));
    init_result = ESP_OK;
    commit_result = ESP_OK;
    device_firebase_session_t saved = {
        .database_url = "https://p1s-test.firebaseio.com",
        .uid = "test-controller",
        .refresh_token = "first-test-token",
    };
    device_firebase_session_t loaded = {0};
    assert(device_config_init() == ESP_OK);
    assert(device_config_load_firebase(&loaded) == ESP_ERR_NOT_FOUND);
    assert(device_config_save_firebase(&saved) == ESP_ERR_INVALID_ARG);
    memset(saved.recovery_key, 'a', sizeof(saved.recovery_key) - 1U);
    saved.pairing_provisional = true;
    assert(device_config_save_firebase(&saved) == ESP_ERR_INVALID_ARG);
    saved.pairing_pending = true;
    assert(device_config_save_firebase(&saved) == ESP_OK);
    --records[0].size;
    assert(device_config_load_firebase(&loaded) == ESP_ERR_INVALID_RESPONSE);
    ++records[0].size;
    assert(device_config_init() == ESP_OK);
    assert(device_config_load_firebase(&loaded) == ESP_OK);
    assert(loaded.pairing_pending && loaded.pairing_provisional);
    assert(strcmp(loaded.recovery_key, saved.recovery_key) == 0);
    assert(strcmp(loaded.database_url, saved.database_url) == 0 && strcmp(loaded.uid, saved.uid) == 0);
    strcpy(saved.refresh_token, "rotated-test-token");
    commit_result = ESP_FAIL;
    assert(device_config_save_firebase(&saved) == ESP_FAIL);
    assert(device_config_load_firebase(&loaded) == ESP_OK);
    assert(loaded.pairing_pending && strcmp(loaded.refresh_token, "first-test-token") == 0);
    assert(loaded.pairing_provisional && strcmp(loaded.recovery_key, saved.recovery_key) == 0);
    commit_result = ESP_OK;
    assert(device_config_save_firebase(&saved) == ESP_OK);
    assert(device_config_load_firebase(&loaded) == ESP_OK);
    assert(loaded.pairing_pending && strcmp(loaded.refresh_token, saved.refresh_token) == 0);
    saved.pairing_pending = false;
    saved.pairing_provisional = false;
    assert(device_config_save_firebase(&saved) == ESP_OK);
    assert(device_config_load_firebase(&loaded) == ESP_OK);
    assert(!loaded.pairing_pending && !loaded.pairing_provisional);
    assert(strcmp(loaded.refresh_token, saved.refresh_token) == 0);
    assert(strcmp(loaded.recovery_key, saved.recovery_key) == 0);
}

static void test_saved_wifi_wins_over_bootstrap(void)
{
    device_wifi_credentials_t saved = {.ssid="first-network", .password="first-password"};
    device_wifi_credentials_t changed = {.ssid="different-network", .password="different-password"}, loaded;
    assert(device_config_init() == ESP_OK);
    assert(device_config_seed_wifi(&saved) == ESP_OK);
    assert(device_config_seed_wifi(&changed) == ESP_OK);
    assert(device_config_init() == ESP_OK);
    assert(device_config_load_wifi(&loaded) == ESP_OK);
    assert(strcmp(loaded.ssid, "first-network") == 0);
    assert(strcmp(loaded.password, "first-password") == 0);
}
static void test_named_wifi_configuration(void)
{
    memset(records, 0, sizeof(records));
    assert(device_config_init() == ESP_OK);
    const device_wifi_credentials_t initial = {
        .ssid = "home", .password = "12345678", .controller_name = "left",
    };
    assert(device_config_save_wifi(&initial) == ESP_OK);
    assert(device_config_init() == ESP_OK);
    device_wifi_credentials_t loaded;
    assert(device_config_load_wifi(&loaded) == ESP_OK);
    assert(!strcmp(loaded.controller_name, "left") && !strcmp(loaded.password, "12345678"));
    commit_result = ESP_FAIL;
    strcpy(loaded.controller_name, "right");
    strcpy(loaded.ssid, "different");
    assert(device_config_save_wifi(&loaded) == ESP_FAIL);
    assert(device_config_load_wifi(&loaded) == ESP_OK);
    assert(!strcmp(loaded.controller_name, "left") && !strcmp(loaded.ssid, "home"));
    commit_result = ESP_OK;
    strcpy(loaded.controller_name, "-invalid");
    assert(device_config_save_wifi(&loaded) == ESP_ERR_INVALID_ARG);
    memset(loaded.controller_name, 'x', sizeof(loaded.controller_name));
    assert(device_config_save_wifi(&loaded) == ESP_ERR_INVALID_ARG);
    loaded.controller_name[0] = 0;
    assert(device_config_save_wifi(&loaded) == ESP_OK);
    assert(device_config_load_wifi(&loaded) == ESP_OK && !loaded.controller_name[0]);
    for (unsigned i=0; i<6; ++i) if (!strcmp(records[i].key,"wifi_v1")) {
        records[i].bytes[0]=3;
        const record_t before=records[i];
        assert(device_config_load_wifi(&loaded)==ESP_ERR_INVALID_RESPONSE);
        assert(device_config_save_wifi(&loaded)==ESP_ERR_INVALID_RESPONSE);
        assert(!memcmp(&before,&records[i],sizeof(before)));
    }
    memset(records, 0, sizeof(records));
}
static void test_empty_release_reuses_saved_wifi(void)
{
    device_wifi_credentials_t empty = {0}, loaded;
    assert(device_config_seed_wifi(&empty) == ESP_OK);
    assert(device_config_load_wifi(&loaded) == ESP_OK);
    assert(strcmp(loaded.ssid, "first-network") == 0);
}
static void test_attempt_record_does_not_change_wifi(void)
{
    firmware_attempt_t a = { .format = 1, .id = 7, .previous = "1.0.0",
        .candidate = "1.0.1", .phase = FIRMWARE_REBOOTING, .result = FIRMWARE_RESULT_NONE }, loaded;
    assert(device_config_save_attempt(&a) == ESP_OK);
    assert(device_config_load_attempt(&loaded) == ESP_OK);
    assert(loaded.id == 7 && strcmp(loaded.previous, "1.0.0") == 0);
    device_wifi_credentials_t wifi;
    assert(device_config_load_wifi(&wifi) == ESP_OK);
    assert(strcmp(wifi.ssid, "first-network") == 0);
    commit_result = ESP_FAIL;
    a.id = 8;
    assert(device_config_save_attempt(&a) == ESP_FAIL);
    assert(device_config_load_attempt(&loaded) == ESP_OK && loaded.id == 7);
    commit_result = ESP_OK;
}
static void test_bad_or_future_config_is_not_erased(void)
{
    records[0].bytes[0] = 3;
    const record_t before = records[0];
    device_wifi_credentials_t seed = {.ssid="replacement", .password="replacement-password"};
    assert(device_config_seed_wifi(&seed) != ESP_OK);
    assert(device_config_save_wifi(&seed) != ESP_OK);
    assert(memcmp(&before, &records[0], sizeof(before)) == 0);
    init_result = ESP_FAIL;
    assert(device_config_init() == ESP_FAIL);
    assert(memcmp(&before, &records[0], sizeof(before)) == 0);
}
static void test_wifi_replace_preserves_exact_bytes_and_failed_commit(void)
{
    device_wifi_credentials_t changed = {.ssid=" new \\\"network\\\" ", .password=" password\\with\\spaces "}, loaded;
    assert(device_config_save_wifi(&changed) == ESP_OK);
    assert(device_config_load_wifi(&loaded) == ESP_OK);
    assert(strcmp(loaded.ssid, changed.ssid) == 0);
    assert(strcmp(loaded.password, changed.password) == 0);
    firmware_attempt_t attempt = {.format=1,.id=9,.previous="1.0.4",.candidate="1.0.5"};
    assert(device_config_save_attempt(&attempt) == ESP_OK);
    device_wifi_credentials_t next = {.ssid="next", .password="next-password"};
    commit_result = ESP_FAIL;
    assert(device_config_save_wifi(&next) == ESP_FAIL);
    assert(device_config_load_wifi(&loaded) == ESP_OK);
    assert(strcmp(loaded.ssid, changed.ssid) == 0);
    commit_result = ESP_OK;
    next = (device_wifi_credentials_t){.ssid="first-network", .password="first-password"};
    assert(device_config_save_wifi(&next) == ESP_OK);
    assert(device_config_load_attempt(&attempt) == ESP_OK && attempt.id == 9);
    next = (device_wifi_credentials_t){0};
    assert(device_config_save_wifi(&next) == ESP_ERR_INVALID_ARG);
}
static void test_bootstrap_confirmation_requires_a_committed_record(void)
{
    const uint8_t image[DEVICE_BOOTSTRAP_HASH_BYTES] = {1};
    assert(device_config_bootstrap_confirmed(image) == ESP_ERR_NOT_FOUND);
    commit_result = ESP_FAIL;
    assert(device_config_confirm_bootstrap(image) == ESP_FAIL);
    assert(device_config_bootstrap_confirmed(image) == ESP_ERR_NOT_FOUND);
    commit_result = ESP_OK;
    assert(device_config_confirm_bootstrap(image) == ESP_OK);
    assert(device_config_init() == ESP_OK);
    assert(device_config_bootstrap_confirmed(image) == ESP_OK);
    for (unsigned i=0; i<4; ++i) if (strcmp(records[i].key,"boot_ok_v1")==0) {
        records[i].bytes[0]=2;
        const record_t before=records[i];
        assert(device_config_confirm_bootstrap(image) != ESP_OK);
        assert(memcmp(&before,&records[i],sizeof(before))==0);
    }
}

static void test_pilot_confirmation_is_bound_to_the_image(void)
{
    memset(records, 0, sizeof(records));
    init_result = ESP_OK;
    commit_result = ESP_OK;
    const uint8_t first[DEVICE_BOOTSTRAP_HASH_BYTES] = {1};
    const uint8_t second[DEVICE_BOOTSTRAP_HASH_BYTES] = {2};
    assert(device_config_init() == ESP_OK);
    assert(device_config_confirm_bootstrap(NULL) == ESP_ERR_INVALID_ARG);
    assert(device_config_bootstrap_confirmed(first) == ESP_ERR_NOT_FOUND);
    assert(device_config_confirm_bootstrap(first) == ESP_OK);
    assert(device_config_bootstrap_confirmed(first) == ESP_OK);
    assert(device_config_bootstrap_confirmed(second) == ESP_ERR_NOT_FOUND);
    commit_result = ESP_FAIL;
    assert(device_config_confirm_bootstrap(second) == ESP_FAIL);
    assert(device_config_bootstrap_confirmed(first) == ESP_OK);
    assert(device_config_bootstrap_confirmed(second) == ESP_ERR_NOT_FOUND);
    commit_result = ESP_OK;
    assert(device_config_confirm_bootstrap(second) == ESP_OK);
    assert(device_config_bootstrap_confirmed(second) == ESP_OK);
    assert(device_config_bootstrap_confirmed(first) == ESP_ERR_NOT_FOUND);
}

static void test_setup_passphrase_is_committed_and_validated(void)
{
    char passphrase[DEVICE_SETUP_PASSPHRASE_BYTES] = "0123456789abcdef0123456789abcdef";
    char loaded[DEVICE_SETUP_PASSPHRASE_BYTES];
    memset(records, 0, sizeof(records));
    assert(device_config_init() == ESP_OK);
    assert(device_config_load_setup_passphrase(loaded) == ESP_ERR_NOT_FOUND);
    commit_result = ESP_FAIL;
    assert(device_config_save_setup_passphrase(passphrase) == ESP_FAIL);
    assert(device_config_load_setup_passphrase(loaded) == ESP_ERR_NOT_FOUND);
    commit_result = ESP_OK;
    assert(device_config_save_setup_passphrase(passphrase) == ESP_OK);
    assert(device_config_init() == ESP_OK);
    assert(device_config_load_setup_passphrase(loaded) == ESP_OK);
    assert(strcmp(passphrase, loaded) == 0);
    passphrase[0] = 'x';
    assert(device_config_save_setup_passphrase(passphrase) == ESP_ERR_INVALID_ARG);
    assert(device_config_load_setup_passphrase(loaded) == ESP_OK);
    assert(loaded[0] == '0');
}

int main(void) {
  test_setup_passphrase_is_committed_and_validated();
  memset(records, 0, sizeof(records));
  test_named_wifi_configuration();
  test_saved_wifi_wins_over_bootstrap();
  test_empty_release_reuses_saved_wifi();
  test_wifi_replace_preserves_exact_bytes_and_failed_commit();
  test_attempt_record_does_not_change_wifi();
  test_bootstrap_confirmation_requires_a_committed_record();
  printer_connection_config_t p = {.enabled = true,
                                   .ipv4 = "192.168.1.9",
                                   .serial = "ABC123",
                                   .access_code = " exact code "},
                              loaded;
  assert(device_config_load_printer(&loaded) == ESP_ERR_NOT_FOUND);
  assert(printer_config_valid(&p));
  assert(device_config_save_printer(&p) == ESP_OK);
  assert(device_config_load_printer(&loaded) == ESP_OK &&
         !strcmp(loaded.access_code, " exact code "));
  assert(!strcmp(loaded.serial, "ABC123"));
  record_t *stored = NULL;
  for (unsigned i = 0; i < 6; i++)
    if (!strcmp(records[i].key, "printer_v1"))
      stored = &records[i];
  assert(stored && stored->size == 122);
  assert(!strcmp(loaded.ipv4, "192.168.1.9") && !strcmp(loaded.serial, "ABC123") &&
         !strcmp(loaded.access_code, " exact code ") && loaded.enabled);
  commit_result = ESP_FAIL;
  strcpy(p.serial, "CHANGED");
  assert(device_config_save_printer(&p) == ESP_FAIL);
  assert(device_config_load_printer(&loaded) == ESP_OK &&
         !strcmp(loaded.serial, "ABC123"));
  assert(device_config_clear_printer() == ESP_FAIL);
  commit_result = ESP_OK;
  for (unsigned i = 0; i < 6; i++)
    if (!strcmp(records[i].key, "printer_v1"))
      records[i].bytes[0] = 2;
  assert(device_config_load_printer(&loaded) == ESP_ERR_INVALID_RESPONSE);
  assert(device_config_save_printer(&p) == ESP_ERR_INVALID_RESPONSE);
  assert(device_config_clear_printer() == ESP_OK &&
         device_config_clear_printer() == ESP_OK);
  device_wifi_credentials_t preserved;
  assert(device_config_load_wifi(&preserved) == ESP_OK &&
         !strcmp(preserved.ssid, "first-network"));
  const char *bad_ip[] = {"1.2.3", "256.1.2.3", "1.2.3.4suffix", "01.2.3.4",
                          "1.2.3.-1"};
  for (unsigned i = 0; i < sizeof(bad_ip) / sizeof(*bad_ip); i++) {
    strcpy(p.ipv4, bad_ip[i]);
    assert(!printer_config_valid(&p));
  }
  strcpy(p.ipv4, "192.168.1.9");
  assert(printer_config_valid(&p));
  test_bad_or_future_config_is_not_erased();
  test_firebase_session_survives_rotation_failure();
  test_pilot_confirmation_is_bound_to_the_image();
  puts("device configuration passed");
  return 0;
}
