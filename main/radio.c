#include "tx_power.h"
#include <math.h>
// Fixed 868 MHz profile from Farid radio.py (Heltec V4.3 SX1262 + FEM).
#include "farid.h"
#include "pages.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <string.h>
#include <stdatomic.h>

typedef struct {
    uint8_t size, bytes[255];
    int dbm;
} packet_t;
static QueueHandle_t outbox;
static spi_device_handle_t spi;
static atomic_bool online, transmitting;
static atomic_int power_dbm = DEFAULT_DBM;
static atomic_uint sent, received, errors;
static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
#define HISTORY 7
static char messages[HISTORY][256];
static unsigned count;
static int rssi, snr;

static bool transfer(const uint8_t *cmd, int size, uint8_t *out, int count)
{
    int64_t deadline = esp_timer_get_time() + 250000;
    while (gpio_get_level(13)) {
        if (esp_timer_get_time() > deadline)
            return false;
        vTaskDelay(1);
    }
    uint8_t tx[260] = {0}, rx[260];
    memcpy(tx, cmd, size);
    spi_transaction_t t = {.length = 8 * (size + count), .tx_buffer = tx, .rx_buffer = rx};
    if (spi_device_transmit(spi, &t) != ESP_OK)
        return false;
    if (count)
        memcpy(out, rx + size, count);
    return true;
}
#define CMD(...)                                                                                   \
    do {                                                                                           \
        const uint8_t b[] = {__VA_ARGS__};                                                         \
        if (!transfer(b, sizeof b, NULL, 0))                                                       \
            return false;                                                                          \
    } while (0)
static bool receive(void)
{
    gpio_set_level(5, 0);
    CMD(0x80, 0);
    CMD(0x8c, 0, 8, 0, 255, 1, 0);
    CMD(2, 255, 255);
    CMD(0x82, 255, 255, 255);
    return true;
}
static bool init(void)
{
    gpio_set_level(12, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(12, 1);
    vTaskDelay(pdMS_TO_TICKS(30));
    CMD(0x80, 0);
    CMD(0x97, 2, 0, 1, 0x40);
    CMD(0x89, 127);
    CMD(0x96, 1);
    CMD(0x8a, 1);
    CMD(0x8b, 7, 4, 1, 0);
    CMD(0x0d, 7, 0x40, 0x14, 0x24);
    uint8_t sync[2];
    if (!transfer((uint8_t[]){0x1d, 7, 0x40, 0}, 4, sync, 2) || sync[0] != 0x14 || sync[1] != 0x24)
        return false;
    CMD(0x9d, 1);
    CMD(0x8f, 0, 0);
    CMD(0x98, 216, 218);
    CMD(0x86, 0x36, 0x40, 0, 0);
    CMD(8, 2, 0x63, 2, 0x63, 0, 0, 0, 0);
    gpio_set_level(2, 1);
    return receive();
}
static bool transmit_packet(packet_t *p)
{
    CMD(0x80, 0);
    uint8_t value;
    if (!transfer((uint8_t[]){0x1d, 8, 0xd8, 0}, 4, &value, 1))
        return false;
    CMD(0x0d, 8, 0xd8, value | 0x1e);
    int drive = radio_drive(p->dbm);
    CMD(0x95, drive <= 14 ? 2 : 4, drive <= 14 ? 2 : 7, 0, 1);
    CMD(0x0d, 8, 0xe7, 0x38);
    CMD(0x8e, (uint8_t)drive, 4);
    CMD(0x8c, 0, 8, 0, p->size, 1, 0);
    uint8_t bytes[257] = {0x0e, 0};
    memcpy(bytes + 2, p->bytes, p->size);
    if (!transfer(bytes, p->size + 2, NULL, 0))
        return false;
    CMD(2, 255, 255);
    gpio_set_level(5, 1);
    CMD(0x83, 1, 0xf4, 0);
    return true;
}
static bool poll_radio(bool *busy)
{
    uint8_t irq[2], info[2], data[255], stats[3];
    if (!transfer((uint8_t[]){0x12, 0}, 2, irq, 2))
        return false;
    CMD(2, 255, 255);
    if (*busy) {
        if (irq[1] & 1)
            sent++;
        else
            errors++;
        *busy = false;
        return receive();
    }
    if (irq[1] & 0x60) {
        errors++;
        return true;
    }
    if (!(irq[1] & 2))
        return true;
    if (!transfer((uint8_t[]){0x13, 0}, 2, info, 2) ||
        !transfer((uint8_t[]){0x1e, info[1], 0}, 3, data, info[0]) ||
        !transfer((uint8_t[]){0x14, 0}, 2, stats, 3))
        return false;
    char text[256] = {0};
    int j = 0;
    for (int i = info[0] >= 4 && data[3] == 0x11 ? 4 : 0; i < info[0]; i++)
        if (data[i] >= 32 && data[i] < 127)
            text[j++] = data[i];
    portENTER_CRITICAL(&guard);
    if (j)
        memcpy(messages[count++ % HISTORY], text, sizeof text);
    rssi = stats[0];
    snr = (int8_t)stats[1];
    portEXIT_CRITICAL(&guard);
    received++;
    return true;
}
static void task(void *arg)
{
    online = init();
    bool busy = false;
    int64_t deadline = 0;
    if (online)
        note("SX1262 RX 868 MHz");
    while (online) {
        if (gpio_get_level(14) || (busy && esp_timer_get_time() > deadline)) {
            if (!poll_radio(&busy))
                break;
            transmitting = busy;
        }
        packet_t packet;
        if (!busy && xQueueReceive(outbox, &packet, 0)) {
            if (!transmit_packet(&packet))
                break;
            power_dbm = packet.dbm;
            transmitting = busy = true;
            deadline = esp_timer_get_time() + 2100000;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    online = false;
    gpio_set_level(5, 0);
    gpio_set_level(2, 0);
    note("SX1262 unavailable");
    vTaskDelete(NULL);
}
void radio_start(void)
{
    gpio_config_t outputs = {.pin_bit_mask = (1ULL << 2) | (1ULL << 5) | (1ULL << 7) | (1ULL << 12),
                             .mode = GPIO_MODE_OUTPUT};
    gpio_config(&outputs);
    gpio_set_level(7, 1);
    gpio_set_direction(13, GPIO_MODE_INPUT);
    gpio_set_direction(14, GPIO_MODE_INPUT);
    spi_bus_config_t bus = {.mosi_io_num = 10,
                            .miso_io_num = 11,
                            .sclk_io_num = 9,
                            .quadwp_io_num = -1,
                            .quadhd_io_num = -1};
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 2000000, .spics_io_num = 8, .queue_size = 1};
    outbox = xQueueCreate(1, sizeof(packet_t));
    if (!outbox || spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) ||
        spi_bus_add_device(SPI2_HOST, &dev, &spi) ||
        xTaskCreate(task, "radio", 5120, NULL, 4, NULL) != pdPASS)
        note("SPI unavailable");
}
#ifdef CONFIG_FARID_LORA_TX
#define TX_ENABLED true
#else
#define TX_ENABLED false
#endif
bool radio_send(const char *text, unsigned addr, unsigned net, int dbm)
{
    size_t n = strlen(text);
    if (!TX_ENABLED || !online || radio_drive(dbm) < -9 || !n || n > 249)
        return false;
    for (size_t i = 0; i < n; i++)
        if (text[i] < 32 || text[i] > 126)
            return false;
    packet_t p = {.dbm = dbm, .size = n + 6, .bytes = {addr >> 8, addr, net, 0x11}};
    memcpy(p.bytes + 4, text, n);
    memcpy(p.bytes + 4 + n, "\r\n", 2);
    return xQueueSend(outbox, &p, 0) == pdTRUE;
}
void radio_data(cJSON *o, bool stats)
{
    if (!stats) {
        cJSON *list = cJSON_AddArrayToObject(o, "messages");
        portENTER_CRITICAL(&guard);
        unsigned end = count;
        portEXIT_CRITICAL(&guard);
        for (unsigned i = 0; i < HISTORY && i < end; i++) {
            char msg[256];
            portENTER_CRITICAL(&guard);
            memcpy(msg, messages[(end - 1 - i) % HISTORY], sizeof msg);
            portEXIT_CRITICAL(&guard);
            cJSON_AddItemToArray(list, cJSON_CreateString(msg));
        }
        return;
    }
    portENTER_CRITICAL(&guard);
    int db = rssi, noise = snr;
    portEXIT_CRITICAL(&guard);
    cJSON_AddBoolToObject(o, "online", online);
    cJSON_AddBoolToObject(o, "tx_enabled", TX_ENABLED);
    bool ready = online, busy = transmitting;
    cJSON_AddStringToObject(o, "rx_state", !ready ? "Off" : busy ? "Busy" : "Ready");
    cJSON_AddStringToObject(o, "tx_state", !ready || !TX_ENABLED ? "Off" : busy ? "Busy" : "Ready");
    int power = power_dbm;
    cJSON_AddNumberToObject(o, "tx_dbm", power);
    cJSON_AddNumberToObject(o, "tx_mw", pow(10, power / 10.));
    cJSON_AddStringToObject(o, "profile", "868 MHz SF7 BW125 4/5");
    cJSON_AddNumberToObject(o, "rx", received);
    cJSON_AddNumberToObject(o, "tx", sent);
    cJSON_AddNumberToObject(o, "errors", errors);
    if (received) {
        cJSON_AddNumberToObject(o, "rssi", -db / 2.);
        cJSON_AddNumberToObject(o, "snr", noise / 4.);
    }
}
