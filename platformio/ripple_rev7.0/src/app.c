/* app.c */
#include "app.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_check.h"
#include "hw_pins.h"
#include "ripple_ble.h"
#include "nrf_link.h"
#include "teensy_link.h"

static const char *TAG = "app";

#define APP_NRF_UART_PORT       UART_NUM_1
#define APP_TEENSY_UART_PORT    UART_NUM_2
#define APP_CONNECT_TIMEOUT_MS  35000   // nRF gives up at 30 s; this is the backstop
#define APP_TEENSY_CHECK_MS     2000    // STREAM: re-send START if the Teensy reset
#define APP_DEVICE_FIFO_LEN     16

typedef enum {
    APP_INIT,
    APP_ADVERTISE,
    APP_POLL,
    APP_SELECT_DEVICE,
    APP_STREAM,
} APP_STATES;

// Everything that happened since the last tick, gathered before the transitions.
typedef struct {
    bool phone_connected;
    bool have_cmd;
    rble_cmd_t cmd;
    bool nrf_state_changed;    // a STATE (or READY) event arrived this tick
} app_inputs_t;

static APP_STATES current_state;
static rble_status_t s_status = {.link_state = NRF_LS_IDLE, .rssi = 127};  // mirror of the nRF
static TickType_t s_connect_deadline;
static TickType_t s_next_teensy_check;

// Devices found while polling, waiting to go to the phone ("buffer")
static rble_device_t s_dev_fifo[APP_DEVICE_FIFO_LEN];
static uint8_t s_dev_head, s_dev_count;
static bool s_scan_done_pending;

// ------------------------------------------------------------------ Helpers --
static void device_fifo_push(const nrf_device_t *d)
{
    if (s_dev_count == APP_DEVICE_FIFO_LEN) {
        return;   // phone is slower than the scan: drop, it will be re-reported on rename
    }
    rble_device_t *slot = &s_dev_fifo[(s_dev_head + s_dev_count) % APP_DEVICE_FIFO_LEN];
    memcpy(slot->addr, d->addr, 6);
    slot->addr_type = d->addr_type;
    slot->rssi = d->rssi;
    strncpy(slot->name, d->name, RBLE_NAME_MAX);
    slot->name[RBLE_NAME_MAX] = '\0';
    s_dev_count++;
}

static void device_fifo_clear(void)
{
    s_dev_head = 0;
    s_dev_count = 0;
    s_scan_done_pending = false;
}

static void status_from_nrf(const nrf_evt_t *evt)
{
    s_status.link_state = (uint8_t)evt->link_state;
    s_status.error_code = evt->error;
    memcpy(s_status.addr, evt->dev.addr, 6);
    s_status.addr_type = evt->dev.addr_type;
    s_status.rssi = evt->dev.rssi;
    strncpy(s_status.name, evt->dev.name, RBLE_NAME_MAX);
    s_status.name[RBLE_NAME_MAX] = '\0';
}

static void status_set_error(uint8_t code)
{
    s_status.link_state = NRF_LS_ERROR;
    s_status.error_code = code;
    ripple_ble_set_status(&s_status);
}

static bool deadline_passed(TickType_t deadline)
{
    return (int32_t)(xTaskGetTickCount() - deadline) >= 0;
}

// Read all inputs for this tick. nRF events update the Status mirror right away
// so the phone always sees the nRF's real state.
static void inputs_read(app_inputs_t *in)
{
    nrf_evt_t evt;

    memset(in, 0, sizeof(*in));
    in->phone_connected = ripple_ble_is_connected();
    in->have_cmd = ripple_ble_take_command(&in->cmd);

    while (nrf_link_take_event(&evt)) {
        switch (evt.type) {
        case NRF_EVT_READY:
            ESP_LOGW(TAG, "nRF5340 (re)started");
            memset(&s_status, 0, sizeof(s_status));
            s_status.rssi = 127;
            ripple_ble_set_status(&s_status);
            in->nrf_state_changed = true;
            break;
        case NRF_EVT_STATE:
            status_from_nrf(&evt);
            ripple_ble_set_status(&s_status);
            in->nrf_state_changed = true;
            break;
        case NRF_EVT_DEVICE:
            device_fifo_push(&evt.dev);
            break;
        case NRF_EVT_SCAN_DONE:
            s_scan_done_pending = true;
            break;
        }
    }
}

// Commands that behave the same in every state. Returns true if handled.
static bool command_common(const rble_cmd_t *cmd)
{
    if (cmd->parse_result != RBLE_RES_OK) {
        ripple_ble_send_result(cmd->seq, cmd->opcode, cmd->parse_result);
        return true;
    }
    if (cmd->opcode == RBLE_OP_GET_STATUS) {
        ripple_ble_send_result(cmd->seq, cmd->opcode, RBLE_RES_OK);
        ripple_ble_set_status(&s_status);   // forces a fresh Status notify
        nrf_link_request_status();          // and refresh from the nRF
        return true;
    }
    return false;
}

// Stop streaming in the right order: nRF5340 first (stops LE Audio and the
// I2S clocks), then the Teensy (beamformer output off).
static uint8_t stream_stop(void)
{
    uint8_t code = nrf_link_disconnect();
    s_status.link_state = NRF_LS_IDLE;   // the nRF's STATE line confirms it shortly
    if (!teensy_link_stop()) {
        ESP_LOGW(TAG, "Teensy did not acknowledge STOP");
    }
    return code;
}

// --------------------------------------------------------- State machine --
static void app_tick(void)
{
    app_inputs_t in;
    const rble_cmd_t *cmd = &in.cmd;
    uint8_t code;

    inputs_read(&in);
    if (in.have_cmd && command_common(cmd)) {
        in.have_cmd = false;
    }

    // Transitions
    switch (current_state) {
    case APP_INIT:
        if (ripple_ble_is_synced()) {
            current_state = APP_ADVERTISE;
            ripple_ble_advertise();
            nrf_link_request_status();   // learn the nRF's state (it may already be streaming)
        }
        break;

    case APP_ADVERTISE:
        if (s_status.link_state == NRF_LS_STREAMING) {
            // nRF is streaming with no phone (bonded reconnect or ESP32 reboot)
            if (!teensy_link_start()) {
                ESP_LOGW(TAG, "Teensy did not acknowledge START");
            }
            current_state = APP_STREAM;
            s_next_teensy_check = xTaskGetTickCount() + pdMS_TO_TICKS(APP_TEENSY_CHECK_MS);
        } else if (in.phone_connected) {
            // The app starts polling with START_SCAN when the user opens the
            // device list; here we only push the current Status.
            current_state = APP_POLL;
            device_fifo_clear();
            ripple_ble_set_status(&s_status);
            nrf_link_request_status();
        }
        break;

    case APP_POLL:
        if (in.have_cmd && cmd->opcode == RBLE_OP_START_SCAN) {
            device_fifo_clear();
            code = nrf_link_scan(cmd->duration_sec);
            ripple_ble_send_result(cmd->seq, cmd->opcode, code);
        } else if (in.have_cmd && cmd->opcode == RBLE_OP_STOP_SCAN) {
            ripple_ble_send_result(cmd->seq, cmd->opcode, nrf_link_scan_stop());
        } else if (in.have_cmd && cmd->opcode == RBLE_OP_CONNECT) {
            // Device selected: nRF stops polling and connects to that device
            code = nrf_link_connect(cmd->addr, cmd->addr_type);
            ripple_ble_send_result(cmd->seq, cmd->opcode, code);
            if (code == NRF_RES_OK) {
                current_state = APP_SELECT_DEVICE;
                s_connect_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(APP_CONNECT_TIMEOUT_MS);
            }
        } else if (in.have_cmd && cmd->opcode == RBLE_OP_DISCONNECT) {
            ripple_ble_send_result(cmd->seq, cmd->opcode, RBLE_RES_NOT_CONNECTED);
        } else if (s_status.link_state == NRF_LS_CONNECTING ||
                   s_status.link_state == NRF_LS_CONNECTED) {
            // nRF reconnected to a bonded device by itself
            current_state = APP_SELECT_DEVICE;
            s_connect_deadline = xTaskGetTickCount() + pdMS_TO_TICKS(APP_CONNECT_TIMEOUT_MS);
        } else if (s_status.link_state == NRF_LS_STREAMING) {
            if (!teensy_link_start()) {
                ESP_LOGW(TAG, "Teensy did not acknowledge START");
            }
            current_state = APP_STREAM;
            s_next_teensy_check = xTaskGetTickCount() + pdMS_TO_TICKS(APP_TEENSY_CHECK_MS);
        } else if (!in.phone_connected) {
            (void)nrf_link_scan_stop();   // nobody to show results to
            device_fifo_clear();
            current_state = APP_ADVERTISE;
        }
        break;

    case APP_SELECT_DEVICE:
        if (in.have_cmd && cmd->opcode == RBLE_OP_DISCONNECT) {
            ripple_ble_send_result(cmd->seq, cmd->opcode, nrf_link_disconnect());
            s_status.link_state = NRF_LS_IDLE;   // the nRF's STATE line confirms it shortly
            current_state = APP_POLL;
        } else if (in.have_cmd) {
            ripple_ble_send_result(cmd->seq, cmd->opcode, RBLE_RES_BUSY);
        } else if (s_status.link_state == NRF_LS_STREAMING) {
            // Connected: start the Teensy (nRF already clocks I2S), then stream
            if (!teensy_link_start()) {
                ESP_LOGW(TAG, "Teensy did not acknowledge START");
            }
            current_state = APP_STREAM;
            s_next_teensy_check = xTaskGetTickCount() + pdMS_TO_TICKS(APP_TEENSY_CHECK_MS);
        } else if (in.nrf_state_changed && (s_status.link_state == NRF_LS_ERROR ||
                                            s_status.link_state == NRF_LS_IDLE ||
                                            s_status.link_state == NRF_LS_SCANNING)) {
            // Unable to connect (the nRF already sent the error in Status)
            current_state = in.phone_connected ? APP_POLL : APP_ADVERTISE;
        } else if (deadline_passed(s_connect_deadline)) {
            (void)nrf_link_disconnect();
            status_set_error(NRF_RES_TIMEOUT);
            current_state = in.phone_connected ? APP_POLL : APP_ADVERTISE;
        }
        break;

    case APP_STREAM:
        if (in.have_cmd && cmd->opcode == RBLE_OP_DISCONNECT) {
            ripple_ble_send_result(cmd->seq, cmd->opcode, stream_stop());
            current_state = in.phone_connected ? APP_POLL : APP_ADVERTISE;
        } else if (in.have_cmd) {
            ripple_ble_send_result(cmd->seq, cmd->opcode, RBLE_RES_BUSY);
        } else if (in.nrf_state_changed && s_status.link_state != NRF_LS_STREAMING &&
                   s_status.link_state != NRF_LS_CONNECTED) {
            // Hearing device disconnected: nRF has already stopped, stop the Teensy
            if (!teensy_link_stop()) {
                ESP_LOGW(TAG, "Teensy did not acknowledge STOP");
            }
            current_state = in.phone_connected ? APP_POLL : APP_ADVERTISE;
        }
        // Phone disconnecting does not stop the audio.
        break;

    default:
        current_state = APP_ADVERTISE;
        break;
    }

    // A command no state used (e.g. START_SCAN while advertising)
    if (in.have_cmd && current_state == APP_ADVERTISE) {
        ripple_ble_send_result(cmd->seq, cmd->opcode, RBLE_RES_BUSY);
    }

    // Actions
    switch (current_state) {
    case APP_INIT:
    case APP_ADVERTISE:
    case APP_SELECT_DEVICE:
        // Do nothing
        break;

    case APP_POLL:
        // Pull info from the buffer and send it to the phone
        while (s_dev_count > 0) {
            ripple_ble_send_device(&s_dev_fifo[s_dev_head], false);
            s_dev_head = (s_dev_head + 1) % APP_DEVICE_FIFO_LEN;
            s_dev_count--;
        }
        if (s_scan_done_pending) {
            ripple_ble_send_device(NULL, true);
            s_scan_done_pending = false;
        }
        break;

    case APP_STREAM:
        // Keep the Teensy streaming (it comes back up in IDLE after a reset)
        if (deadline_passed(s_next_teensy_check)) {
            bool streaming = false;
            bool clock_ok = false;

            s_next_teensy_check = xTaskGetTickCount() + pdMS_TO_TICKS(APP_TEENSY_CHECK_MS);
            if (teensy_link_status(&streaming, &clock_ok)) {
                if (!streaming) {
                    ESP_LOGW(TAG, "Teensy is idle while streaming, re-sending START");
                    (void)teensy_link_start();
                }
                if (!clock_ok) {
                    ESP_LOGW(TAG, "Teensy sees no I2S clock from the nRF5340");
                }
            }
        }
        break;

    default:
        current_state = APP_ADVERTISE;
        break;
    }
}

static void app_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();

    for (;;) {
        app_tick();
        vTaskDelayUntil(&last, pdMS_TO_TICKS(APP_PERIOD_MS));
    }
}

// Initialize app state machine
esp_err_t app_init(void)
{
    ESP_RETURN_ON_ERROR(nrf_link_init(APP_NRF_UART_PORT, PIN_NRF_UART_TX, PIN_NRF_UART_RX),
                        TAG, "nRF link");
    ESP_RETURN_ON_ERROR(teensy_link_init(APP_TEENSY_UART_PORT, PIN_TEENSY_UART_TX,
                                         PIN_TEENSY_UART_RX),
                        TAG, "Teensy link");
    ESP_RETURN_ON_ERROR(ripple_ble_init(), TAG, "BLE");

    esp_log_level_set("nrf_link", ESP_LOG_DEBUG);

    // Teensy starts silent; make sure it isn't left streaming from before a reset.
    (void)teensy_link_stop();

    current_state = APP_INIT;
    if (xTaskCreate(app_task, "App State Machine", APP_TASK_STACK, NULL, APP_TASK_PRIORITY,
                    NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
