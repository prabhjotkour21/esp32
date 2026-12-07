//===============[Include Headers]==============
#ifndef MAIN_UART_H
#define MAIN_UART_H


#include <stdio.h>
#include "driver/uart.h"
#include "driver/uhci.h"
#include "driver/gpio.h"
#include "com.h"
#include "sd_card.h"

//==============[UART GDMA PINS]==============
#define UART_PORT        UART_NUM_1
#define RX_PIN           5
#define TX_PIN           4
#define BUF_SIZE         (128)


//==============[UART GDMA Variables]==============
extern uhci_controller_handle_t uhci_ctrl;
extern SemaphoreHandle_t xBufferSem;
extern uint8_t rx_buffer_a[BUF_SIZE];
extern uint8_t rx_buffer_b[BUF_SIZE];
extern volatile int active_buffer_idx;
extern uint32_t last_received_size;

#define LOG_FILE_PATH "/sdcard/log_data.bin"

struct log_state_t {
    uint8_t *active_buffer;
    size_t active_buffer_size;
    uint8_t Packet_Length;
    uint32_t Packet_Count;
    uint32_t TimeStamp;
    int64_t last_received_time;
    uint8_t Packet_BUF[256];
    bool LogWriteFlag;
    bool LogBufOverflow;
};

extern struct log_state_t log_state;
extern TaskHandle_t receiver_task_handle;
extern uint8_t SD_BUF_A[LOG_BUF_SIZE];
extern uint8_t SD_BUF_B[LOG_BUF_SIZE];
extern uint8_t LOG_PACKET_BUF[LOG_BUF_SIZE];

void sd_log_buffer_write_complete(uint8_t *buffer);

void init_uart_gdma(void);

#endif // MAIN_UART_H