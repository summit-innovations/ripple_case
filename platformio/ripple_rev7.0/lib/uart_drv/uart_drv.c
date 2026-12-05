#include "uart_drv.h"

#include <string.h>
#include "driver/uart.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

static const char *TAG = "uart_drv";

#define UART_DRV_RX_BUF 1024

typedef struct {
    char buf[UART_DRV_LINE_MAX];
    size_t len;
    bool overflow;
} line_state_t;

static line_state_t s_line[UART_NUM_MAX];

esp_err_t uart_drv_init(int port, int tx_pin, int rx_pin, uint32_t baud)
{
    if (port < 0 || port >= UART_NUM_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    const uart_config_t cfg = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    esp_err_t err = uart_driver_install(port, UART_DRV_RX_BUF, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART%d install failed: %s", port, esp_err_to_name(err));
        return err;
    }
    err = uart_param_config(port, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(port, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART%d config failed: %s", port, esp_err_to_name(err));
        return err;
    }

    memset(&s_line[port], 0, sizeof(s_line[port]));
    ESP_LOGI(TAG, "UART%d ready: TX GPIO%d, RX GPIO%d, %lu baud", port, tx_pin, rx_pin,
             (unsigned long)baud);
    return ESP_OK;
}

esp_err_t uart_drv_write_line(int port, const char *text)
{
    size_t n = strlen(text);

    if (uart_write_bytes(port, text, n) != (int)n || uart_write_bytes(port, "\n", 1) != 1) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool uart_drv_read_line(int port, char *buf, size_t size, uint32_t timeout_ms)
{
    line_state_t *ls = &s_line[port];
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(timeout_ms);

    for (;;) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        TickType_t wait = (elapsed >= limit) ? 0 : (limit - elapsed);
        uint8_t c;

        if (uart_read_bytes(port, &c, 1, wait) != 1) {
            return false;   // timed out; the partial line is kept
        }
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            bool ok = !ls->overflow && ls->len > 0;
            if (ok) {
                size_t n = (ls->len < size - 1) ? ls->len : size - 1;
                memcpy(buf, ls->buf, n);
                buf[n] = '\0';
            }
            ls->len = 0;
            ls->overflow = false;
            if (ok) {
                return true;
            }
            continue;
        }
        if (ls->len < UART_DRV_LINE_MAX - 1) {
            ls->buf[ls->len++] = (char)c;
        } else {
            ls->overflow = true;
        }
    }
}

void uart_drv_flush_input(int port)
{
    uart_flush_input(port);
    s_line[port].len = 0;
    s_line[port].overflow = false;
}
