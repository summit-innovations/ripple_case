#pragma once
// Multi-instance line-oriented UART driver (ESP-IDF). Pins are passed in;
// this module does not know the board. One reader task per port.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define UART_DRV_LINE_MAX 128   // longest line kept, incl. '\0'; longer lines are dropped

// Install the ESP-IDF UART driver on a port: 8N1, no flow control.
esp_err_t uart_drv_init(int port, int tx_pin, int rx_pin, uint32_t baud);

// Send text followed by '\n'.
esp_err_t uart_drv_write_line(int port, const char *text);

// Next complete line (without '\n' / '\r') into buf. Waits up to timeout_ms
// (0 = only what is already buffered). Partial lines are kept between calls.
bool uart_drv_read_line(int port, char *buf, size_t size, uint32_t timeout_ms);

// Drop everything received so far, including a partial line.
void uart_drv_flush_input(int port);
