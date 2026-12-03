#pragma once

#include "esp_err.h"
#include "firebase_protocol.h"

/* Called by the telemetry worker. The matching private key lives for this boot. */
const char *firebase_printer_config_public_key(void);
esp_err_t firebase_printer_config_request(const firebase_printer_config_t *config,
                                         uint64_t deadline_ms, uint32_t *save_id);
