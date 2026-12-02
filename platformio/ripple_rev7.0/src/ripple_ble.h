#pragma once
// Ripple Control GATT service (phone <-> ESP32), as specified in
// app/ripple-app-CLAUDE.md: Status (read/notify), Devices (notify),
// Command (write), Result (notify). NimBLE peripheral.
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define RBLE_NAME_MAX 20

typedef enum {
    RBLE_OP_START_SCAN = 0x01,
    RBLE_OP_STOP_SCAN = 0x02,
    RBLE_OP_CONNECT = 0x03,
    RBLE_OP_DISCONNECT = 0x04,
    RBLE_OP_GET_STATUS = 0x05,
} rble_opcode_t;

typedef enum {
    RBLE_RES_OK = 0,
    RBLE_RES_UNKNOWN_OPCODE = 1,
    RBLE_RES_BAD_ARGS = 2,
    RBLE_RES_BUSY = 3,
    RBLE_RES_NRF_TIMEOUT = 4,
    RBLE_RES_NRF_ERROR = 5,
    RBLE_RES_NOT_CONNECTED = 6,
    RBLE_RES_BAD_VERSION = 7,
} rble_result_t;

typedef struct {
    uint8_t seq;
    uint8_t opcode;
    uint8_t parse_result;   // RBLE_RES_OK, or why the command is invalid
    uint8_t duration_sec;   // START_SCAN
    uint8_t addr[6];        // CONNECT, LSB first
    uint8_t addr_type;      // CONNECT
} rble_cmd_t;

typedef struct {
    uint8_t link_state;     // 0 idle .. 5 error
    uint8_t addr[6];        // LSB first, all zeros = none
    uint8_t addr_type;
    int8_t rssi;            // 127 = unknown
    uint8_t error_code;
    char name[RBLE_NAME_MAX + 1];
} rble_status_t;

typedef struct {
    uint8_t addr[6];
    uint8_t addr_type;
    int8_t rssi;
    char name[RBLE_NAME_MAX + 1];
} rble_device_t;

// NVS + NimBLE + GATT table + host task.
esp_err_t ripple_ble_init(void);

bool ripple_ble_is_synced(void);
bool ripple_ble_is_connected(void);

// Start advertising (also restarted automatically after every disconnect).
void ripple_ble_advertise(void);

// Next command written by the phone. Check cmd->parse_result before using it.
bool ripple_ble_take_command(rble_cmd_t *cmd);

// Result notification for a command.
void ripple_ble_send_result(uint8_t seq, uint8_t opcode, uint8_t code);

// Store the Status value and notify the phone if it subscribed.
void ripple_ble_set_status(const rble_status_t *status);

// Devices notification (scan_done = true marks the end of a scan).
void ripple_ble_send_device(const rble_device_t *dev, bool scan_done);
