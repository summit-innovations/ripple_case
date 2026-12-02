#pragma once
#include <stdint.h>

#define ESP32_SERIAL Serial7 

// ---------------------------------------------------------------- Mics ----
// Wiring (Breadboard Prototype Design Summary, updated Nov 23):
//   pin 8  (RX_DATA0): mic 3 (L/R->GND, ch 0), mic 4 (L/R->3.3V, ch 1)
//   pin 6  (RX_DATA1): mic 1 (L/R->GND, ch 2), mic 2 (L/R->3.3V, ch 3)
//   pin 9  (RX_DATA2): mic 5 (L/R->GND, ch 4), mic 6 (L/R->3.3V, ch 5)
//   pin 32 (RX_DATA3): mic 7 (L/R->GND, ch 6), spare ch 7
//   All mics: SCK -> pin 21 (BCLK1), WS -> pin 20 (LRCLK1), VDD 3.3V, GND
constexpr int NUM_MICS = 7;

// MIC_CHANNEL[mic number - 1] = AudioInputI2SOct channel that mic lands on.
constexpr uint8_t MIC_CHANNEL[NUM_MICS] = { 2, 3, 0, 1, 4, 5, 6 };

// Per-mic gain trim (linear). Leave at 1.0 until you calibrate with a tone
// from straight ahead (+y): scale each mic so all read the same level.
constexpr float MIC_GAIN[NUM_MICS] = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };

// Mic used for OMNI mode (unprocessed). Mic 7 = apex of the inner triangle.
constexpr int OMNI_MIC = 6;   // zero-based (mic 7)

// --------------------------------------------------------------- Output ----
// I2S2 to the nRF5340 DK: pin 4 BCLK2, pin 3 LRCLK2, pin 2 OUT2 (data).
// Same mono beam on left and right.
constexpr float OUTPUT_GAIN_DB_DEFAULT = 0.0f;
// ---------------------------------------------------------------- ESP32 ----
// Command link to the XIAO ESP32-S3: Serial1, pins 0 (RX1) / 1 (TX1).
constexpr uint32_t ESP32_BAUD = 1000000;
