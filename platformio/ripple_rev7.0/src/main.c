// #include "freertos/FreeRTOS.h"
// #include "freertos/task.h"
// #include "driver/gpio.h"
// #include "driver/i2c_master.h"
// #include "esp_log.h"
// #include "esp_chip_info.h"
// #include "esp_flash.h"
// #include "esp_heap_caps.h"
// #include "esp_idf_version.h"
// #include "led.h"
// #include "hw_pins.h"
// #include "ble.h"
#include "esp_err.h"
#include "app.h"

static const char *TAG = "main";


// void configure_pins(void) {
    // ESP_LOGI(TAG, 
    //     "LED pin config result: %s", 
    //     esp_err_to_name(led_init_pin(HW_BATT_LED, GPIO_MODE_OUTPUT, GPIO_PULLUP_ENABLE, GPIO_PULLDOWN_DISABLE, GPIO_INTR_DISABLE)));
    
    // ESP_LOGI(TAG, 
    //     "Battery pin config result: %s", 
    //     esp_err_to_name(led_init_pin(HW_BATT_ALRT, GPIO_MODE_INPUT, GPIO_PULLUP_ENABLE, GPIO_PULLDOWN_DISABLE, GPIO_INTR_ANYEDGE)));

    // ESP_LOGI(TAG, 
    //     "nRF5340 UART config result: %s",
    //     esp_err_to_name(uart_init(HW_NRF_UART_PORT, HW_NRF_UART_RX, HW_NRF_UART_TX, HW_NRF_UART_BAUD)));

    // ESP_LOGI(TAG, 
    //     "Teensy 4.1 UART config result: %s",
    //     esp_err_to_name(uart_init(HW_TEENSY_UART_PORT, HW_TEENSY_UART_RX, HW_TEENSY_UART_TX, HW_TEENSY_UART_BAUD)));
    
// }

// void print_config(void)
// {
//     esp_chip_info_t chip;
//     esp_chip_info(&chip);
//     uint32_t flash_size = 0;
//     esp_flash_get_size(NULL, &flash_size);

//     ESP_LOGI(TAG, "ESP-IDF %s, %d cores", esp_get_idf_version(), chip.cores);
//     ESP_LOGI(TAG, "Flash: %lu MB", (unsigned long)(flash_size / (1024 * 1024)));
//     ESP_LOGI(TAG, "PSRAM: %u KB", (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024));
//     ESP_LOGI(TAG, "Free internal RAM: %u KB", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
//     ESP_LOGI(TAG, "FreeRTOS tick: %d Hz", configTICK_RATE_HZ);
// }

void init_tasks(void) {
    // ESP_LOGI(TAG, "App task initialization: %s", esp_err_to_name(app_init()));
    // ESP_LOGI(TAG, "BLE initialization: %s", esp_err_to_name(test_ble_init()));
    ESP_ERROR_CHECK(app_init());
}

int app_main(void) {
    // print_config();
    // configure_pins();
    init_tasks();
    return 0;
}

