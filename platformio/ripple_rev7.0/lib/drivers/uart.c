#include "uart.h"

static const char* TAG = "uart";

// Initialize UART for certain pins and port
esp_err_t uart_init(uart_port_t port, gpio_num_t rx_pin, gpio_num_t tx_pin, uint32_t baud_rate) {
    QueueHandle_t uart_queue;
    // Install UART driver using an event queue here
    ESP_RETURN_ON_ERROR(uart_driver_install(port, UART_RX_SIZE, UART_TX_SIZE, UART_QUEUE_SIZE, &uart_queue, 0), TAG, "Error in driver install");

    uart_config_t uart_config = {
        .baud_rate = baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT
    };
    // Configure UART parameters
    ESP_RETURN_ON_ERROR(uart_param_config(port, &uart_config), TAG, "Error in connection parameters");

    // Set UART pins(TX: IO4, RX: IO5, RTS: IO18, CTS: IO19, DTR: UNUSED, DSR: UNUSED)
    ESP_RETURN_ON_ERROR(uart_set_pin(port, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), 
        TAG, 
        "Error in pin allocation");
    return ESP_OK;
}

// Write via UART
int32_t uart_write(uart_port_t port, char* buffer, uint16_t buffer_len) {
    return uart_write_bytes(port, buffer, buffer_len);
}

// Read via UART
int32_t uart_read(uart_port_t port, char* buffer, uint16_t buffer_len, uint32_t ticks_to_wait){
    return uart_read_bytes(port, buffer, buffer_len, ticks_to_wait);
}