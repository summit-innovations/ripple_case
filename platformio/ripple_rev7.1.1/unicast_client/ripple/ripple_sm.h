#pragma once
/*
 * Ripple control state machine for the nRF5340 (LE Audio gateway).
 *
 *   start drivers,
 *   configure pins
 *        |
 *        v
 *     [INIT] --(READY to ESP32)--> [WAIT_ESP32] --SCAN--> [POLL] <-----------------+
 *                                       |                 |  ^ no device selected |
 *                                       +----CONNECT------+  |                     |
 *                                                         v  |                     |
 *                                                     [CONNECT] --unable--> [CONNECT_FAILED]
 *                                                         |  ^ while not connected (send message)
 *                                      connected (LE Audio stream up)
 *                                      Mealy: I2S clocks start -> Teensy capture,
 *                                             STATE streaming -> ESP32 starts the beam
 *                                                         v
 *                                                      [STREAM] --link lost / DISCONNECT--> [POLL]
 *
 * The ESP32-S3 drives it over UART (ripple_link). Pairing, service discovery,
 * codec setup and LC3 streaming stay in Nordic's unicast client; this module
 * only decides when to scan, what to connect to, and reports progress.
 */

/* Start the UART link and the state machine thread. Call once from main()
 * after Bluetooth and the audio system are initialized.
 */
int ripple_sm_init(void);
