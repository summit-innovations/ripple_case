#include "teensy_link.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "uart_drv.h"

static const char *TAG = "teensy_link";

#define TEENSY_BAUD        1000000
#define TEENSY_TIMEOUT_MS  50   // protocol doc: reply within ~50 ms
#define TEENSY_TRIES       3

static int s_port = -1;

// Sends cmd and waits for a line starting with prefix. Copies it into reply.
static bool transact(const char *cmd, const char *prefix, char *reply, size_t size)
{
    char line[UART_DRV_LINE_MAX];

    for (int attempt = 0; attempt < TEENSY_TRIES; attempt++) {
        uart_drv_flush_input(s_port);
        if (uart_drv_write_line(s_port, cmd) != ESP_OK) {
            continue;
        }
        TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(TEENSY_TIMEOUT_MS);
        while (xTaskGetTickCount() < deadline) {
            uint32_t left = pdTICKS_TO_MS(deadline - xTaskGetTickCount());
            if (!uart_drv_read_line(s_port, line, sizeof(line), left ? left : 1)) {
                break;
            }
            if (!strncmp(line, prefix, strlen(prefix))) {
                if (reply) {
                    strncpy(reply, line, size - 1);
                    reply[size - 1] = '\0';
                }
                return true;
            }
        }
    }
    ESP_LOGW(TAG, "No answer to %s", cmd);
    return false;
}

esp_err_t teensy_link_init(int port, int tx_pin, int rx_pin)
{
    s_port = port;
    return uart_drv_init(port, tx_pin, rx_pin, TEENSY_BAUD);
}

bool teensy_link_start(void)
{
    // Matched by prefix, so "OK STATE STREAMING (unchanged)" also counts.
    return transact("START", "OK STATE STREAMING", NULL, 0);
}

bool teensy_link_stop(void)
{
    return transact("STOP", "OK STATE IDLE", NULL, 0);
}

bool teensy_link_status(bool *streaming, bool *clock_ok)
{
    char reply[UART_DRV_LINE_MAX];

    if (!transact("STATUS", "STATUS ", reply, sizeof(reply))) {
        return false;
    }
    *streaming = strstr(reply, "state=STREAMING") != NULL;
    *clock_ok = strstr(reply, "clk=ok") != NULL;
    return true;
}
