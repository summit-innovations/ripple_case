#pragma once
// UART link to the nRF5340 (LE Audio gateway). Line protocol:
// firmware/ripple-control-protocol.md. A background task reads the UART and
// splits replies (OK/ERR/PONG) from events (READY/DEV/SCANDONE/STATE).
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define NRF_LINK_NAME_MAX 20

// Result codes (same numbers as the phone app's Result codes)
#define NRF_RES_OK            0
#define NRF_RES_UNKNOWN       1
#define NRF_RES_BAD_ARGS      2
#define NRF_RES_BUSY          3
#define NRF_RES_TIMEOUT       4
#define NRF_RES_ERROR         5
#define NRF_RES_NOT_CONNECTED 6

typedef enum {
    NRF_LS_IDLE = 0,
    NRF_LS_SCANNING = 1,
    NRF_LS_CONNECTING = 2,
    NRF_LS_CONNECTED = 3,
    NRF_LS_STREAMING = 4,
    NRF_LS_ERROR = 5,
} nrf_link_state_t;

typedef enum {
    NRF_EVT_READY,      // nRF booted (or rebooted)
    NRF_EVT_DEVICE,     // hearing device found while polling
    NRF_EVT_SCAN_DONE,  // polling stopped
    NRF_EVT_STATE,      // link state changed (or answer to a STATUS request)
} nrf_evt_type_t;

typedef struct {
    uint8_t addr[6];    // LSB first, as in the phone app protocol
    uint8_t addr_type;  // 0 public, 1 random
    int8_t rssi;        // 127 = unknown
    char name[NRF_LINK_NAME_MAX + 1];
} nrf_device_t;

typedef struct {
    nrf_evt_type_t type;
    nrf_link_state_t link_state;  // NRF_EVT_STATE
    uint8_t error;                // NRF_EVT_STATE, NRF_RES_* code
    nrf_device_t dev;             // NRF_EVT_DEVICE, and the target for NRF_EVT_STATE
} nrf_evt_t;

esp_err_t nrf_link_init(int port, int tx_pin, int rx_pin);

// Commands. Each waits for the nRF's OK/ERR and returns a NRF_RES_* code.
uint8_t nrf_link_scan(uint8_t seconds);   // 0 = nRF default (10 s)
uint8_t nrf_link_scan_stop(void);
uint8_t nrf_link_connect(const uint8_t addr[6], uint8_t addr_type);
uint8_t nrf_link_disconnect(void);

// Ask for the current state; the answer arrives as an NRF_EVT_STATE event.
void nrf_link_request_status(void);

// Next event from the nRF, if any (never blocks).
bool nrf_link_take_event(nrf_evt_t *evt);
