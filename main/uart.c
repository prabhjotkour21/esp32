#include "uart.h"
#include "com.h"
#include "rtc.h"

static const char *UART_TAG = "uart_gdma";
uhci_controller_handle_t uhci_ctrl;
TaskHandle_t uart_data_task_handle = NULL;
DMA_ATTR uint8_t rx_buffer_a[BUF_SIZE];
DMA_ATTR uint8_t rx_buffer_b[BUF_SIZE];
uint8_t SD_BUF_A[LOG_BUF_SIZE];
uint8_t SD_BUF_B[LOG_BUF_SIZE];
uint8_t LOG_PACKET_BUF[LOG_BUF_SIZE];
uint8_t FIRM_BUF[FIRM_BUF_SIZE];
struct log_state_t log_state = {
    .active_buffer = SD_BUF_A,
    .active_buffer_size = 0,
    .last_received_time = 0,
    .Packet_Length = 0,
    .Packet_Count = 0,
    .TimeStamp = 0,
    .Packet_BUF = {0},
    .LogWriteFlag = false,
    .LogBufOverflow = false
};
volatile int active_buffer_idx = 0;
uint32_t last_received_size = 0;

static bool validate_log_packet_crc(const uint8_t *packet, size_t packet_size)
{
    if (packet == NULL || packet_size < 9 || packet[0] != START_CHARACTER) {
        return false;
    }

    struct COMM log_comm = {0};

    for (size_t i = 0; i < packet_size; i++) {
        Receiver1(&log_comm, packet[i]);
    }

    return log_comm.RX_DATA_RECEIVED && !log_comm.RX_COMM_ERR;
}

static bool queue_log_nack_response(const app_command_t *command)
{
    if (command == NULL || s_app_response_queue == NULL) {
        return false;
    }

    app_response_t response = {
        .request_id = command->request_id,
        .success = false,
    };
    server_packet_t *packet = &response.packet;
    const uint8_t nack = INVALID_PACKET;
    const size_t header_size = 32;
    const size_t payload_size = 1;
    const size_t encoded_payload_size = payload_size * 2;
    const size_t crc_size = 4;
    const size_t response_size = header_size + encoded_payload_size + crc_size;

    if (response_size > sizeof(packet->data)) {
        return false;
    }

    packet->data[0] = APP_START_CHARACTER;
    packet->data[1] = APP_START_CHARACTER;
    for (size_t i = 0, j = 2; i < PRODUCT_VERSION_SIZE; i++, j += 2) {
        putByte(&packet->data[j], PRODUCT_VERSION[i]);
    }
    putByte(&packet->data[18], APP);
    putByte(&packet->data[20], ESP32);
    putByte(&packet->data[22], command->packet_type);
    putByte(&packet->data[24], (uint8_t)(command->log_file_number >> 8));
    putByte(&packet->data[26], (uint8_t)command->log_file_number);
    putByte(&packet->data[28], (uint8_t)(payload_size >> 8));
    putByte(&packet->data[30], (uint8_t)payload_size);
    putByte(&packet->data[header_size], nack);

    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < header_size + encoded_payload_size; i++) {
        crc = FIND_CRC(crc, packet->data[i]);
    }
    putByte(&packet->data[header_size + encoded_payload_size], (uint8_t)(crc >> 8));
    putByte(&packet->data[header_size + encoded_payload_size + 2], (uint8_t)crc);
    packet->length = response_size;

    return xQueueSend(s_app_response_queue, &response, 0) == pdTRUE;
}

static void reject_log_request(const app_command_t *command, const char *reason)
{
    ESP_LOGE(UART_TAG, "%s; sending log NACK for file %u",
             reason, (unsigned)command->log_file_number);
    if (!queue_log_nack_response(command)) {
        ESP_LOGE(UART_TAG, "Failed to queue log NACK response");
    }
}

//==============[UART GDMA INTERRUPT & TASK]==============
bool IRAM_ATTR rx_complete_callback(uhci_controller_handle_t handle, const uhci_rx_event_data_t *event, void *user_ctx){
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    if(event->flags.totally_received){
        last_received_size = event->recv_size;
        active_buffer_idx = (active_buffer_idx == 0) ? 1 : 0;
        ESP_EARLY_LOGI("ISR", "size=%lu, total=%d", event->recv_size, event->flags.totally_received);
        if (uart_data_task_handle != NULL) {
            xTaskNotifyFromISR(uart_data_task_handle, UART_RX_NOTIFICATION,
                               eSetBits, &xHigherPriorityTaskWoken);
        }
    }
    return (xHigherPriorityTaskWoken == pdTRUE);
}

volatile uint8_t packet_count = 0;
static SemaphoreHandle_t sd_buf_a_free_sem;
static SemaphoreHandle_t sd_buf_b_free_sem;

static SemaphoreHandle_t get_sd_buffer_free_sem(const uint8_t *buffer)
{
    if (buffer == SD_BUF_A) {
        return sd_buf_a_free_sem;
    }
    if (buffer == SD_BUF_B) {
        return sd_buf_b_free_sem;
    }
    return NULL;
}

void sd_log_buffer_write_complete(uint8_t *buffer)
{
    SemaphoreHandle_t free_sem = get_sd_buffer_free_sem(buffer);
    if (free_sem == NULL || xSemaphoreGive(free_sem) != pdTRUE) {
        ESP_LOGE(UART_TAG, "Failed to release SD log buffer");
    }
}

static bool notify_sd_log_buffer(uint8_t *buffer, size_t buffer_size)
{
    if (receiver_task_handle == NULL || buffer_size == 0) {
        return false;
    }

    uint32_t notification_value;
    if (buffer == SD_BUF_A) {
        sd_buf_a_write_size = buffer_size;
        notification_value = SD_LOG_BUF_A_NOTIFICATION;
    } else {
        sd_buf_b_write_size = buffer_size;
        notification_value = SD_LOG_BUF_B_NOTIFICATION;
    }

    if (xTaskNotify(receiver_task_handle, notification_value,
                    eSetBits) != pdPASS) {
        esp_rom_printf("Failed to notify SD log task\n");
        return false;
    }

    return true;
}

static bool flush_sd_log_buffer(void)
{
    uint8_t *full_buffer = log_state.active_buffer;
    size_t full_buffer_size = log_state.active_buffer_size;

    if (full_buffer_size == 0 ||
        !notify_sd_log_buffer(full_buffer, full_buffer_size)) {
        return false;
    }

    log_state.active_buffer = (full_buffer == SD_BUF_A)
                              ? SD_BUF_B : SD_BUF_A;
    log_state.active_buffer_size = 0;

    SemaphoreHandle_t next_buffer_free_sem =
        get_sd_buffer_free_sem(log_state.active_buffer);
    if (next_buffer_free_sem == NULL ||
        xSemaphoreTake(next_buffer_free_sem, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(UART_TAG, "Failed to acquire next SD log buffer");
        return false;
    }

    return true;
}

static void flush_sd_log_buffer_after_timeout(void)
{
    if (log_state.last_received_time == 0 || log_state.active_buffer_size == 0) {
        return;
    }

    int64_t now = esp_timer_get_time();
    if (now - log_state.last_received_time < 1000000LL) {
        return;
    }

    if (flush_sd_log_buffer()) {
        log_state.last_received_time = 0;
    }
}

static TickType_t get_log_buffer_wait_ticks(void)
{
    if (log_state.last_received_time == 0 || log_state.active_buffer_size == 0) {
        return portMAX_DELAY;
    }

    int64_t remaining_us =
        1000000LL - (esp_timer_get_time() - log_state.last_received_time);
    if (remaining_us <= 0) {
        return 1;
    }

    TickType_t wait_ticks =
        pdMS_TO_TICKS((uint32_t)((remaining_us + 999LL) / 1000LL));
    return (wait_ticks == 0) ? 1 : wait_ticks;
}
void vUARTDataProcessingTask(void *pvParameters){

    static uint8_t accumulated_packet[BUF_SIZE];
    static size_t accumulated_length = 0;
    static int64_t elapsed_us = 0;
    static size_t packet_length = 0;
    static u16 CRC = 0;
    static bool Log_Packet_Flag = false;
    static size_t log_download_offset = 0;
    static size_t log_last_chunk_size = 0;
    static uint16_t log_download_file_number = 0;
    static bool log_download_file_selected = false;
    static uint8_t display_data[MAX_COMM_BUF];
    static uint8_t display_index_positions[MAX_IDinPACKET];
    static size_t display_data_length = 0;
    static size_t display_total_length = 0;
    static uint8_t display_index_count = 0;
    static bool display_data_valid = false;

    uart_data_task_handle = xTaskGetCurrentTaskHandle();

    if (xSemaphoreTake(sd_buf_a_free_sem, portMAX_DELAY) != pdTRUE) {
        ESP_LOGE(UART_TAG, "Failed to acquire initial SD log buffer");
        vTaskDelete(NULL);
        return;
    }

    while (1){
        uint32_t notification_value = 0;
        if (uxQueueMessagesWaiting(s_app_command_queue) == 0 &&
            xTaskNotifyWait(0,
                            UART_RX_NOTIFICATION | UART_COMMAND_NOTIFICATION,
                            &notification_value,
                            get_log_buffer_wait_ticks()) != pdTRUE) {
            flush_sd_log_buffer_after_timeout();
            continue;
        }

        if ((notification_value & UART_RX_NOTIFICATION) != 0) {
            flush_sd_log_buffer_after_timeout();
            
            uint8_t *p_filled_buffer = (active_buffer_idx == 0) ? &rx_buffer_b[0] : &rx_buffer_a[0];
            uint8_t *p_next_buffer   = (active_buffer_idx == 0) ? &rx_buffer_a[0] : &rx_buffer_b[0];

            memset(p_next_buffer, 0x00, BUF_SIZE);
            packet_count++;
            esp_err_t err = uhci_receive(uhci_ctrl, p_next_buffer, BUF_SIZE);
            printf("\n Packet Count : %d\n", packet_count);
            if (err != ESP_OK) {
                esp_rom_printf("Failed to re-arm UHCI reception: %s", esp_err_to_name(err));
            }

            if (last_received_size > 0) {
                const size_t received_size = (last_received_size < BUF_SIZE)
                    ? (size_t)last_received_size : BUF_SIZE;
                esp_rom_printf("Successfully captured block of size: %u bytes",
                         (unsigned)received_size);
                // for (size_t i = 0; i < received_size; i++) {
                //     printf("%02X ", p_filled_buffer[i]);
                // }
                // printf("\n");
                last_received_size = 0;

                if (accumulated_length + received_size <= sizeof(accumulated_packet)) {
                    memcpy(accumulated_packet + accumulated_length,
                           p_filled_buffer, received_size);
                    accumulated_length += received_size;
                } else {
                    esp_rom_printf("UART packet accumulator overflow; resetting");
                    accumulated_length = 0;
                    memset(p_filled_buffer, 0xFF, BUF_SIZE);
                    vTaskDelay(pdMS_TO_TICKS(1)); 
                    continue;
                }
                memset(p_filled_buffer, 0xFF, BUF_SIZE);

                if (accumulated_length < 6) {
                    vTaskDelay(pdMS_TO_TICKS(1)); 
                    continue;
                }

                packet_length = ((size_t)accumulated_packet[5] >> 1) + 9;
                if (packet_length > BUF_SIZE) {
                    esp_rom_printf("Generated packet length %u exceeds transmit buffer\n",
                           (unsigned)packet_length);
                    accumulated_length = 0;
                    vTaskDelay(pdMS_TO_TICKS(1)); 
                    continue;
                }
                if (packet_length > accumulated_length) {
                    esp_rom_printf("UART packet incomplete: expected %u bytes, accumulated %u\n",
                           (unsigned)packet_length, (unsigned)accumulated_length);
                    vTaskDelay(pdMS_TO_TICKS(1)); 
                    continue;
                }
                printf("\n");
                // for(size_t i = 0; i < 10; i++){
                //     printf("Packet Type : %d\n", (accumulated_packet[i]>>1) & 0x7F);
                // }
                
                if(((accumulated_packet[3] >> 1)& 0x7F )== LOG_Packet_TYPE){
                    Log_Packet_Flag = true;
                }

                if(!Log_Packet_Flag){
                    for (size_t i = 0; i < packet_length; i++) {
                        // esp_rom_printf("Accumulated Packet [%02lu] : 0x%02X\n", (unsigned long)i, accumulated_packet[i]);
                        Receiver1(&sIOT_COMM, accumulated_packet[i]);
                        // printf("Index [%02lu] : 0x%02X\n", (unsigned long)i, DG_TXB[i]);
                        // printf("Index [%02lu] : 0x%02X\n", (unsigned long)i, sIOT_COMM.TX_DATA[i]);
                        // printf("ID Location [%02X]\n", sIOT_COMM.TX_DATA_INDEX_POSITIONS[i]);
                    }

                    if (accumulated_length > packet_length) {
                        memmove(accumulated_packet, accumulated_packet + packet_length,
                                accumulated_length - packet_length);
                    }
                    accumulated_length -= packet_length;

                    if (!sIOT_COMM.RX_DATA_RECEIVED || sIOT_COMM.RX_COMM_ERR) {
                        esp_rom_printf("UART packet validation failed");
                        sIOT_COMM.RX_DATA_RECEIVED = false;
                        sIOT_COMM.RX_COMM_ERR = false;
                        vTaskDelay(pdMS_TO_TICKS(1)); 
                        continue;
                    }

                    packet_length = sIOT_COMM.RX_DATA_MAX;
                    if (packet_length > sizeof(sIOT_COMM.RX_DATA) ||
                        sIOT_COMM.RX_DATA_INDEX_COUNTS > MAX_IDinPACKET) {
                        esp_rom_printf("Decoded UART packet exceeds limits");
                        sIOT_COMM.RX_DATA_RECEIVED = false;
                        sIOT_COMM.RX_COMM_ERR = false;
                        vTaskDelay(pdMS_TO_TICKS(1)); 
                        continue;
                    }

                    total_length = (packet_length * 2) + P_HEADER_SIZE + sIOT_COMM.RX_DATA_INDEX_COUNTS;
                    if (total_length > sizeof(ACT) || total_length + 6 > sizeof(TXB)) {
                        esp_rom_printf("Encoded UART response exceeds limits: %u", (unsigned)total_length);
                        sIOT_COMM.RX_DATA_RECEIVED = false;
                        sIOT_COMM.RX_COMM_ERR = false;
                        vTaskDelay(pdMS_TO_TICKS(1)); 
                        continue;
                    }
                    display_data_length = packet_length;
                    display_total_length = total_length;
                    display_index_count = sIOT_COMM.RX_DATA_INDEX_COUNTS;
                    memcpy(display_data, sIOT_COMM.RX_DATA, display_data_length);
                    memcpy(display_index_positions,
                           sIOT_COMM.RX_DATA_INDEX_POSITIONS,
                           display_index_count);
                    display_data_valid = true;
                    // else{
                    //     printf("Total Length Of Packet: %d\n", total_length);
                    // }
                    if(sIOT_COMM.RX_DATA_RECEIVED){
                    esp_rom_printf("--- Data Receiving Success ---\n");
                    }
                    else{
                        esp_rom_printf("--- Data Receiving Failed ---\n");
                    }
                    sIOT_COMM.RX_DATA_RECEIVED = false;
                    sIOT_COMM.RX_COMM_ERR = false;
                }
                else{
                    if (!validate_log_packet_crc(accumulated_packet, packet_length)) {
                        ESP_LOGW(UART_TAG, "Log packet CRC validation failed; dropping packet");
                        if (accumulated_length > packet_length) {
                            memmove(accumulated_packet,
                                    accumulated_packet + packet_length,
                                    accumulated_length - packet_length);
                        }
                        accumulated_length -= packet_length;
                        Log_Packet_Flag = false;
                        vTaskDelay(pdMS_TO_TICKS(1));
                        continue;
                    }

                    // Add timestamp to the log packet and Packet Count
                    time_t current_time = time(NULL);
                    log_state.TimeStamp = (uint32_t)current_time;
                    log_state.Packet_Count++;
                    log_state.Packet_Length = packet_length + 9;
                    bool log_packet_buffered = false;
                    memset(log_state.Packet_BUF, 0x00, sizeof(log_state.Packet_BUF));
                    // Start Characters (1 bytes)
                    log_state.Packet_BUF[0] = APP_START_CHARACTER; // Start Character
                    // Packet Count (4 bytes)
                    log_state.Packet_BUF[1] = (log_state.Packet_Count >> 24) & 0xFF; // Packet Count MSB
                    log_state.Packet_BUF[2] = (log_state.Packet_Count >> 16) & 0xFF; // Packet Count
                    log_state.Packet_BUF[3] = (log_state.Packet_Count >> 8) & 0xFF; // Packet Count
                    log_state.Packet_BUF[4] = log_state.Packet_Count & 0xFF; // Packet Count LSB
                    // Timestamp (4 bytes)
                    log_state.Packet_BUF[5] = (log_state.TimeStamp >> 24) & 0xFF; // Timestamp MSB
                    log_state.Packet_BUF[6] = (log_state.TimeStamp >> 16) & 0xFF; // Timestamp
                    log_state.Packet_BUF[7] = (log_state.TimeStamp >> 8) & 0xFF; // Timestamp
                    log_state.Packet_BUF[8] = log_state.TimeStamp & 0xFF; // Timestamp LSB
                    // Packet Length (1 byte)
                    log_state.Packet_BUF[9] = log_state.Packet_Length; // Packet Length
                    size_t packet_size = 10 + packet_length;
                    if (packet_size <= sizeof(log_state.Packet_BUF)) {
                        memcpy(&log_state.Packet_BUF[10], accumulated_packet, packet_length);
                        if (packet_size <= LOG_BUF_SIZE - log_state.active_buffer_size) {
                            memcpy(log_state.active_buffer + log_state.active_buffer_size,
                                   log_state.Packet_BUF, packet_size);
                            log_state.active_buffer_size += packet_size;
                            log_packet_buffered = true;
                        } else if (packet_size <= LOG_BUF_SIZE) {
                            if (flush_sd_log_buffer()) {
                                memcpy(log_state.active_buffer, log_state.Packet_BUF,
                                       packet_size);
                                log_state.active_buffer_size = packet_size;
                                log_packet_buffered = true;
                                log_state.LogBufOverflow = true;
                                log_state.LogWriteFlag = true;
                            } else {
                                esp_rom_printf("Unable to hand off full SD log buffer\n");
                            }
                        } else {
                            esp_rom_printf("Log packet is larger than the SD log buffer\n");
                        }
                    } else {
                        esp_rom_printf("Log packet exceeds the packet buffer\n");
                    }
                    if (log_packet_buffered) {
                        log_state.last_received_time = esp_timer_get_time();
                    }
                    printf("Log Packet Received\n");
                    if (accumulated_length > packet_length) {
                        memmove(accumulated_packet,
                                accumulated_packet + packet_length,
                                accumulated_length - packet_length);
                    }
                    accumulated_length -= packet_length;
                    Log_Packet_Flag = false;
                }
            }
        }

        if (notification_value & UART_COMMAND_NOTIFICATION ||
            uxQueueMessagesWaiting(s_app_command_queue) > 0) {
            app_command_t command = {0};

            if (xQueueReceive(s_app_command_queue, &command, 0) == pdTRUE) {
                int64_t command_start = esp_timer_get_time();
                ESP_LOGI(UART_TAG, "Processing app command type=%u packet=%u",
                         (unsigned)command.type, (unsigned)command.packet_type);
                // printf("Received app command: type=%d request_id=%lu table=%s version=%s\n",
                //        command.type, 
                //        (unsigned long)command.request_id,
                //        command.table_number,
                //        command.version);
                if(command.packet_type == Display_Packet_TYPE){
                    if (!display_data_valid) {
                        ESP_LOGW(UART_TAG, "Cannot answer display request: no valid display data");
                        continue;
                    }

                    memset(ACT, 0x00, 256);
                    // Start Characters (2 bytes)
                    ACT[0] = APP_START_CHARACTER; 
                    ACT[1] = APP_START_CHARACTER;
                    // Product Version (8 bytes)
                    for(size_t i = 0, j = 2; i < PRODUCT_VERSION_SIZE; i++, j+=2){
                        putByte(&ACT[j], (uint8_t)PRODUCT_VERSION[i]);
                    }
                    putByte(&ACT[18], (uint8_t)ESP32); // Destination
                    putByte(&ACT[20], (uint8_t)APP);   // Source
                    putByte(&ACT[22], (uint8_t)Display_Packet_TYPE); // Packet Type
                    putByte(&ACT[24], (uint8_t)Display_Packet_TYPE); // Table Number
                    const uint16_t display_payload_length =
                        (uint16_t)((display_data_length * 2) + display_index_count + 2);
                    putByte(&ACT[26], (uint8_t)(display_payload_length >> 8)); // Length high byte
                    putByte(&ACT[28], (uint8_t)(display_payload_length & 0xFF)); // Length low byte
                    bool layout_valid = true;
                    for(size_t i = P_HEADER_SIZE, j = 0, k = 0, cnt = 0;
                        i < display_total_length; ){
                        if(k < display_index_count &&
                        i == (display_index_positions[k] + P_HEADER_SIZE + cnt + j)){
                            ACT[i] = '$';
                            cnt++;
                            k++;
                            i++;
                        }
                        else{
                            if (j >= display_data_length || i + 1 >= display_total_length) {
                                esp_rom_printf("Invalid encoded packet layout\n");
                                layout_valid = false;
                                break;
                            }
                            putByte(&ACT[i], display_data[j]);
                            i+=2;
                            j++;
                        }
                    }
                    if (!layout_valid) {
                        sIOT_COMM.RX_DATA_RECEIVED = false;
                        sIOT_COMM.RX_COMM_ERR = false;
                        vTaskDelay(pdMS_TO_TICKS(1)); 
                        continue;
                    }
                    putByte(&ACT[display_total_length], (uint8_t)(VALID_PACKET)); // Valid Packet Flag

                    CRC = 0xFFFF; // CRC Initialization
                    for (size_t i = 0; i < display_total_length + 2; i++) {
                        // printf("0x%02X\n",ACT[i]);
                        CRC = FIND_CRC(CRC, ACT[i]);
                    }
                    memset(TXB, 0x00, 256);
                    memcpy(TXB, ACT, display_total_length + 2);
                    putByte(&TXB[display_total_length + 2], (uint8_t)(CRC >> 8) & 0xFF);
                    putByte(&TXB[display_total_length + 4], (uint8_t)(CRC >> 0) & 0xFF);
                    esp_rom_printf("CRC : [0x%02X], Length = %d\n", CRC, display_total_length);

                    server_packet_t send_packet = {0};
                    send_packet.length = (display_total_length + 6);
                    if (send_packet.length > sizeof(send_packet.data)) {
                        esp_rom_printf("Response packet too large: %u bytes\n", (unsigned)send_packet.length);
                        vTaskDelay(pdMS_TO_TICKS(1)); 
                        continue;
                    }
                    memcpy(send_packet.data, TXB, send_packet.length);
                    esp_rom_printf("TXB response hex: ");
                    for (size_t i = 0; i < send_packet.length && i < 32; i++) {
                        esp_rom_printf("%02X ", send_packet.data[i]);
                    }
                    esp_rom_printf("\n");

                    app_response_t response = {0};
                    response.request_id = command.request_id;
                    response.success = true;
                    response.packet = send_packet;
                    esp_rom_printf("Inside the COMMAND Queue\n");
                    if (xQueueSend(s_app_response_queue, &response, 0) != pdTRUE) {
                        esp_rom_printf("Failed to queue outbound server packet\n");
                    } else {
                        esp_rom_printf("Queued outbound server packet of length %u\n", (unsigned)response.packet.length);
                    }
                    // printf("Server Packet\n");
                    // for (size_t i = 0; i < ((total_length)+6); i++) {
                    // 	printf("0x%02X,\n",TXB[i]);
                    // }
                    elapsed_us = esp_timer_get_time() - command_start;
                    ESP_LOGI("", "Function took %lld us", (long long)elapsed_us);

                }
                else if(command.packet_type == Timestamp_Packet_TYPE){
                    ESP_LOGE("", "Timestamp Request Received\n");
                    printf("Timestamp Request Received\n");
                    esp_err_t result = set_system_time_from_timestamp(command.timestamp);
                    CRC = 0xFFFF; // CRC Initialization
                    packet_length = 0; // No additional data for timestamp response
                    memset(ACT, 0x00, sizeof(ACT));
                    memset(TXB, 0x00, sizeof(TXB));
                    // Start Characters (2 bytes)
                    ACT[0] = APP_START_CHARACTER; 
                    ACT[1] = APP_START_CHARACTER;
                    // Product Version (8 bytes)
                    for(size_t i = 0, j = 2; i < PRODUCT_VERSION_SIZE; i++, j+=2){
                        putByte(&ACT[j], (uint8_t)PRODUCT_VERSION[i]);
                    }

                    putByte(&ACT[18], (uint8_t)APP); // Destination
                    putByte(&ACT[20], (uint8_t)ESP32);   // Source
                    putByte(&ACT[22], (uint8_t)Timestamp_Packet_TYPE); // Packet Type
                    putByte(&ACT[24], (uint8_t)0); // Table Number
                    const size_t timestamp_payload_length = 2; // The status byte is encoded as two ASCII hex characters.
                    putByte(&ACT[26], (uint8_t)((timestamp_payload_length >> 8) & 0xFF)); // Length high byte
                    putByte(&ACT[28], (uint8_t)(timestamp_payload_length & 0xFF)); // Length low byte
                    
                    if(result == ESP_OK){
                        putByte(&ACT[P_HEADER_SIZE], (uint8_t)VALID_PACKET); // Success
                        printf("Timestamp Set Successfully \n");
                    } else {
                        putByte(&ACT[P_HEADER_SIZE], (uint8_t)INVALID_PACKET); // Failure
                        printf("Timestamp Set Failed \n");
                    }
                    const size_t timestamp_status_length = P_HEADER_SIZE + timestamp_payload_length;
                    for (size_t i = 0; i < timestamp_status_length; i++) {
                        CRC = FIND_CRC(CRC, ACT[i]);
                    }
                    memset(TXB, 0x00, sizeof(TXB));
                    memcpy(TXB, ACT, timestamp_status_length);
                    putByte(&TXB[timestamp_status_length], (uint8_t)((CRC >> 8) & 0xFF));
                    putByte(&TXB[timestamp_status_length + 2], (uint8_t)(CRC & 0xFF));
                    server_packet_t time_packet = {0};
                    time_packet.length = timestamp_status_length + 4;
                    memcpy(time_packet.data, TXB, time_packet.length);
                    app_response_t response = {0};
                    response.request_id = command.request_id;
                    response.success = (result == ESP_OK);
                    response.packet = time_packet;
                    if (xQueueSend(s_app_response_queue, &response, 0) == pdTRUE) {
                        printf("Timestamp Response Queued Successfully\n");
                    } else {
                        printf("Failed to queue timestamp response packet\n");
                    }
                }
                else if(command.packet_type == APP_COMMAND_LOG_REQUEST){
                        if (command.log_file_number > 9999U) {
                            reject_log_request(&command,
                                               "Log file number exceeds the four-digit protocol field");
                            continue;
                        }
                        if (!log_download_file_selected ||
                            log_download_file_number != command.log_file_number) {
                            log_download_file_number = command.log_file_number;
                            log_download_offset = 0;
                            log_last_chunk_size = 0;
                            log_download_file_selected = true;
                        }

                        size_t requested_offset = 0;
                        if (command.ACKNACK == 0x01) {
                            requested_offset =
                                log_download_offset + log_last_chunk_size;
                        }

                        char log_file_path[40];
                        ESP_LOGI("", "\nFILE Number : %lu\n", command.log_file_number);
                        if (sd_log_get_file_path(command.log_file_number,
                                                 log_file_path,
                                                 sizeof(log_file_path)) != ESP_OK) {
                            reject_log_request(&command,
                                               "Failed to build log file path");
                            continue;
                        }
                        FILE *log_file = fopen(log_file_path, "rb");
                        if (log_file == NULL) {
                            ESP_LOGE(UART_TAG,
                                     "Failed to open log file for reading: %s (errno=%d)",
                                     log_file_path, errno);
                            reject_log_request(&command, "Log file open failed");
                            continue;
                        }
                        if (fseek(log_file, 0, SEEK_END) != 0) {
                            fclose(log_file);
                            reject_log_request(&command,
                                               "Failed to seek to end of log file");
                            continue;
                        }
                        long log_file_size = ftell(log_file);
                        if (log_file_size < 0) {
                            fclose(log_file);
                            reject_log_request(&command,
                                               "Failed to get log file size");
                            continue;
                        }
                        ESP_LOGI(UART_TAG, "Opened log file %s (%ld bytes)",
                                 log_file_path, log_file_size);
                        if (requested_offset > (size_t)log_file_size) {
                            requested_offset = (size_t)log_file_size;
                        }

                        size_t packet_capacity =
                            (sizeof(LOG_PACKET_BUF) < SERVER_PACKET_MAX_SIZE)
                                ? sizeof(LOG_PACKET_BUF) : SERVER_PACKET_MAX_SIZE;
                        if (packet_capacity < 36) {
                            fclose(log_file);
                            reject_log_request(&command,
                                               "Log response packet buffer is too small");
                            continue;
                        }
                        size_t log_packet_size = (size_t)log_file_size - requested_offset;
                        size_t max_payload_size = packet_capacity - 36;
                        if (log_packet_size > max_payload_size) {
                            log_packet_size = max_payload_size;
                        }

                        if (fseek(log_file, (long)requested_offset, SEEK_SET) != 0) {
                            fclose(log_file);
                            reject_log_request(&command,
                                               "Failed to seek to requested log offset");
                            continue;
                        }

                        memset(LOG_PACKET_BUF, 0x00, sizeof(LOG_PACKET_BUF));       
                        size_t log_bytes_read =
                            fread(&LOG_PACKET_BUF[32], 1, log_packet_size, log_file);
                        bool log_read_error = ferror(log_file) != 0;
                        fclose(log_file);
                        if (log_read_error) {
                            reject_log_request(&command,
                                               "Failed to read requested log data");
                            continue;
                        }
                        log_packet_size = log_bytes_read;

                        LOG_PACKET_BUF[0] = APP_START_CHARACTER; // Start Character
                        LOG_PACKET_BUF[1] = APP_START_CHARACTER; // Start Character
                        for(size_t i = 0, j = 2; i < PRODUCT_VERSION_SIZE; i++, j+=2){
                            putByte(&LOG_PACKET_BUF[j], (uint8_t)PRODUCT_VERSION[i]);
                        }
                        putByte(&LOG_PACKET_BUF[18], (uint8_t)APP); // Destination
                        putByte(&LOG_PACKET_BUF[20], (uint8_t)ESP32); // Source
                        putByte(&LOG_PACKET_BUF[22], (uint8_t)APP_COMMAND_LOG_REQUEST); // Packet Type
                        LOG_PACKET_BUF[24] = (uint8_t)('0' + command.log_file_number / 1000U);
                        LOG_PACKET_BUF[25] = (uint8_t)('0' + (command.log_file_number / 100U) % 10U);
                        LOG_PACKET_BUF[26] = (uint8_t)('0' + (command.log_file_number / 10U) % 10U);
                        LOG_PACKET_BUF[27] = (uint8_t)('0' + command.log_file_number % 10U);
                        // putByte(&LOG_PACKET_BUF[24], (uint8_t)(log_download_file_number >> 8) & 0xFF); // Table Number
                        // putByte(&LOG_PACKET_BUF[26], (uint8_t)(log_download_file_number & 0xFF));
                        putByte(&LOG_PACKET_BUF[28], (uint8_t)(log_packet_size >> 8) & 0xFF);
                        putByte(&LOG_PACKET_BUF[30], (uint8_t)(log_packet_size & 0xFF));
                        CRC = 0xFFFF;
                        for (size_t i = 0; i < (log_packet_size + 32); i++) {
                            CRC = FIND_CRC(CRC, LOG_PACKET_BUF[i]);
                        }
                        putByte(&LOG_PACKET_BUF[(log_packet_size + 32)],
                                (uint8_t)((CRC >> 8) & 0xFF));
                        putByte(&LOG_PACKET_BUF[(log_packet_size + 34)],
                                (uint8_t)(CRC & 0xFF));
                        server_packet_t log_packet = {0};
                        log_packet.length = log_packet_size + 36;
                        memcpy(log_packet.data, LOG_PACKET_BUF, log_packet.length);
                        app_response_t response = {0};
                        response.request_id = command.request_id;
                        response.success = true;
                        response.packet = log_packet;
                    // Queue the log packet for the TCP connection task to send to the app.
                    if (xQueueSend(s_app_response_queue, &response, 0) != pdTRUE) {
                        ESP_LOGE(UART_TAG, "Failed to queue log response packet");
                    } else {
                        ESP_LOGI(UART_TAG, "Queued log response packet (%zu bytes)",
                                 response.packet.length);
                        log_download_offset = requested_offset;
                        log_last_chunk_size = log_packet_size;
                        if (log_packet_size == 0) {
                            log_download_offset = 0;
                            log_last_chunk_size = 0;
                        }
                    }
                }
		    }
        }
        vTaskDelay(pdMS_TO_TICKS(5)); 
    }    
}

void init_uart_gdma(void){
    // Initialize UART with GDMA
    uart_config_t uart_cfg = {
        .baud_rate = 115200,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(UART_PORT, &uart_cfg));
    ESP_ERROR_CHECK(uart_set_rx_timeout(UART_PORT, 100));
    ESP_ERROR_CHECK(uart_set_pin(UART_PORT, TX_PIN, RX_PIN, -1, -1));

    // Create synchronization primitives for the SD log pipeline.
    sd_buf_a_free_sem = xSemaphoreCreateBinary();
    sd_buf_b_free_sem = xSemaphoreCreateBinary();
    if (sd_buf_a_free_sem == NULL || sd_buf_b_free_sem == NULL ||
        xSemaphoreGive(sd_buf_a_free_sem) != pdTRUE ||
        xSemaphoreGive(sd_buf_b_free_sem) != pdTRUE) {
        ESP_LOGE(UART_TAG, "Failed to initialize SD log buffer semaphores.");
        return;
    }
    // UHCI Controller Config & Initialization
    uhci_controller_config_t uhci_cfg = {
        .uart_port = UART_PORT,                 
        .tx_trans_queue_depth = 30,             
        .max_transmit_size = BUF_SIZE,          
        .max_receive_internal_mem = BUF_SIZE,   
        .dma_burst_size = 4,
        .rx_eof_flags.idle_eof = 1,        
        .rx_eof_flags.length_eof = 1,           
    };

    ESP_ERROR_CHECK(uhci_new_controller(&uhci_cfg, &uhci_ctrl));

    uhci_event_callbacks_t cbs = {
        .on_rx_trans_event = rx_complete_callback,
    };
    ESP_ERROR_CHECK(uhci_register_event_callbacks(uhci_ctrl, &cbs, NULL));

    if (xTaskCreate(vUARTDataProcessingTask, "UART_Processor", 4096, NULL, 6,
                    &uart_data_task_handle) != pdPASS) {
        ESP_LOGE(UART_TAG, "Failed to create UART processing task");
        return;
    }
    ESP_LOGI(UART_TAG, "UART GDMA Pipeline Configured Successfully.");

    // Fire initial hardware reception using first ping buffer
    ESP_ERROR_CHECK(uhci_receive(uhci_ctrl, &rx_buffer_a[0], BUF_SIZE));
    
}
