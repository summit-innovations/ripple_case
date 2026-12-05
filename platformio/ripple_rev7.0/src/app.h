#pragma once
/* app.h: Ripple Case master controller (ESP32-S3).
 *
 * Phone app --BLE (ripple_ble)--> ESP32 --UART (nrf_link)--> nRF5340 --LE Audio--> hearing aids
 *                                       --UART (teensy_link)--> Teensy 4.1 beamformer
 *
 *   [INIT] --BLE synced / advertise--> [ADVERTISE] --phone connected--> [POLL]
 *                                          ^                    phone gone |  | CONNECT from app
 *                                          +---------------------------+  v
 *                                                                [SELECT_DEVICE]
 *        DISCONNECT from app, or link lost:                 nRF streaming |  | nRF error / timeout
 *        Mealy: nRF DISCONNECT, then Teensy STOP          Mealy: Teensy START |  +--> [POLL]
 *                         [POLL] <------------------------------- [STREAM] <+
 */
#include "esp_err.h"

#define APP_TASK_STACK    4096   // bytes
#define APP_TASK_PRIORITY 3
#define APP_PERIOD_MS     100

// Bring up the UART links and BLE, then start the app state machine task.
esp_err_t app_init(void);


