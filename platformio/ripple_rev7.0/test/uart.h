#include <stdint.h>
#include "esp_err.h"
#include "driver/uart.h"
#include "driver/gpio.h"

#define UART_RX_SIZE 1024 //bytes
#define UART_TX_SIZE 256 //bytes
#define UART_QUEUE_SIZE 10

// Initialize UART for certain pins and port
esp_err_t uart_init(uart_port_t port, gpio_num_t rx_pin, gpio_num_t tx_pin, uint32_t baud_rate);

// Write via UART
int32_t uart_write(uart_port_t port, char* buffer, uint16_t buffer_len);

// Read via UART
int32_t uart_read(uart_port_t port, char* buffer, uint16_t buffer_len, uint32_t ticks_to_wait);