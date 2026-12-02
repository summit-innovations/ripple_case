// Ripple case: Teensy 4.1 superdirective beamformer
// 7 INMP441 mics -> filter-and-sum beam -> I2S2 -> nRF5340 DK
//
// Power on -> INIT -> IDLE. The ESP32-S3 sends START over UART -> STREAMING,
// and STOP -> back to IDLE. See src/app/state_machine.h.
// The USB serial monitor accepts the same commands, for bench testing.
#include <Arduino.h>
#include "config.h"
#include "app/state_machine.h"
#include "comms/esp32_link.h"

static Esp32Link esp32(ESP32_SERIAL, pipeline);

// USB serial console: same commands as the ESP32 link.
static void pollUsbConsole() {
    static char buf[64];
    static uint8_t len = 0;
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c != '\n') { if (len < sizeof(buf) - 1) buf[len++] = c; continue; }
        buf[len] = '\0';
        len = 0;
        if (buf[0]) esp32.handleLine(buf, Serial);
    }
}

void setup() {
    Serial.begin(115200);
    sm.begin();                       // INIT (clocks, buffers, pull-downs) -> IDLE
    esp32.begin(ESP32_BAUD);          // now listening for START / STOP

    elapsedMillis t;                  // let USB serial attach, without blocking forever
    while (!Serial && t < 1500) {}
    Serial.printf("Ripple beamformer: state %s, waiting for START from the ESP32\n",
                  RippleSM::name(sm.state()));
}

void loop() {
    esp32.poll();                     // START / STOP arrive here and drive the state machine
    pollUsbConsole();
}
