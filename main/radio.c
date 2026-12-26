#include "tx_power.h"
#include "ntp_client.h"
#include <math.h>
#include "beacon.h"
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
    bool ntp_request;
    uint8_t ntp_net;
} packet_t;
static QueueHandle_t outbox;
static spi_device_handle_t spi;
static atomic_bool online, transmitting;
static atomic_int power_dbm;
static atomic_bool paused, asleep, running;
static atomic_uint sent, received, errors;
static portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
#define HISTORY 7
static char messages[HISTORY][256];
static unsigned count;
static int rssi, snr;

// The SX1262 drives a single DIO1 line for both completion events. Read
// IRQ status to classify the latched edge, never timestamp the SPI poll.
static ntp_peer_t peers[RADIO_PEERS];
typedef struct {
    int64_t tx, edge;
    int32_t applied;
    uint32_t revision, ip, upstream;
    source_t source;
} tx_history_t;

// Preserve the normal timing stream when a manual test uses another Net ID.
// The alternate stream retains history for its most recently selected Net ID.
static tx_history_t regular_history, alternate_history, *active_history;
static uint8_t alternate_net;
static int64_t next_slot;

static tx_history_t *history_for_net(uint8_t net)
{
    if (net == settings.lora_netid)
        return &regular_history;
    if (net != alternate_net) {
        alternate_history = (tx_history_t){0};
        alternate_net = net;
    }
    return &alternate_history;
}

static void reset_tx_history(void)
{
    regular_history = alternate_history = (tx_history_t){0};
    active_history = NULL;
    next_slot = 0;
}

static bool same_reference(const tx_history_t *h, mapping_t m)
{
    return m.revision == h->revision && m.source == h->source &&
           m.upstream == h->upstream && m.applied_ns == h->applied;
}
static bool timing_tx;
static atomic_uint tx_edges, rx_edges, ntp_samples, ntp_sent, missed_edges;
static int64_t last_edge, last_utc;

static void record_edge(int64_t local, int64_t utc)
{
    portENTER_CRITICAL(&guard);
    last_edge = local;
    last_utc = utc;
    portEXIT_CRITICAL(&guard);
}

static void receive_time(const uint8_t *frame, int64_t edge)
{
    if (!settings.ntp_listen || !edge || frame[0] != settings.lora_netid)
        return;
    uint32_t ip;
    memcpy(&ip, frame + 2, 4);
    ntp_peer_t *slot = peers;
    for (unsigned i = 0; i < sizeof peers / sizeof *peers; i++) {
        if (peers[i].ip == ip) {
            slot = &peers[i];
            break;
        }
        if (peers[i].previous_rx < slot->previous_rx)
            slot = &peers[i];
    }
    ntp_peer_t candidate = slot->ip == ip ? *slot : (ntp_peer_t){0};
    bool accepted =
        radio_sample(&candidate, local_address(), settings.lora_netid, frame, RADIO_FRAME, edge);
    if (candidate.previous_rx == edge) {
        if (slot->ip && slot->ip != ip)
            remote_time(RADIO_SLOT + (slot - peers), (mapping_t){0});
        *slot = candidate;
    }
    if (accepted) {
        record_edge(candidate.local, candidate.utc);
        ntp_samples++;
        remote_time(RADIO_SLOT + (slot - peers), candidate.map);
    } else if (candidate.map.holdover)
        remote_time(RADIO_SLOT + (slot - peers), candidate.map);
    if (candidate.previous_rx == edge)
        remember_radio_reference(RADIO_SLOT + (slot - peers), edge);
}

static void resolve_rx_edges(void)
{
    // Save local PPS interpolation before the four-entry anchor ring turns
    // over. The next frame carrying TxDone may arrive much later.
    if (settings.ntp_listen && BOARD_GNSS && settings.pps) {
        for (unsigned i = 0; i < RADIO_PEERS; i++) {
            ntp_peer_t *p = &peers[i];
            if (p->previous_rx && !p->previous_pps_ns &&
                esp_timer_get_time() - p->previous_rx / 1000 < 3 * SECOND)
                p->previous_pps_ns = pps_event_ns(p->previous_rx);
        }
    }
}

// A manual request is independent of the periodic scheduler. When the
// latter is disabled, advertise the normal 16-second pairing interval.
static unsigned time_interval(bool manual)
{
    return settings.ntp_broadcast ? settings.ntp_broadcast : manual ? 16 : 0;
}

static bool time_reference(mapping_t m, int64_t now, uint32_t ip)
{
    return ip && ip != UINT32_MAX && m.source != RADIO_TIME &&
           strcmp(ntp_reference(&m, now), "LCL");
}

static void resolve_tx_edge(tx_history_t *h)
{
    if (h->edge) {
        int64_t precise = pps_event_ns(h->edge);
        if (precise) {
            h->tx = precise;
            record_edge(h->edge, precise);
            h->edge = 0;
        }
    }
}

static bool time_packet(packet_t *p, bool manual)
{
    // Resolve both timing streams even when periodic broadcasts are disabled.
    resolve_tx_edge(&regular_history);
    resolve_tx_edge(&alternate_history);
    unsigned seconds = time_interval(manual);
    if (!settings.lora_tx || !seconds)
        return false;
    int64_t now = esp_timer_get_time();
    mapping_t m = snapshot();
    uint32_t ip = local_address();
    if (!time_reference(m, now, ip)) {
        reset_tx_history();
        return false;
    }
    int64_t air = frame_airtime_us(settings.lora_sf, settings.lora_bw, settings.lora_cr);
    int64_t interval = seconds * SECOND;
    if (air + 100000 >= interval)
        return false;
    int64_t utc = utc_at(m, now);
    if (!manual) {
        // Spread four consecutive IPv4 hosts evenly across the UTC interval.
        uint8_t octets[4];
        memcpy(octets, &ip, 4);
        int64_t phase = (octets[3] % 4) * interval / 4;
        int64_t slot = (utc - phase) / interval * interval + phase;
        if (slot == next_slot || utc - slot > 100000)
            return false;
        next_slot = slot;
    }
    uint8_t net = manual ? p->ntp_net : settings.lora_netid;
    int dbm = manual ? p->dbm : settings.lora_pwr;
    if (radio_drive(dbm) < -9)
        return false;
    tx_history_t *h = history_for_net(net);
    if (!same_reference(h, m) || h->ip != ip)
        h->tx = h->edge = 0;
    h->revision = m.revision;
    h->applied = m.applied_ns;
    h->upstream = m.upstream;
    h->source = m.source;
    h->ip = ip;
    p->size = RADIO_FRAME;
    p->dbm = dbm;
    p->ntp_request = false;
    if (!broadcast_frame(p->bytes, ip, net, m, now, (utc + air) * 1000, h->tx, seconds))
        return false;
    active_history = h;
    return true;
}

// Only the radio task constructs timing frames, immediately before TX.
// Periodic and manual requests share interleaved TxDone history on the same Net ID.
static bool next_packet(packet_t *p)
{
    timing_tx = time_packet(p, false);
    if (timing_tx)
        return true;
    if (!xQueueReceive(outbox, p, 0))
        return false;
    if (!p->ntp_request)
        return true;
    timing_tx = time_packet(p, true);
    return timing_tx;
}

static void complete_time(int64_t edge)
{
    tx_history_t *h = active_history;
    if (!h)
        return;
    mapping_t m = snapshot();
    h->edge = h->tx = 0;
    if (!edge || !same_reference(h, m) || h->ip != local_address())
        return;
    int64_t us = edge / 1000;
    h->tx = utc_ns_at(&m, us) + edge % 1000;
    if (m.source == PPS)
        h->edge = edge;
    record_edge(edge, h->tx);
    ntp_sent++;
}

static void fem(unsigned pin, int level)
{
    if (BOARD_FEM)
        gpio_set_level(pin, level);
}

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
    fem(5, 0);
    CMD(0x80, 0);
    CMD(0x8c, 0, 8, 0, 255, 1, 0);
    CMD(2, 255, 255);
    discard_radio_edges();
    if (settings.lora_rx)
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
    CMD(0x8b, settings.lora_sf, 4 + settings.lora_bw, settings.lora_cr,
        long_symbols(settings.lora_sf, settings.lora_bw));
    CMD(0x0d, 7, 0x40, 0x14, 0x24);
    uint8_t sync[2];
    if (!transfer((uint8_t[]){0x1d, 7, 0x40, 0}, 4, sync, 2) || sync[0] != 0x14 || sync[1] != 0x24)
        return false;
    CMD(0x9d, 1);
    CMD(0x8f, 0, 0);
    unsigned mhz = 850 + settings.lora_channel;
    CMD(0x98, (mhz - 2) / 4, (mhz + 5) / 4);
    uint32_t freq = carrier_word(settings.lora_channel);
    CMD(0x86, freq >> 24, freq >> 16, freq >> 8, freq);
    CMD(8, 2, 0x63, 2, 0x63, 0, 0, 0, 0);
    fem(2, 1);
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
    fem(5, 1);
    // SX1262 BW500 modulation workaround (TxModulation bit 2).
    if (!transfer((uint8_t[]){0x1d, 8, 0x89, 0}, 4, &value, 1))
        return false;
    CMD(0x0d, 8, 0x89, settings.lora_bw == 2 ? value & ~4 : value | 4);
    // Allow a full 255-byte SF12/BW125 CR4/8 frame (about 14 seconds).
    discard_radio_edges();
    CMD(0x83, 0x13, 0x88, 0);
    return true;
}
static bool poll_radio(bool *busy)
{
    uint8_t irq[2], info[2], data[255], stats[3];
    if (!transfer((uint8_t[]){0x12, 0}, 2, irq, 2))
        return false;
    bool done = *busy ? (irq[1] & 1) : (irq[1] & 2);
    // Error and timeout IRQs also raise DIO1. Consume their edges too.
    int64_t edge = gpio_get_level(14) ? radio_edge_ns(*busy, done) : 0;
    if (!done)
        edge = 0;
    if (done && !edge)
        missed_edges++;
    if (edge) {
        if (*busy)
            tx_edges++;
        else
            rx_edges++;
    }
    CMD(2, 255, 255);
    if (*busy) {
        if (timing_tx)
            complete_time(edge);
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
    if (!settings.lora_rx || !(irq[1] & 2))
        return true;
    if (!transfer((uint8_t[]){0x13, 0}, 2, info, 2) ||
        !transfer((uint8_t[]){0x1e, info[1], 0}, 3, data, info[0]) ||
        !transfer((uint8_t[]){0x14, 0}, 2, stats, 3))
        return false;
    if (info[0] == RADIO_FRAME && data[1] == 123 && data[6] == 255 && data[7] == 255 &&
        data[8] == 255 && data[9] == 255) {
        receive_time(data, edge);
        received++;
        return true;
    }
    char text[256] = {0};
    int j = 0;
    for (int i = info[0] >= 4 && data[3] == 0x11 ? 4 : 0; i < info[0]; i++)
        if (data[i] == 0xc2 && i + 1 < info[0] && data[i + 1] == 0xa7) {
            text[j++] = data[i];
            text[j++] = data[++i];
        } else if (data[i] >= 32 && data[i] < 127)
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
        note("SX1262 %d MHz", 850 + settings.lora_channel);
    while (online) {
        if (gpio_get_level(14) || (busy && esp_timer_get_time() > deadline)) {
            if (!poll_radio(&busy))
                break;
            transmitting = busy;
        }
        if (!busy && paused) {
            transfer((uint8_t[]){0x80, 0}, 2, NULL, 0);
            transfer((uint8_t[]){0x84, 0}, 2, NULL, 0);
            fem(5, 0);
            fem(2, 0);
            fem(7, 0);
            xQueueReset(outbox);
            memset(peers, 0, sizeof peers);
            reset_tx_history();
            asleep = true;
            while (paused)
                vTaskDelay(pdMS_TO_TICKS(20));
            fem(7, 1);
            online = init();
            asleep = false;
            continue;
        }
        resolve_rx_edges();
        packet_t packet;
        if (!busy && next_packet(&packet)) {
            if (!transmit_packet(&packet))
                break;
            power_dbm = packet.dbm;
            transmitting = busy = true;
            deadline = esp_timer_get_time() + 21 * SECOND;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    online = false;
    fem(5, 0);
    fem(2, 0);
    note("SX1262 unavailable");
    fem(7, 0);
    running = false;
    vTaskDelete(NULL);
}
void radio_start(void)
{
    gpio_config_t outputs = {
        .pin_bit_mask = (BOARD_FEM ? (1ULL << 2) | (1ULL << 5) | (1ULL << 7) : 0) | (1ULL << 12),
        .mode = GPIO_MODE_OUTPUT};
    gpio_config(&outputs);
    if (!settings.lora_rx && !settings.lora_tx) {
        gpio_set_level(12, 0);
        fem(7, 0);
        return;
    }
    fem(7, 1);
    gpio_set_direction(13, GPIO_MODE_INPUT);
    // Capture is optional; GPIO level polling works even when it failed.
    gpio_set_direction(14, GPIO_MODE_INPUT);
    spi_bus_config_t bus = {.mosi_io_num = 10,
                            .miso_io_num = 11,
                            .sclk_io_num = 9,
                            .quadwp_io_num = -1,
                            .quadhd_io_num = -1};
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 2000000, .spics_io_num = 8, .queue_size = 1};
    power_dbm = settings.lora_pwr;
    running = true;
    outbox = xQueueCreate(1, sizeof(packet_t));
    if (!outbox || spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) ||
        spi_bus_add_device(SPI2_HOST, &dev, &spi) ||
        xTaskCreate(task, "radio", 8192, NULL, 4, NULL) != pdPASS) {
        running = false;
        fem(7, 0);
        note("SPI unavailable");
    }
}
void radio_pause(bool pause)
{
    paused = pause;
    while (running && asleep != pause)
        vTaskDelay(pdMS_TO_TICKS(20));
}

static bool enqueue(const char *text, unsigned addr, unsigned net, int dbm)
{
    size_t n = strlen(text);
    if (!settings.lora_tx || paused || !online || radio_drive(dbm) < -9 ||
        addr > 65535 || net > 255 || !n || n > 249)
        return false;

    packet_t p = {.dbm = dbm, .size = n + 6, .bytes = {addr >> 8, addr, net, 0x11}};
    memcpy(p.bytes + 4, text, n);
    memcpy(p.bytes + 4 + n, "\r\n", 2);
    return xQueueSend(outbox, &p, 0) == pdTRUE;
}
bool radio_send(const char *text, unsigned addr, unsigned net, int dbm)
{
    if (!settings.lora_tx)
        return false;
    for (const char *p = text; *p; p++)
        if (*p < 32 || *p > 126)
            return false;
    return enqueue(text, addr, net, dbm);
}

bool send_text(const char *text)
{
    return enqueue(text, settings.lora_addr, settings.lora_netid, settings.lora_pwr);
}

bool radio_send_beacon(unsigned addr, unsigned net, int dbm)
{
    position_t p;
    char text[80];
    if (!settings.lora_tx || transmitting || !current_position(&p))
        return false;
    mapping_t m = snapshot();
    int64_t now = esp_timer_get_time();
    if (!m.source || now < m.tick || dispersion_us(&m, now) > SECOND ||
        !beacon_text(text, sizeof text, utc_at(m, now), p.lat, p.lon))
        return false;
    return enqueue(text, addr, net, dbm);
}

// Menu, USB and periodic beacons continue to use persistent settings.
bool send_beacon(void)
{
    return radio_send_beacon(settings.lora_addr, settings.lora_netid, settings.lora_pwr);
}

bool send_ntp_beacon(unsigned net, int dbm)
{
    if (!settings.lora_tx || paused || !online || transmitting || net > 255 || radio_drive(dbm) < -9)
        return false;
    int64_t now = esp_timer_get_time();
    if (!time_reference(snapshot(), now, local_address()) ||
        frame_airtime_us(settings.lora_sf, settings.lora_bw, settings.lora_cr) + 100000 >=
            time_interval(true) * SECOND)
        return false;
    // The full timing frame must not be constructed here: it would carry a
    // stale estimate of the end of transmission if the radio is busy.
    packet_t request = {.ntp_request = true, .ntp_net = net, .dbm = dbm};
    return xQueueSend(outbox, &request, 0) == pdTRUE;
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
    int64_t edge = last_edge, utc = last_utc;
    portEXIT_CRITICAL(&guard);
    cJSON_AddBoolToObject(o, "online", online);
    cJSON_AddBoolToObject(o, "rx_enabled", settings.lora_rx);
    cJSON_AddBoolToObject(o, "tx_enabled", settings.lora_tx);
    cJSON_AddBoolToObject(o, "http_tx_enabled", settings.lora_tx);
    bool ready = online, busy = transmitting;
    cJSON_AddStringToObject(o, "rx_state", !settings.lora_rx || !ready ? "Off" : busy ? "Busy" : "Ready");
    cJSON_AddStringToObject(o, "tx_state", !settings.lora_tx || !ready ? "Off" : busy ? "Busy" : "Ready");
    int power = power_dbm;
    cJSON_AddNumberToObject(o, "tx_dbm", power);
    cJSON_AddNumberToObject(o, "tx_mw", pow(10, power / 10.));
    char profile[40];
    snprintf(profile, sizeof profile, "%d MHz SF%d BW%d 4/%d", 850 + settings.lora_channel,
             settings.lora_sf, 125 << settings.lora_bw, 4 + settings.lora_cr);
    cJSON_AddStringToObject(o, "profile", profile);
    cJSON_AddNumberToObject(o, "ntp_broadcast", settings.ntp_broadcast);
    cJSON_AddBoolToObject(o, "ntp_listen", settings.ntp_listen);
    cJSON_AddNumberToObject(o, "ntp_sent", ntp_sent);
    cJSON_AddNumberToObject(o, "ntp_samples", ntp_samples);
    cJSON_AddNumberToObject(o, "tx_edges", tx_edges);
    cJSON_AddNumberToObject(o, "rx_edges", rx_edges);
    cJSON_AddNumberToObject(o, "missed_edges", missed_edges);
    if (edge) {
        cJSON_AddNumberToObject(o, "event_ns", edge);
        cJSON_AddNumberToObject(o, "event_utc_s", utc / NTP_NS);
        cJSON_AddNumberToObject(o, "event_utc_ns", utc % NTP_NS);
    }
    cJSON_AddNumberToObject(o, "beacon_interval", settings.beacon_interval);
    cJSON_AddNumberToObject(o, "address", settings.lora_addr);
    cJSON_AddNumberToObject(o, "netid", settings.lora_netid);
    cJSON_AddNumberToObject(o, "rx", received);
    cJSON_AddNumberToObject(o, "tx", sent);
    cJSON_AddNumberToObject(o, "errors", errors);
    if (received) {
        cJSON_AddNumberToObject(o, "rssi", -db / 2.);
        cJSON_AddNumberToObject(o, "snr", noise / 4.);
    }
}
