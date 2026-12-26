// Exercise the production radio queue and timing-frame scheduler without a radio.
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

typedef void *QueueHandle_t;
typedef void *spi_device_handle_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_OK 0
#define SPI2_HOST 2
#define SPI_DMA_CH_AUTO 0
#define GPIO_MODE_INPUT 0
#define GPIO_MODE_OUTPUT 1
typedef struct { uint64_t pin_bit_mask; int mode; } gpio_config_t;
typedef struct { int length; const void *tx_buffer; void *rx_buffer; } spi_transaction_t;
typedef struct { int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num; } spi_bus_config_t;
typedef struct { int clock_speed_hz, spics_io_num, queue_size; } spi_device_interface_config_t;
typedef struct { int unused; } esp_netif_ip_info_t, esp_netif_dns_info_t;
typedef struct { int unused; } httpd_req_t;
typedef void *httpd_handle_t;
typedef int esp_err_t;

static int64_t tick;
static int64_t esp_timer_get_time(void) { return tick; }
static int xQueueSend(QueueHandle_t q, const void *p, int wait);
static int xQueueReceive(QueueHandle_t q, void *p, int wait);
static void xQueueReset(QueueHandle_t q);
static QueueHandle_t xQueueCreate(int count, size_t size) { abort(); }
static int xTaskCreate(void (*fn)(void *), const char *name, int size, void *arg,
                       int priority, void *handle) { abort(); }
static void vTaskDelay(int ticks) { abort(); }
static void vTaskDelete(void *task) { abort(); }
static int gpio_get_level(int pin) { abort(); }
static void gpio_set_level(int pin, int level) { abort(); }
static void gpio_set_direction(int pin, int mode) { abort(); }
static void gpio_config(const gpio_config_t *cfg) { abort(); }
static int spi_device_transmit(spi_device_handle_t dev, spi_transaction_t *t) { abort(); }
static int spi_bus_initialize(int host, spi_bus_config_t *bus, int dma) { abort(); }
static int spi_bus_add_device(int host, spi_device_interface_config_t *dev,
                              spi_device_handle_t *spi) { abort(); }

#include "radio.c"

settings_t settings;
static mapping_t mock_clock;
static uint32_t ip;
static int64_t refined_utc;
static packet_t queued_packet;
static bool queued;

static int xQueueSend(QueueHandle_t q, const void *p, int wait)
{
    if (queued)
        return 0;
    queued_packet = *(const packet_t *)p;
    queued = true;
    return pdTRUE;
}
static int xQueueReceive(QueueHandle_t q, void *p, int wait)
{
    if (!queued)
        return 0;
    *(packet_t *)p = queued_packet;
    queued = false;
    return pdTRUE;
}
static void xQueueReset(QueueHandle_t q) { queued = false; }
mapping_t snapshot(void) { return mock_clock; }
uint32_t local_address(void) { return ip; }
int64_t pps_event_ns(int64_t event) { return refined_utc; }
void note(const char *fmt, ...) {}
void remote_time(unsigned slot, mapping_t m) { abort(); }
void remember_radio_reference(unsigned slot, int64_t edge) { abort(); }
void discard_radio_edges(void) { abort(); }
int64_t radio_edge_ns(bool tx, bool done) { abort(); }
bool current_position(position_t *p)
{
    *p = (position_t){.lat = 48.2, .lon = 16.4, .quality = 1};
    return BOARD_GNSS;
}

static bool request_ntp(void)
{
    return send_ntp_beacon(settings.lora_netid, settings.lora_pwr);
}

int main(void)
{
    settings = (settings_t){.lora_tx = 1, .lora_sf = 7, .lora_bw = 0, .lora_cr = 1,
                            .lora_addr = 42, .lora_netid = 9, .lora_pwr = 14};
    uint8_t address[] = {192, 168, 1, 104};
    memcpy(&ip, address, sizeof ip);
    online = true;
    tick = SECOND;
    mock_clock = (mapping_t){.source = PPS, .tick = tick, .utc = 1800000000LL * SECOND};
    packet_t packet;
    int64_t air = frame_airtime_us(7, 0, 1);
    // Disabled periodic broadcasts must not stop explicitly requested ones.
    assert(!next_packet(&packet));
    assert(send_ntp_beacon(9, 4) && !request_ntp());
    // The packet timestamp is calculated at dispatch, not at request time.
    tick += 250000;
    assert(next_packet(&packet) && timing_tx && packet.size == RADIO_FRAME);
    assert(packet.dbm == 4 && packet.bytes[0] == 9 && packet.bytes[1] == 123);
    assert(packet.bytes[12] == 4 && !next_slot);
    int64_t end = (utc_at(mock_clock, tick) + air) * 1000;
    assert(llabs(ntp_read_ns(packet.bytes + 50) - end) <= 1);
    assert(!ntp_read_ns(packet.bytes + 34));
    complete_time((tick + air) * 1000);
    assert(regular_history.tx == end && ntp_sent == 1);
    // Refine TxDone at the next PPS even when the automatic scheduler is off.
    refined_utc = end + 123;
    assert(!next_packet(&packet) && regular_history.tx == refined_utc && !regular_history.edge);
    int64_t first_refined = refined_utc;
    refined_utc = 0;
    tick += SECOND;
    assert(request_ntp() && next_packet(&packet) && timing_tx);
    assert(llabs(ntp_read_ns(packet.bytes + 34) - first_refined) <= 1);
    assert(packet.dbm == 14 && !next_slot);
    complete_time((tick + air) * 1000);

    // Alternate manual network IDs must never carry another network's TxDone.
    // The configured-network stream survives the alternate tests unchanged.
    int64_t regular_end = regular_history.tx;
    tick += 200000;
    assert(send_ntp_beacon(10, MAX_TX_DBM) && next_packet(&packet) && timing_tx);
    assert(packet.bytes[0] == 10 && packet.dbm == MAX_TX_DBM);
    assert(!ntp_read_ns(packet.bytes + 34) && regular_history.tx == regular_end);
    assert(!memcmp(packet.bytes + 2, &ip, 4));
    complete_time((tick + air) * 1000);
    int64_t alternate_end = alternate_history.tx;
    tick += 200000;
    assert(send_ntp_beacon(10, 4) && next_packet(&packet) && timing_tx);
    assert(packet.bytes[0] == 10 && packet.dbm == 4);
    assert(llabs(ntp_read_ns(packet.bytes + 34) - alternate_end) <= 1);
    complete_time((tick + air) * 1000);
    tick += 100000;
    assert(send_ntp_beacon(11, 14) && next_packet(&packet) && timing_tx);
    assert(packet.bytes[0] == 11 && !ntp_read_ns(packet.bytes + 34));
    complete_time((tick + air) * 1000);
    assert(request_ntp() && next_packet(&packet) && timing_tx);
    assert(packet.bytes[0] == 9 && packet.dbm == 14);
    assert(llabs(ntp_read_ns(packet.bytes + 34) - regular_end) <= 1);
    assert(!next_slot);
    complete_time((tick + air) * 1000);

    // A one-shot outside the periodic slot must not consume or move the slot.
    settings.ntp_broadcast = 16;
    assert(request_ntp() && next_packet(&packet) && timing_tx && !next_slot);
    mock_clock.tick = tick;
    mock_clock.utc = 1800000016LL * SECOND;
    assert(next_packet(&packet) && timing_tx && next_slot == mock_clock.utc);
    assert(packet.bytes[0] == settings.lora_netid && packet.dbm == settings.lora_pwr);
    assert(!next_packet(&packet));

    // TX permission, readiness, IP and loop prevention still apply.
    assert(!send_ntp_beacon(256, 14));
    assert(!send_ntp_beacon(9, MAX_TX_DBM + 1));
    assert(!send_ntp_beacon(9, 3));
    settings.lora_tx = 0;
    assert(!request_ntp());
    settings.lora_tx = 1;
    transmitting = true;
    assert(!request_ntp());
    transmitting = false;
    paused = true;
    assert(!request_ntp());
    paused = false;
    online = false;
    assert(!request_ntp());
    online = true;
    uint32_t saved_ip = ip;
    ip = 0;
    assert(!request_ntp());
    ip = saved_ip;
    mock_clock.source = RADIO_TIME;
    assert(!request_ntp());
    mock_clock.source = PPS;
    mock_clock.holdover = true;
    assert(!request_ntp());
    mock_clock.holdover = false;
    settings.ntp_broadcast = 1;
    settings.lora_sf = 12;
    assert(!request_ntp());
    settings.ntp_broadcast = 0;
    settings.lora_sf = 7;
    // A queued request is revalidated by the radio owner before sending.
    assert(request_ntp());
    mock_clock.holdover = true;
    assert(!next_packet(&packet) && !queued);
    mock_clock.holdover = false;
    // A GNSS-less board may originate a beacon from a live IP NTP reference.
    mock_clock.source = IP_TIME;
    mock_clock.stratum = 3;
    mock_clock.valid_until = tick + SECOND;
    assert(request_ntp() && next_packet(&packet) && timing_tx && packet.bytes[11] == 3);
    mock_clock.source = PPS;
    // Text beacons remain regular framed messages, not NTP packets.
    if (BOARD_GNSS) {
        assert(send_beacon() && next_packet(&packet) && !timing_tx);
        assert(packet.bytes[1] == 42 && packet.bytes[2] == 9 && packet.bytes[3] == 0x11 &&
               packet.dbm == 14);
        assert(radio_send_beacon(0xabcd, 255, 4) && next_packet(&packet) && !timing_tx);
        assert(packet.bytes[0] == 0xab && packet.bytes[1] == 0xcd &&
               packet.bytes[2] == 255 && packet.dbm == 4);
        assert(!radio_send_beacon(65536, 9, 14));
        assert(!radio_send_beacon(42, 256, 14));
        assert(!radio_send_beacon(42, 9, MAX_TX_DBM + 1));
        assert(!radio_send_beacon(42, 9, 3));
    } else
        assert(!send_beacon());
    puts("FARID manual radio beacon tests passed");
}
