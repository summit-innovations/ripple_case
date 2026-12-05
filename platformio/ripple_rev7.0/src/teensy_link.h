#pragma once
// UART link to the Teensy 4.1 beamformer (Serial7, 1 Mbaud). Protocol:
// firmware/teensy-uart-protocol.md. Request/response, called from the app task.
#include <stdbool.h>
#include "esp_err.h"

esp_err_t teensy_link_init(int port, int tx_pin, int rx_pin);

// START: beamformer output on. Retries 3 times; false if the Teensy never answered.
bool teensy_link_start(void);

// STOP: beamformer output silent.
bool teensy_link_stop(void);

// STATUS: *streaming = true if the Teensy reports state=STREAMING,
// *clock_ok = true if it sees the nRF5340's I2S clock. False on no answer.
bool teensy_link_status(bool *streaming, bool *clock_ok);
