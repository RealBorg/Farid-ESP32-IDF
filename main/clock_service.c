#include "clock_service.h"
#include "observations.h"
#include "esp_timer.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>

// The UART, IP and radio tasks own their private estimators; only this task
// owns selection, cross-source calibration and the bank. Observations and
// interleaved RX associations are ordered, not overwriteable. Packet readers
// consume only an immutable value in a one-element overwrite mailbox.
static clock_bank_t bank;
static SemaphoreHandle_t bank_lock;
static uint32_t generation, last_revision, last_peer;
static source_t last_source;
static int32_t last_applied;
static calibration_t offsets;
// The service task owns all mutation; the lock protects infrequent full-bank readers.
static bool clock_paused;
static int64_t resume_tick;


static QueueHandle_t events, selected, nmea, gnss;
typedef enum { CLOCK_LOCAL, CLOCK_REMOTE, CLOCK_RADIO_EDGE, CLOCK_RANK,
               CLOCK_PAUSE, CLOCK_SLEEP, CLOCK_RESUME } clock_event_kind_t;
typedef struct {
    clock_event_kind_t kind;
    SemaphoreHandle_t done;
    union {
        struct { mapping_t maps[IP_SLOT]; int64_t edge, epoch_ns; } local;
        struct { unsigned slot; mapping_t map; } remote;
        struct { unsigned slot; int64_t edge; } radio;
        struct { int64_t before, after; } sleep;
    };
} clock_event_t;

// Persist peer identities independently of the radio's transient slot order.
static void calibrate_slot(unsigned slot)
{
    mapping_t *m = bank.clocks + slot;
    learner_t *l = bank.offsets + slot;
    unsigned key = slot;
    if (slot >= RADIO_SLOT) {
        key = CLOCK_COUNT;
        for (unsigned i = RADIO_SLOT; i < CLOCK_COUNT; i++) {
            if (offsets.entries[i].peer == m->upstream) {
                key = i;
                break;
            }
            if (!offsets.entries[i].valid)
                key = i;
        }
        if (key == CLOCK_COUNT)
            key = slot;
        if (l->value.peer != m->upstream)
            *l = (learner_t){0};
    } else if (offsets.baud != m->baud) {
        offsets.baud = m->baud;
        for (unsigned i = SAT_SLOT; i < IP_SLOT; i++) {
            offsets.entries[i] = (offset_t){0};
            bank.offsets[i] = (learner_t){0};
        }
    }
    if (!l->value.valid && offsets.entries[key].peer == m->upstream)
        l->value = offsets.entries[key];
    learn_offset(&bank, slot, esp_timer_get_time(), settings.calibration);
    if (l->value.valid)
        offsets.entries[key] = l->value;
}

// Only the clock service writes. Publish complete, replaceable value copies.
static void publish_selection(void)
{
    unsigned previous_mask = bank.live_mask;
    maintain_clocks(&bank, esp_timer_get_time());
    for (unsigned i = 0; i < CLOCK_COUNT; i++)
        if ((previous_mask ^ bank.live_mask) & (1U << i))
            observe(i, bank.live_mask & (1U << i) ? "acquired" : "lost",
                    bank.now * 1000, 0, 0, bank.clocks[i].upstream);
    mapping_t m = selected_clock(&bank);
    if (((previous_mask ^ bank.live_mask) & (1U << bank.selected)) || m.source != last_source ||
        m.upstream != last_peer || m.revision != last_revision || m.applied_ns != last_applied) {
        last_applied = m.applied_ns;
        last_source = m.source;
        last_peer = m.upstream;
        last_revision = m.revision;
        generation++;
    }
    m.revision = generation;
    xQueueOverwrite(selected, &m);
    mapping_t serial = serving_clock(&bank, serial_slot(&bank));
    mapping_t local = serving_clock(&bank, local_slot(&bank, bank.now));
    xQueueOverwrite(nmea, &serial);
    xQueueOverwrite(gnss, &local);
}

static void apply_local(const clock_event_t *event)
{
    if (clock_paused)
        return;
    if (bank.clocks[PPS_SLOT].revision != event->local.maps[PPS_SLOT].revision)
        bank.ranked_at = 0;
    if (event->local.maps[PPS_SLOT].tick > bank.clocks[PPS_SLOT].tick)
        observe(PPS_SLOT, "pair", event->local.edge, event->local.epoch_ns, 0, 0);
    bank.clocks[PPS_SLOT] = event->local.maps[PPS_SLOT];
    unsigned updated = RTC_SLOT;
    for (unsigned i = RTC_SLOT; i < IP_SLOT; i++) {
        const mapping_t *m = &event->local.maps[i];
        if (bank.clocks[i].revision != m->revision)
            bank.ranked_at = 0;
        if (m->tick > bank.clocks[i].tick) {
            updated = i;
            int64_t start = m->tick - m->wire;
            observe(i, "gga", start * 1000, (start + m->raw - settings.calibration) * 1000, 0, 0);
        }
        bank.clocks[i] = *m;
    }
    if (updated >= SAT_SLOT)
        calibrate_slot(updated);
    publish_selection();
}

static void apply_remote(unsigned slot, mapping_t m)
{
    if (slot < IP_SLOT || slot >= CLOCK_COUNT)
        return;
    if (clock_paused || (m.source && m.tick < resume_tick)) {
        return;
    }
    if (bank.clocks[slot].upstream != m.upstream || bank.clocks[slot].revision != m.revision)
        bank.ranked_at = 0;
    if (bank.clocks[slot].upstream != m.upstream && (bank.live_mask & (1U << slot))) {
        observe(slot, "lost", esp_timer_get_time() * 1000, 0, 0, bank.clocks[slot].upstream);
        bank.live_mask &= ~(1U << slot);
    }
    bank.clocks[slot] = m;
    if (m.source) {
        observe(slot, slot == IP_SLOT ? "ntp" : "lora", m.event_ns, m.observation_ns, 0, m.upstream);
        if (slot >= RADIO_SLOT)
            calibrate_slot(slot);
    }
    publish_selection();
}


static void clock_task(void *arg)
{
    (void)arg;
    clock_event_t event;
    for (;;) {
        if (!xQueueReceive(events, &event, portMAX_DELAY))
            continue;
        xSemaphoreTake(bank_lock, portMAX_DELAY);
        switch (event.kind) {
        case CLOCK_LOCAL:
            apply_local(&event);
            break;
        case CLOCK_REMOTE:
            apply_remote(event.remote.slot, event.remote.map);
            break;
        case CLOCK_RADIO_EDGE:
            if (!clock_paused && event.radio.edge / 1000 >= resume_tick)
                capture_ip_reference(&bank, event.radio.slot, event.radio.edge);
            break;
        case CLOCK_RANK:
            publish_selection();
            break;
        case CLOCK_PAUSE: {
            clock_paused = true;
            mapping_t retained = selected_clock(&bank);
            int64_t now = esp_timer_get_time();
            for (unsigned i = 0; i < CLOCK_COUNT; i++)
                if (bank.live_mask & (1U << i))
                    observe(i, "lost", now * 1000, 0, 0, bank.clocks[i].upstream);
            memset(&bank, 0, sizeof bank);
            bank.standby = standby_clock(retained, now, now, 0);
            generation++;
            publish_selection();
            break;
        }
        case CLOCK_SLEEP:
            // RTC is uncharacterized; provisionally allow 1% elapsed-time error.
            // Do not apply the running oscillator's correction to sleep time.
            bank.standby = standby_clock(bank.standby, event.sleep.before, event.sleep.after, 10000);
            publish_selection();
            break;
        case CLOCK_RESUME:
            resume_tick = esp_timer_get_time();
            clock_paused = false;
            break;
        }
        xSemaphoreGive(bank_lock);
        if (event.done)
            xSemaphoreGive(event.done);
    }
}

static void submit(const clock_event_t *event)
{
    // Bounded queue, lossless event ordering. The owner performs no flash or
    // network I/O; no producer holds a bank lock or shares mutable estimates.
    xQueueSend(events, event, portMAX_DELAY);
}

static void synchronize(clock_event_kind_t kind, int64_t before, int64_t after)
{
    StaticSemaphore_t storage;
    SemaphoreHandle_t done = xSemaphoreCreateBinaryStatic(&storage);
    clock_event_t event = {.kind = kind, .done = done, .sleep = {before, after}};
    submit(&event);
    xSemaphoreTake(done, portMAX_DELAY);
    vSemaphoreDelete(done);
}

void clock_service_start(void)
{
    restore_offsets(&offsets);
    bank_lock = xSemaphoreCreateMutex();
    events = xQueueCreate(6, sizeof(clock_event_t));
    selected = xQueueCreate(1, sizeof(mapping_t));
    nmea = xQueueCreate(1, sizeof(mapping_t));
    gnss = xQueueCreate(1, sizeof(mapping_t));
    ESP_ERROR_CHECK(bank_lock && events && selected && nmea && gnss &&
                    xTaskCreate(clock_task, "clocks", 6144, NULL, 12, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}

void clock_local_update(const receiver_t *r)
{
    clock_event_t event = {.kind = CLOCK_LOCAL};
    event.local.maps[PPS_SLOT] = r->pulse_map;
    for (unsigned i = RTC_SLOT; i < IP_SLOT; i++) {
        event.local.maps[i] = r->serial[i - RTC_SLOT].map;
        event.local.maps[i].baud = r->baud;
    }
    event.local.edge = r->paired_ns ? r->paired_ns : r->paired * 1000;
    event.local.epoch_ns = r->paired_epoch * NTP_NS;
    submit(&event);
}

void remote_time(unsigned slot, mapping_t m)
{
    if (slot < IP_SLOT || slot >= CLOCK_COUNT)
        return;
    clock_event_t event = {.kind = CLOCK_REMOTE, .remote = {slot, m}};
    submit(&event);
}

void remember_radio_reference(unsigned slot, int64_t edge)
{
    clock_event_t event = {.kind = CLOCK_RADIO_EDGE, .radio = {slot, edge}};
    submit(&event);
}

void clock_housekeeping(void)
{
    clock_event_t event = {.kind = CLOCK_RANK};
    submit(&event);
}

void clock_service_pause(void)
{
    synchronize(CLOCK_PAUSE, 0, 0);
}

void clock_resume_from_sleep(int64_t before, int64_t after)
{
    synchronize(CLOCK_SLEEP, before, after);
}

void clock_service_resume(void)
{
    synchronize(CLOCK_RESUME, 0, 0);
}

static mapping_t peek(QueueHandle_t mailbox)
{
    mapping_t m = {0};
    xQueuePeek(mailbox, &m, 0);
    return m;
}

mapping_t snapshot(void)
{
    return peek(selected);
}

mapping_t nmea_snapshot(void)
{
    return peek(nmea);
}

mapping_t gnss_snapshot(void)
{
    return peek(gnss);
}

mapping_t clock_snapshot(clock_bank_t *copy, activity_t *activity)
{
    if (copy)
        xSemaphoreTake(bank_lock, portMAX_DELAY);
    mapping_t m = snapshot();
    if (copy) {
        *copy = bank;
        copy->now = esp_timer_get_time();
        xSemaphoreGive(bank_lock);
    }
    if (activity)
        receiver_activity(activity);
    return m;
}

mapping_t receiver_status(activity_t *activity)
{
    return clock_snapshot(NULL, activity);
}

void checkpoint_clocks(void)
{
    synchronize(CLOCK_RANK, 0, 0);
    xSemaphoreTake(bank_lock, portMAX_DELAY);
    calibration_t snapshot = offsets;
    mapping_t m = bank.clocks[PPS_SLOT];
    xSemaphoreGive(bank_lock);
    if (!fresh(m, esp_timer_get_time()))
        m = (mapping_t){0};
    save_clock(m, &snapshot);
}

