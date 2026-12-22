#ifndef MAIN_WIFI_H
#define MAIN_WIFI_H



// #define WIFI_MAXIMUM_RETRY          5
// #define WIFI_CONNECTED_BIT          BIT0
// #define WIFI_FAIL_BIT               BIT1

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#define CONFIG_SOLARCONNECT_BACKEND_URL "http://192.168.1.3:3000/api/device/hello"
#define CONFIG_SOLARCONNECT_API_KEY "solarconnect_by_vidyut_system"

esp_err_t solarconnect_device_hello_start(EventGroupHandle_t wifi_events,
                                           EventBits_t wifi_connected_bit,
                                           const char *device_id);




#endif // MAIN_WIFI_H