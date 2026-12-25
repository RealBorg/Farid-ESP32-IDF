#pragma once
#include "timing.h"

#define RADIO_FRAME 58
#define NTP_NS 1000000000LL
// Local times are nanoseconds from boot. IPv4 values are network-order bytes.
typedef struct {
    mapping_t map;
    clock_fit_t fit;
    int64_t previous_pps_ns;
    int64_t local, utc, previous_rx, previous_tx;
    int64_t pending_local, pending_utc;
    uint8_t previous_header[16];
    bool previous_pps_sender;
    uint32_t ip;
} ntp_peer_t;
void ntp_stamp_ns(uint8_t *p, int64_t ns);
int64_t ntp_read_ns(const uint8_t *p);
bool ip_sample(ntp_peer_t *peer, uint32_t ip, uint32_t self, const uint8_t request[48],
               const uint8_t *packet, size_t size, int64_t t1, int64_t t4);
bool radio_sample(ntp_peer_t *peer, uint32_t self, uint8_t net, const uint8_t *frame, size_t size,
                  int64_t rx);
bool broadcast_frame(uint8_t frame[RADIO_FRAME], uint32_t ip, uint8_t net, mapping_t m,
                     int64_t tick, int64_t estimated_end_ns, int64_t previous_end_ns,
                     unsigned interval);
int64_t frame_airtime_us(unsigned sf, unsigned bw, unsigned cr);
int64_t capture_ns(int64_t anchor, uint32_t base, uint32_t per_us, uint32_t count, int64_t now);
int64_t interpolate_ns(int64_t a, int64_t b, int64_t epoch, int64_t event);

enum {
    PPS_SLOT,
    RTC_SLOT, SAT_SLOT, FIX2_SLOT, FIX3_SLOT,
    IP_SLOT,
    RADIO_SLOT,
    RADIO_PEERS = 8,
    CLOCK_COUNT = RADIO_SLOT + RADIO_PEERS
};
typedef struct {
    uint32_t peer;
    int32_t ns;
    uint32_t floor_us;
    bool valid;
} offset_t;

typedef struct {
    offset_t value;
    int32_t batch[9];
    unsigned count;
    int64_t last_reference;
    source_t training;
} learner_t;

typedef struct {
    struct {
        int64_t edge, utc, poll;
        uint32_t peer;
    } ip_at_rx[RADIO_PEERS];
    learner_t offsets[CLOCK_COUNT];
    mapping_t clocks[CLOCK_COUNT];
    mapping_t standby;
    unsigned selected, radio, live_mask;
    int64_t now, ranked_at;
    int32_t nmea_correction_us;
    unsigned correction_slot;
    uint32_t serial_revision, pulse_sigma_ns;
} clock_bank_t;
void capture_ip_reference(clock_bank_t *b, unsigned slot, int64_t edge);
void learn_offset(clock_bank_t *b, unsigned slot, int64_t now, int manual_us);
uint64_t root_distance_us(const mapping_t *m, int64_t tick);
mapping_t serving_clock(const clock_bank_t *bank, unsigned slot);
mapping_t selected_clock(const clock_bank_t *bank);
unsigned serial_slot(const clock_bank_t *bank);
unsigned local_slot(const clock_bank_t *bank, int64_t now);
void maintain_clocks(clock_bank_t *bank, int64_t now);
void select_clocks(clock_bank_t *bank, int64_t now);
const char *clock_kind(const mapping_t *m);
