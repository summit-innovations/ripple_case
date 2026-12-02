// #include "driver/gpio.h"

// // Define pins for UART connection with nRF5340
// #define HW_NRF_UART_PORT     1
// #define HW_NRF_UART_TX       (gpio_num_t) 1    // D0
// #define HW_NRF_UART_RX       (gpio_num_t) 2    // D1
// #define HW_NRF_UART_BAUD     115200

// // Define pins for UART connection with Teensy 4.1
// #define HW_TEENSY_UART_PORT  2
// #define HW_TEENSY_UART_TX    (gpio_num_t) 7    // D8
// #define HW_TEENSY_UART_RX    (gpio_num_t) 8    // D9
// #define HW_TEENSY_UART_BAUD  115200

// // Define pins for battery
// #define HW_BATT_I2C_PORT     (i2c_port_num_t) 0
// #define HW_BATT_I2C_SDA      (gpio_num_t) 5    // D4
// #define HW_BATT_I2C_SCL      (gpio_num_t) 6    // D5
// #define HW_BATT_I2C_HZ       100000 // Standard speed, 100kHz

// // Define pins for LED
// #define HW_BATT_LED          (gpio_num_t) 4    // D3
// #define HW_BATT_ALRT         (gpio_num_t) 9    // D10, active-low, open-drain

#pragma once
// XIAO ESP32-S3 pin map (GPIO numbers). Merge into your existing hw_pins.h;
// only the names used by app.c are listed here.

// nRF5340 DK link (UART1, 115200 8N1)
#define PIN_NRF_UART_TX     1   // D0 -> nRF5340 DK P1.11 (UARTE2 RX)
#define PIN_NRF_UART_RX     2   // D1 <- nRF5340 DK P1.10 (UARTE2 TX)

// Teensy 4.1 link (UART2, 1 Mbaud 8N1)
#define PIN_TEENSY_UART_TX  7   // D8 -> Teensy pin 28 (RX7)
#define PIN_TEENSY_UART_RX  8   // D9 <- Teensy pin 29 (TX7)

// Battery (not used by app.c yet)
#define PIN_BATT_LED        4   // D3
#define PIN_GAUGE_SDA       5   // D4
#define PIN_GAUGE_SCL       6   // D5
#define PIN_GAUGE_ALERT     9   // D10
