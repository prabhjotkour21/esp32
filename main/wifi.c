#include "wifi.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "com.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define HELLO_RETRY_MS 30000
#define HELLO_TIMEOUT_MS 5000

static const char *DEVICE_HELLO_TAG = "device_hello";

typedef struct {
    EventGroupHandle_t wifi_events;
    EventBits_t wifi_connected_bit;
    char device_id[32];
} hello_args_t;

static bool copy_device_id(char *destination, size_t size, const char *source)
{
    if (destination == NULL || source == NULL || size == 0) {
        return false;
    }

    size_t length = strnlen(source, size);
    if (length == 0 || length >= size) {
        return false;
    }

    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)source[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.') {
            return false;
        }
    }

    memcpy(destination, source, length + 1);
    return true;
}

static bool build_product_version(char product[PRODUCT_VERSION_SIZE + 1])
{
    for (size_t i = 0; i < PRODUCT_VERSION_SIZE; i++) {
        unsigned char c = (unsigned char)PRODUCT_VERSION[i];
        if (c > 0x7f || c == '\0') {
            return false;
        }
        product[i] = (char)c;
    }
    product[PRODUCT_VERSION_SIZE] = '\0';
    return memchr(product, '\0', PRODUCT_VERSION_SIZE) == NULL;
}

static void device_hello_task(void *argument)
{
    hello_args_t *args = argument;
    char product_version[PRODUCT_VERSION_SIZE + 1];

    if (!build_product_version(product_version)) {
        ESP_LOGE(DEVICE_HELLO_TAG, "PRODUCT_VERSION must be exactly 8 ASCII characters");
        free(args);
        vTaskDelete(NULL);
        return;
    }

    xEventGroupWaitBits(args->wifi_events, args->wifi_connected_bit,
                        pdFALSE, pdTRUE, portMAX_DELAY);

    for (;;) {
        char body[160];
        int body_length = snprintf(body, sizeof(body),
            "{\"esp32DeviceId\":\"%s\",\"productVersion\":\"%s\"}",
            args->device_id, product_version);
        if (body_length <= 0 || (size_t)body_length >= sizeof(body)) {
            ESP_LOGE(DEVICE_HELLO_TAG, "Could not create device hello request body");
            break;
        }

        esp_http_client_config_t config = {
            .url = CONFIG_SOLARCONNECT_BACKEND_URL,
            .method = HTTP_METHOD_POST,
            .timeout_ms = HELLO_TIMEOUT_MS,
        };
        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            ESP_LOGE(DEVICE_HELLO_TAG, "Could not initialize HTTP client; retrying");
            vTaskDelay(pdMS_TO_TICKS(HELLO_RETRY_MS));
            continue;
        }

        esp_err_t err = esp_http_client_set_header(client, "x-api-key",
                                                   CONFIG_SOLARCONNECT_API_KEY);
        if (err == ESP_OK) {
            err = esp_http_client_set_header(client, "Content-Type", "application/json");
        }
        if (err == ESP_OK) {
            err = esp_http_client_set_post_field(client, body, body_length);
        }
        if (err == ESP_OK) {
            ESP_LOGI(DEVICE_HELLO_TAG, "POST device hello for device %s, product %s",
                     args->device_id, product_version);
            err = esp_http_client_perform(client);
        }

        int status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);

        if (err == ESP_OK && status == 200) {
            ESP_LOGI(DEVICE_HELLO_TAG, "HTTP 200: device registered and verified");
            break;
        }
        if (err == ESP_OK && status == 202) {
            ESP_LOGI(DEVICE_HELLO_TAG,
                     "HTTP 202: hello pending; waiting for app registration match");
            vTaskDelay(pdMS_TO_TICKS(HELLO_RETRY_MS));
            continue;
        }
        if (err == ESP_OK && status == 401) {
            ESP_LOGE(DEVICE_HELLO_TAG, "HTTP 401: API key missing or invalid");
            break;
        }
        if (err == ESP_OK && status == 409) {
            ESP_LOGE(DEVICE_HELLO_TAG, "HTTP 409: productVersion mismatch");
            break;
        }
        if (err == ESP_OK && status == 400) {
            ESP_LOGE(DEVICE_HELLO_TAG, "HTTP 400: request body or required fields invalid");
            break;
        }

        if (err != ESP_OK) {
            ESP_LOGW(DEVICE_HELLO_TAG, "POST device hello failed: %s; retrying",
                     esp_err_to_name(err));
        } else {
            ESP_LOGW(DEVICE_HELLO_TAG, "HTTP %d; retrying", status);
        }
        vTaskDelay(pdMS_TO_TICKS(HELLO_RETRY_MS));
    }

    free(args);
    vTaskDelete(NULL);
}

esp_err_t solarconnect_device_hello_start(EventGroupHandle_t wifi_events,
                                           EventBits_t wifi_connected_bit,
                                           const char *device_id)
{
    if (wifi_events == NULL || wifi_connected_bit == 0 || device_id == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (CONFIG_SOLARCONNECT_API_KEY[0] == '\0') {
        ESP_LOGE(DEVICE_HELLO_TAG,
                 "SOLARCONNECT_API_KEY is empty; configure it locally");
        return ESP_ERR_INVALID_STATE;
    }

    hello_args_t *args = calloc(1, sizeof(*args));
    if (args == NULL) {
        return ESP_ERR_NO_MEM;
    }
    args->wifi_events = wifi_events;
    args->wifi_connected_bit = wifi_connected_bit;
    if (!copy_device_id(args->device_id, sizeof(args->device_id), device_id)) {
        free(args);
        return ESP_ERR_INVALID_ARG;
    }

    if (xTaskCreate(device_hello_task, "device_hello", 4096,
                    args, 5, NULL) != pdPASS) {
        free(args);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}





