#include "stdio.h"
#include <inttypes.h>
#include "sd_card.h"
#include "uart.h"
#include "eeprom.h"

extern TaskHandle_t app_command_processor_task_handle;

sdmmc_card_t *sd_card = NULL;
TaskHandle_t receiver_task_handle = NULL;
firmware_file_buffer_t firmware_file_buffer;
size_t sd_buf_a_write_size = 0;
size_t sd_buf_b_write_size = 0;
uint32_t FreeSize = 0;
uint32_t UsedSize = 0;
uint32_t TotalSize = 0;
uint32_t Boundary = 0;

uint16_t FILE_NUMBER = 0;
uint32_t COUNT = 0;

static bool firmware_transfer_started = false;

static const char *TAG = "sd_card";

static esp_err_t context_write(FILE *f, uint16_t file_number, uint32_t count);
static esp_err_t queue_firmware_write_response(esp_err_t write_result);

//===============================================================================================================================

// Helper Function: Load the current Log File Number and Log Count from the SD card
esp_err_t context_load(uint16_t *file_number, uint32_t *count)
{
    FILE *f = fopen(CONTEXT_PATH, "r+");     // exists: open without truncating
    if (f != NULL) {
        fseek(f, 0, SEEK_SET);
        if (fread(file_number, sizeof(*file_number), 1, f) == 1 && fread(count,sizeof(*count),1, f) == 1) {
            fclose(f);
            ESP_LOGI(TAG, "Loaded: file_number=%u count=%lu",
                     *file_number, (unsigned long)*count);
            return ESP_OK;
        }
        ESP_LOGW(TAG, "context.bin too short/corrupt, resetting");
        fclose(f);
    } else {
        ESP_LOGW(TAG, "context.bin not found, creating");
    }
    // Missing or corrupt: create with defaults
    *file_number = 0;
    *count = 1;
    f = fopen(CONTEXT_PATH, "w+");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to create context.bin");
        return ESP_FAIL;
    }
    esp_err_t ret = context_write(f, *file_number, *count);
    fclose(f);
    return ret;
}

// Helper Function: Write the current Log File Number and Log Count to the SD card
static esp_err_t context_write(FILE *f, uint16_t file_number, uint32_t count)
{
    fseek(f, 0, SEEK_SET);
    if (fwrite(&file_number, sizeof(file_number), 1, f) != 1) return ESP_FAIL;
    if (fwrite(&count,       sizeof(count),       1, f) != 1) return ESP_FAIL;
    fflush(f);
    fsync(fileno(f));    // make sure it actually reaches the card
    return ESP_OK;
}

// Save the current Log File Number and Log Count to the SD card
esp_err_t context_save(uint16_t file_number, uint32_t count)
{
    FILE *f = fopen(CONTEXT_PATH, "r+");
    if (f == NULL) {
        f = fopen(CONTEXT_PATH, "w+");       // recreate if it vanished
        if (f == NULL) {
            ESP_LOGE(TAG, "Failed to open context.bin");
            return ESP_FAIL;
        }
    }
    esp_err_t ret = context_write(f, file_number, count);
    fclose(f);
    return ret;
}

//========================================================================================================================

// Helper Function : SD Card Inititlization Routine
esp_err_t init_sd_card(void){
    esp_err_t res;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        // Dont format if mount failed, just return error
        .format_if_mount_failed = false,
        // Max number of files can open
        .max_files = 5,
        // Minimum file size 16kb
        .allocation_unit_size = 16 * 1024,
    };

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_NUM_MOSI,
        .miso_io_num = PIN_NUM_MISO,
        .sclk_io_num = PIN_NUM_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };

    // SPI2_HOST 
    res = spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if(res != ESP_OK){
        ESP_EARLY_LOGI(TAG, "FAILED TO INITIALIZE SPI BUS.");
        return res;
    }

    // Set up slot configuration properties
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = PIN_NUM_CS;
    slot_config.host_id = SPI2_HOST;

    sdmmc_host_t host_config = SDSPI_HOST_DEFAULT();
    host_config.slot = SPI2_HOST; // Inform the filesystem to target SPI2
    host_config.max_freq_khz = 4000; // 4MHz

    ESP_EARLY_LOGI(TAG, "MOUNTING FILESYSTEM ON SD CARD.");

    res = esp_vfs_fat_sdspi_mount(MOUNT_POINT, &host_config, &slot_config, &mount_config, &sd_card);
    if(res != ESP_OK){
        ESP_EARLY_LOGI(TAG, "FAILED TO MOUNT FATFS.");
        return res;
    }

    ESP_EARLY_LOGI(TAG, "SD CARD MOUNTED.");

    uint64_t total_bytes = 0, free_bytes = 0;

    esp_err_t ret = esp_vfs_fat_info(MOUNT_POINT, &total_bytes, &free_bytes);
    if (ret != ESP_OK) {
        ESP_EARLY_LOGI(TAG, "Failed to get FAT info: %s", esp_err_to_name(ret));
        return ret;
    }

    uint64_t used_bytes = total_bytes - free_bytes;
    FreeSize = free_bytes / 1024 / 1024;
    UsedSize = used_bytes / 1024 / 1024;
    TotalSize = total_bytes / 1024 / 1024;
    Boundary = TotalSize - 512;

    ESP_LOGI("", "Total    : %" PRIu32 " MB", TotalSize);
    ESP_LOGI("", "Used     : %" PRIu32 " MB", UsedSize);
    ESP_LOGI("", "Free     : %" PRIu32 " MB", FreeSize);
    ESP_LOGI("", "Boundary : %" PRIu32 " MB", Boundary);

    if (context_load(&FILE_NUMBER, &COUNT) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to load context.");
        return ESP_FAIL;
    }

    return ESP_OK;
}

//========================================================================================================================

// Helper Function: File Read Routine
esp_err_t read_file(const char *file_Path){
    FILE *f = fopen(file_Path, "rb");
    if(f == NULL){
        ESP_EARLY_LOGI(TAG, "FAILED TO OPEN FILE.");
        return ESP_FAIL;
    }
    
    fseek(f, 0, SEEK_END);      // Go to end of file
    file_size = ftell(f);  // Get the file size
    fseek(f, 0, SEEK_SET);      // Go to beginning

    // Check the file size
    if(file_size <= 0 || file_size > BUFF_SIZE){
        ESP_EARLY_LOGI(TAG, "INVALID FILE SIZE.");
        fclose(f);
        return ESP_FAIL;
    }

    // Read the whole file
    bytes_read = fread(write_buffer, 1, file_size, f);
    fclose(f);
    return ESP_OK;
}

// Read the Config File Version from the SD card
esp_err_t read_config_version(const char *file_Path){
    FILE *f = fopen(file_Path, "rb");
    if(f == NULL){
        ESP_EARLY_LOGI(TAG, "FAILED TO OPEN FILE.");
        return ESP_FAIL;
    }
    fseek(f, 0, SEEK_SET);      // Go to beginning
    // Read the Config File Version
    size_t bytes_read = fread(Config_Version_File, 1, CONFIG_VER_SIZE, f);
    Config_Version_File[CONFIG_VER_SIZE] = '\0';
    fclose(f);
    if (bytes_read != CONFIG_VER_SIZE) {
        return ESP_FAIL;
    }
    return ESP_OK;  
}

bool parse_config_version(const uint8_t *version, uint32_t *version_number)
{
    static const char prefix[] = "CONFIG_V";
    const uint8_t *value = version;
    uint32_t parsed_version = 0;

    if (strncmp((const char *)value, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    value += sizeof(prefix) - 1;

    if (*value < '0' || *value > '9') {
        return false;
    }

    while (*value >= '0' && *value <= '9') {
        uint8_t digit = *value - '0';
        if (parsed_version > (UINT32_MAX - digit) / 10) {
            return false;
        }
        parsed_version = parsed_version * 10 + digit;
        value++;
    }

    while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') {
        value++;
    }
    if (*value != '\0') {
        return false;
    }

    *version_number = parsed_version;
    return true;
}

bool config_version_is_erased(const uint8_t *version)
{
    for (size_t i = 0; i < CONFIG_VER_SIZE; i++) {
        if (version[i] != 0xFF) {
            return false;
        }
    }
    return true;
}


// Write Log Data to the SD Card
void vWriteLogDataTask(void *pvParameters)
{
    (void)pvParameters;
    receiver_task_handle = xTaskGetCurrentTaskHandle();

    while (1) {
        uint32_t notification_value = 0;
        if (xTaskNotifyWait(0, UINT32_MAX, &notification_value,
                            portMAX_DELAY) != pdTRUE) {
            continue;
        }
        else{
            printf("Received notification value: %" PRIu32 "\n", notification_value);
        }

        const uint32_t buffer_notifications[] = {
            SD_LOG_BUF_A_NOTIFICATION,
            SD_LOG_BUF_B_NOTIFICATION,
        };
        uint8_t *const write_buffers[] = {SD_BUF_A, SD_BUF_B};
        const size_t write_sizes[] = {
            sd_buf_a_write_size,
            sd_buf_b_write_size,
        };

        for (size_t i = 0; i < sizeof(buffer_notifications) / sizeof(buffer_notifications[0]); i++) {
            if ((notification_value & buffer_notifications[i]) == 0) {
                continue;
            }

            uint8_t *write_buffer = write_buffers[i];
            size_t write_size = write_sizes[i];
            if (write_size == 0 || write_size > LOG_BUF_SIZE) {
                ESP_EARLY_LOGI(TAG, "INVALID LOG BUFFER SIZE.");
                sd_log_buffer_write_complete(write_buffer);
                continue;
            }

            FILE *f = fopen("/sdcard/log_data.bin", "ab");
            if (f == NULL) {
                ESP_EARLY_LOGI(TAG, "FAILED TO OPEN LOG FILE FOR WRITING.");
                sd_log_buffer_write_complete(write_buffer);
                continue;
            }

            size_t written = fwrite(write_buffer, 1, write_size, f);
            fflush(f);
            fclose(f);

            if (written != write_size) {
                ESP_EARLY_LOGI(TAG, "FAILED TO WRITE COMPLETE LOG DATA TO FILE.");
            } else {
                ESP_EARLY_LOGI(TAG, "LOG DATA WRITTEN TO FILE SUCCESSFULLY.");
            }
            sd_log_buffer_write_complete(write_buffer);
        }

        if ((notification_value & SD_FIRMWARE_NOTIFICATION) != 0) {
            esp_err_t firmware_err = WriteFirmwareFileToSDCard();
            if (firmware_err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to write firmware file: %s",
                         esp_err_to_name(firmware_err));
            }
            if (queue_firmware_write_response(firmware_err) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to queue firmware write response");
            }
            if (app_command_processor_task_handle == NULL ||
                xTaskNotify(app_command_processor_task_handle,
                            FIRMWARE_WRITE_COMPLETE_NOTIFICATION,
                            eSetBits) != pdPASS) {
                ESP_LOGE(TAG, "Failed to acknowledge firmware write");
            }
        }
    }
}

static esp_err_t queue_firmware_write_response(esp_err_t write_result)
{
    app_response_t response = {
        .request_id = firmware_file_buffer.request_id,
        .success = (write_result == ESP_OK),
    };
    server_packet_t *packet = &response.packet;
    const size_t status_payload_size = 2;
    const size_t response_size = P_HEADER_SIZE + status_payload_size + 4;

    packet->data[0] = APP_START_CHARACTER;
    packet->data[1] = APP_START_CHARACTER;
    for (size_t i = 0, j = 2; i < PRODUCT_VERSION_SIZE; i++, j += 2) {
        putByte(&packet->data[j], PRODUCT_VERSION[i]);
    }
    putByte(&packet->data[18], APP);
    putByte(&packet->data[20], ESP32);
    putByte(&packet->data[22], Firmware_Packet_TYPE);
    putByte(&packet->data[24], 0);
    putByte(&packet->data[26], (uint8_t)(status_payload_size >> 8));
    putByte(&packet->data[28], (uint8_t)status_payload_size);
    putByte(&packet->data[P_HEADER_SIZE],
            (uint8_t)((write_result == ESP_OK) ? VALID_PACKET : INVALID_PACKET));

    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < P_HEADER_SIZE + status_payload_size; i++) {
        crc = FIND_CRC(crc, packet->data[i]);
    }
    putByte(&packet->data[P_HEADER_SIZE + status_payload_size],
            (uint8_t)(crc >> 8));
    putByte(&packet->data[P_HEADER_SIZE + status_payload_size + 2],
            (uint8_t)crc);
    packet->length = response_size;

    if (xQueueSend(s_app_response_queue, &response, 0) != pdTRUE) {
        return ESP_FAIL;
    }
    return ESP_OK;
}


//========================================================================================================================

esp_err_t WriteFirmwareFileToSDCard(void)
{
    if (firmware_file_buffer.version[0] == '\0' ||
        firmware_file_buffer.data_size > sizeof(firmware_file_buffer.data)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char file_path[64];
    int path_length = snprintf(file_path, sizeof(file_path),
                               MOUNT_POINT "/%s.bin",
                               firmware_file_buffer.version);
    if (path_length < 0 || (size_t)path_length >= sizeof(file_path)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (firmware_file_buffer.data_size == 0) {
        firmware_transfer_started = false;

        FILE *f = fopen(file_path, "rb");
        if (f == NULL) {
            ESP_LOGE(TAG, "Cannot complete firmware transfer; file does not exist: %s",
                     file_path);
            return ESP_FAIL;
        }
        if (fclose(f) != 0) {
            ESP_LOGE(TAG, "Failed to close firmware file after completion check: %s",
                     file_path);
            return ESP_FAIL;
        }

        ESP_LOGI(TAG, "Firmware transfer complete: %s", file_path);
        return ESP_OK;
    }

    FILE *f = fopen(file_path, firmware_transfer_started ? "ab" : "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open firmware file: %s", file_path);
        return ESP_FAIL;
    }

    size_t written = fwrite(firmware_file_buffer.data, 1,
                            firmware_file_buffer.data_size, f);
    int flush_result = fflush(f);
    int close_result = fclose(f);
    if (written != firmware_file_buffer.data_size ||
        flush_result != 0 || close_result != 0) {
        ESP_LOGE(TAG, "Incomplete firmware write to %s: %zu/%zu bytes",
                 file_path, written, firmware_file_buffer.data_size);
        return ESP_FAIL;
    }

    firmware_transfer_started = true;
    ESP_LOGI(TAG, "Wrote %zu firmware bytes to %s",
             written, file_path);
    return ESP_OK;
}