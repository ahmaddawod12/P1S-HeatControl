#include "firebase_printer_config.h"

#include "sdkconfig.h"

#ifdef CONFIG_P1S_FIREBASE_ENABLED
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "mbedtls/base64.h"
#include "mbedtls/platform_util.h"
#include "printer_control.h"
#include "psa/crypto.h"

#define PUBLIC_KEY_SIZE 65U
#define IV_SIZE 12U
#define TAG_SIZE 16U
#define AGREEMENT_ALG PSA_ALG_KEY_AGREEMENT(PSA_ALG_ECDH, PSA_ALG_HKDF(PSA_ALG_SHA_256))

static const uint8_t k_info[] = "p1s-printer-config-v1";
static atomic_bool s_key_ready;
static mbedtls_svc_key_id_t s_key;
static char s_public_key[FIREBASE_PRINTER_PUBLIC_KEY_BYTES];

const char *firebase_printer_config_public_key(void)
{
    if (atomic_load(&s_key_ready)) return s_public_key;
    if (psa_crypto_init() != PSA_SUCCESS) return NULL;

    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE);
    psa_set_key_algorithm(&attributes, AGREEMENT_ALG);
    if (psa_generate_key(&attributes, &s_key) != PSA_SUCCESS) return NULL;

    uint8_t key[PUBLIC_KEY_SIZE];
    size_t size = 0;
    if (psa_export_public_key(s_key, key, sizeof(key), &size) != PSA_SUCCESS || size != sizeof(key) ||
        mbedtls_base64_encode((uint8_t *)s_public_key, sizeof(s_public_key), &size, key, sizeof(key)) != 0) {
        (void)psa_destroy_key(s_key);
        return NULL;
    }
    atomic_store(&s_key_ready, true);
    return s_public_key;
}

static esp_err_t decrypt_code(const firebase_printer_config_t *config, char *code)
{
    if (!atomic_load(&s_key_ready)) return ESP_ERR_INVALID_STATE;

    /* The browser sends a SEC1 public key, GCM IV, and ciphertext with its tag. */
    uint8_t box[PUBLIC_KEY_SIZE + IV_SIZE + PRINTER_ACCESS_CODE_BYTES - 1U + TAG_SIZE];
    size_t size = 0;
    if (mbedtls_base64_decode(box, sizeof(box), &size, (const uint8_t *)config->sealed_access_code,
                              strlen(config->sealed_access_code)) != 0 ||
        size <= PUBLIC_KEY_SIZE + IV_SIZE + TAG_SIZE) return ESP_ERR_INVALID_ARG;
    const uint8_t *iv = box + PUBLIC_KEY_SIZE;
    const size_t ciphertext_offset = PUBLIC_KEY_SIZE + IV_SIZE;
    char context[PRINTER_IPV4_BYTES + PRINTER_SERIAL_BYTES + 13U];
    const int context_size = snprintf(context, sizeof(context), "%u|%s|%s|%" PRIu32, (unsigned)config->enabled,
                                      config->ipv4, config->serial, config->expected_revision);
    if (context_size < 0 || (size_t)context_size >= sizeof(context)) return ESP_ERR_INVALID_ARG;

    psa_key_derivation_operation_t derivation = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, 128);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
    mbedtls_svc_key_id_t aes_key = MBEDTLS_SVC_KEY_ID_INIT;
    esp_err_t result = ESP_ERR_INVALID_ARG;
    size_t code_length = 0;
    if (psa_key_derivation_setup(&derivation, AGREEMENT_ALG) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&derivation, PSA_KEY_DERIVATION_INPUT_SALT, iv, IV_SIZE) == PSA_SUCCESS &&
        psa_key_derivation_key_agreement(&derivation, PSA_KEY_DERIVATION_INPUT_SECRET, s_key,
                                        box, PUBLIC_KEY_SIZE) == PSA_SUCCESS &&
        psa_key_derivation_input_bytes(&derivation, PSA_KEY_DERIVATION_INPUT_INFO,
                                       k_info, sizeof(k_info) - 1U) == PSA_SUCCESS &&
        psa_key_derivation_output_key(&attributes, &derivation, &aes_key) == PSA_SUCCESS &&
        psa_aead_decrypt(aes_key, PSA_ALG_GCM, iv, IV_SIZE, (const uint8_t *)context, (size_t)context_size,
                         box + ciphertext_offset, size - ciphertext_offset, (uint8_t *)code,
                         PRINTER_ACCESS_CODE_BYTES - 1U, &code_length) == PSA_SUCCESS &&
        code_length && !memchr(code, '\0', code_length)) {
        code[code_length] = '\0';
        result = ESP_OK;
    }
    (void)psa_key_derivation_abort(&derivation);
    (void)psa_destroy_key(aes_key);
    return result;
}

esp_err_t firebase_printer_config_request(const firebase_printer_config_t *config,
                                         uint64_t deadline_ms, uint32_t *save_id)
{
    printer_config_request_t request = {.expected_revision = config->expected_revision};
    request.value.enabled = config->enabled;
    strcpy(request.value.ipv4, config->ipv4);
    strcpy(request.value.serial, config->serial);
    request.access_code_present = config->sealed_access_code[0] != '\0';
    esp_err_t result = request.access_code_present ? decrypt_code(config, request.value.access_code) : ESP_OK;
    if (result == ESP_OK) result = printer_control_request_config_until(&request, deadline_ms, save_id);
    mbedtls_platform_zeroize(&request, sizeof(request));
    return result;
}
#endif
