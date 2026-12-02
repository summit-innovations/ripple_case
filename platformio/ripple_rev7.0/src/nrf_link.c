#include "nrf_link.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "uart_drv.h"

static const char *TAG = "nrf_link";

#define NRF_LINK_BAUD        115200
#define NRF_REPLY_TIMEOUT_MS 300
#define NRF_RX_TASK_STACK    3072
#define NRF_RX_TASK_PRIO     4
#define NRF_EVT_QUEUE_LEN    24
#define NRF_REPLY_QUEUE_LEN  4
#define NRF_LINE_MAX         UART_DRV_LINE_MAX

typedef struct {
    char text[48];
} reply_t;

static int s_port = -1;
static QueueHandle_t s_evt_q;
static QueueHandle_t s_reply_q;
static SemaphoreHandle_t s_cmd_lock;

// "AA:BB:CC:DD:EE:FF" (MSB first, as Zephyr prints it) -> LSB-first bytes
static bool addr_from_str(const char *s, uint8_t addr[6])
{
    unsigned int b[6];

    if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        addr[5 - i] = (uint8_t)b[i];
    }
    return true;
}

static void addr_to_str(const uint8_t addr[6], char out[18])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", addr[5], addr[4], addr[3], addr[2],
             addr[1], addr[0]);
}

// Parses "<addr> <type> <rssi> <name...>" into dev. Name may be empty or have spaces.
static bool device_parse(const char *s, nrf_device_t *dev)
{
    char addr[18];
    int type = 0;
    int rssi = 127;
    int name_at = -1;

    memset(dev, 0, sizeof(*dev));
    if (sscanf(s, "%17s %d %d %n", addr, &type, &rssi, &name_at) < 3 || !addr_from_str(addr, dev->addr)) {
        return false;
    }
    dev->addr_type = (uint8_t)(type & 0x01);
    dev->rssi = (int8_t)rssi;
    if (name_at > 0 && (size_t)name_at <= strlen(s)) {
        strncpy(dev->name, s + name_at, NRF_LINK_NAME_MAX);
        dev->name[NRF_LINK_NAME_MAX] = '\0';
    }
    return true;
}

static void line_handle(const char *line)
{
    nrf_evt_t evt;

    memset(&evt, 0, sizeof(evt));

    if (!strncmp(line, "OK ", 3) || !strncmp(line, "ERR ", 4) || !strcmp(line, "PONG")) {
        reply_t r;
        strncpy(r.text, line, sizeof(r.text) - 1);
        r.text[sizeof(r.text) - 1] = '\0';
        (void)xQueueSend(s_reply_q, &r, 0);
        return;
    }

    if (!strcmp(line, "READY")) {
        evt.type = NRF_EVT_READY;
    } else if (!strcmp(line, "SCANDONE")) {
        evt.type = NRF_EVT_SCAN_DONE;
    } else if (!strncmp(line, "DEV ", 4)) {
        evt.type = NRF_EVT_DEVICE;
        if (!device_parse(line + 4, &evt.dev)) {
            ESP_LOGW(TAG, "Bad DEV line: %s", line);
            return;
        }
    } else if (!strncmp(line, "STATE ", 6)) {
        int ls = 0;
        int err = 0;
        int used = 0;

        if (sscanf(line + 6, "%d %d %n", &ls, &err, &used) < 2 || used <= 0 ||
            !device_parse(line + 6 + used, &evt.dev)) {
            ESP_LOGW(TAG, "Bad STATE line: %s", line);
            return;
        }
        evt.type = NRF_EVT_STATE;
        evt.link_state = (nrf_link_state_t)ls;
        evt.error = (uint8_t)err;
    } else {
        ESP_LOGW(TAG, "Unknown line from nRF: %s", line);
        return;
    }

    if (xQueueSend(s_evt_q, &evt, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full, dropped: %s", line);
    }
}

static void rx_task(void *arg)
{
    char line[NRF_LINE_MAX];

    (void)arg;
    for (;;) {
        if (uart_drv_read_line(s_port, line, sizeof(line), 1000)) {
            ESP_LOGD(TAG, "<- %s", line);
            line_handle(line);
        }
    }
}

// Sends cmd_line and waits for "OK <name>" / "ERR <name> <code>".
static uint8_t request(const char *cmd_line, const char *name)
{
    reply_t r;
    char ok[24];
    char err[24];
    uint8_t code = NRF_RES_TIMEOUT;
    const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(NRF_REPLY_TIMEOUT_MS);

    snprintf(ok, sizeof(ok), "OK %s", name);
    snprintf(err, sizeof(err), "ERR %s ", name);

    xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
    xQueueReset(s_reply_q);   // drop stale replies
    ESP_LOGD(TAG, "-> %s", cmd_line);
    if (uart_drv_write_line(s_port, cmd_line) != ESP_OK) {
        xSemaphoreGive(s_cmd_lock);
        return NRF_RES_ERROR;
    }

    for (;;) {
        TickType_t now = xTaskGetTickCount();
        if (now >= deadline || xQueueReceive(s_reply_q, &r, deadline - now) != pdTRUE) {
            break;   // timeout
        }
        if (!strcmp(r.text, ok)) {
            code = NRF_RES_OK;
            break;
        }
        if (!strncmp(r.text, err, strlen(err))) {
            code = (uint8_t)atoi(r.text + strlen(err));
            break;
        }
        // Reply to something else (e.g. a late one): keep waiting.
    }
    xSemaphoreGive(s_cmd_lock);

    if (code != NRF_RES_OK) {
        ESP_LOGW(TAG, "%s -> code %u", cmd_line, code);
    }
    return code;
}

esp_err_t nrf_link_init(int port, int tx_pin, int rx_pin)
{
    esp_err_t err = uart_drv_init(port, tx_pin, rx_pin, NRF_LINK_BAUD);
    if (err != ESP_OK) {
        return err;
    }

    s_port = port;
    s_evt_q = xQueueCreate(NRF_EVT_QUEUE_LEN, sizeof(nrf_evt_t));
    s_reply_q = xQueueCreate(NRF_REPLY_QUEUE_LEN, sizeof(reply_t));
    s_cmd_lock = xSemaphoreCreateMutex();
    if (!s_evt_q || !s_reply_q || !s_cmd_lock) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(rx_task, "nrf_link_rx", NRF_RX_TASK_STACK, NULL, NRF_RX_TASK_PRIO, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

uint8_t nrf_link_scan(uint8_t seconds)
{
    char cmd[16];
    snprintf(cmd, sizeof(cmd), "SCAN %u", seconds);
    return request(cmd, "SCAN");
}

uint8_t nrf_link_scan_stop(void)
{
    return request("SCANSTOP", "SCANSTOP");
}

uint8_t nrf_link_connect(const uint8_t addr[6], uint8_t addr_type)
{
    char cmd[40];
    char a[18];

    addr_to_str(addr, a);
    snprintf(cmd, sizeof(cmd), "CONNECT %s %u", a, addr_type & 0x01);
    return request(cmd, "CONNECT");
}

uint8_t nrf_link_disconnect(void)
{
    return request("DISCONNECT", "DISCONNECT");
}

void nrf_link_request_status(void)
{
    xSemaphoreTake(s_cmd_lock, portMAX_DELAY);
    (void)uart_drv_write_line(s_port, "STATUS");
    xSemaphoreGive(s_cmd_lock);
}

bool nrf_link_take_event(nrf_evt_t *evt)
{
    return xQueueReceive(s_evt_q, evt, 0) == pdTRUE;
}
