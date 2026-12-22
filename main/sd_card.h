#ifndef MAIN_SD_CARD_H
#define MAIN_SD_CARD_H

#include "stdint.h"
#include "esp_err.h"
#include "com.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"

#define PIN_NUM_MOSI    7
#define PIN_NUM_MISO    2
#define PIN_NUM_CLK     6
#define PIN_NUM_CS      10


#define MOUNT_POINT "/sdcard"
#define CONTEXT_PATH "/sdcard/context.bin"

#define SD_LOG_BUF_A_NOTIFICATION  1U
#define SD_LOG_BUF_B_NOTIFICATION  2U
#define SD_FIRMWARE_NOTIFICATION   4U
#define FIRMWARE_WRITE_COMPLETE_NOTIFICATION 1U
#define SD_LOG_RECORDS_PER_FILE   512U

typedef struct {
    char version[PRODUCT_VERSION_SIZE + 1];
    size_t data_size;
    uint32_t request_id;
    uint8_t data[FIRM_BUF_SIZE];
} firmware_file_buffer_t;

extern sdmmc_card_t *sd_card;
extern TaskHandle_t receiver_task_handle;
extern size_t sd_buf_a_write_size;
extern size_t sd_buf_b_write_size;
extern firmware_file_buffer_t firmware_file_buffer;


esp_err_t init_sd_card(void);
esp_err_t read_file(const char *file_Path);
esp_err_t read_config_version(const char *file_Path);
bool config_version_is_erased(const uint8_t *version);
bool parse_config_version(const uint8_t *version, uint32_t *version_number);
void vWriteLogDataTask(void *pvParameters);
esp_err_t WriteFirmwareFileToSDCard(void);
esp_err_t context_load(uint16_t *file_number, uint32_t *count);
esp_err_t context_save(uint16_t file_number, uint32_t count);
esp_err_t sd_log_get_current_file_path(char *path, size_t path_size);
esp_err_t sd_log_get_file_path(uint16_t file_number, char *path, size_t path_size);


#endif // MAIN_SD_CARD_H