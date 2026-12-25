#include "ntp_client.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t address(unsigned last)
{
    uint8_t bytes[] = {192, 168, 1, last};
    uint32_t ip;
    memcpy(&ip, bytes, 4);
    return ip;
}

static void test_udp(void)
{
    uint32_t self = address(101), ip = address(11);
    int64_t epoch = 1800000000LL * NTP_NS;
    uint8_t q[48] = {35}, p[48] = {36, 2}, out[48];
    ntp_peer_t s = {0};
    ntp_stamp_ns(q + 40, epoch);
    memcpy(p + 24, q + 40, 8);
    ntp_stamp_ns(p + 32, epoch + 1000000);
    ntp_stamp_ns(p + 40, epoch + 1100000);
    assert(!ip_sample(&s, ip, self, q, p, 47, NTP_NS, NTP_NS + 2100000));
    p[24] ^= 1;
    assert(!ip_sample(&s, ip, self, q, p, 48, NTP_NS, NTP_NS + 2100000));
    p[24] ^= 1;
    p[0] = 0xe4;
    assert(!ip_sample(&s, ip, self, q, p, 48, NTP_NS, NTP_NS + 2100000));
    p[0] = 36;
    memcpy(p + 12, &self, 4);
    assert(!ip_sample(&s, ip, self, q, p, 48, NTP_NS, NTP_NS + 2100000));
    memset(p + 12, 0, 4);
    assert(ip_sample(&s, ip, self, q, p, 48, NTP_NS, NTP_NS + 2100000));
    assert(s.map.source == IP_TIME && s.map.stratum == 3 && s.map.root_delay == 131);
    assert(utc_at(s.map, 2 * SECOND) == epoch / 1000 + SECOND);
    history_t h = {0};
    exchange_t x;
    assert(reply(&h, self, q, 48, s.map, 2 * SECOND, out, &x));
    assert(out[1] == 3 && !memcmp(out + 12, &ip, 4) && out[7] == 131);
    assert(reply(&h, self, q, 48, s.map, 200 * SECOND, out, &x));
    assert(out[1] == 16 && out[0] >> 6 == 3 && !memcmp(out + 12, "LCL", 4));
}

static void test_remote_steps(void)
{
    uint32_t self = address(101), ip = address(12);
    int64_t epoch = 1800000000LL * NTP_NS;
    uint8_t q[48] = {35}, p[48] = {36, 1};
    ntp_peer_t s = {0};
    ntp_stamp_ns(q + 40, epoch);
    memcpy(p + 24, q + 40, 8);
    ntp_stamp_ns(p + 32, epoch);
    ntp_stamp_ns(p + 40, epoch + 1900000);
    assert(!ip_sample(&s, ip, self, q, p, 48, NTP_NS, NTP_NS + 1000000));
    // Train a remote map with an announced positive leap.
    p[0] = 36 | 64;
    for (int i = 1; i <= 10; i++) {
        int64_t t = i * 64 * NTP_NS;
        ntp_stamp_ns(p + 32, epoch + t);
        ntp_stamp_ns(p + 40, epoch + t);
        assert(ip_sample(&s, ip, self, q, p, 48, t, t + 2000000));
    }
    double rate = s.fit.rate, variance = s.fit.yy;
    p[0] = 36;
    int64_t t = 11 * 64 * NTP_NS;
    ntp_stamp_ns(p + 32, epoch + t - NTP_NS);
    ntp_stamp_ns(p + 40, epoch + t - NTP_NS);
    assert(ip_sample(&s, ip, self, q, p, 48, t, t + 2000000));
    assert(s.fit.rate == rate && s.fit.yy >= variance && s.map.step < -990000);
    // An unannounced epoch change needs another coherent observation.
    t += 64 * NTP_NS;
    ntp_stamp_ns(p + 32, epoch + t + NTP_NS);
    ntp_stamp_ns(p + 40, epoch + t + NTP_NS);
    assert(!ip_sample(&s, ip, self, q, p, 48, t, t + 2000000));
    assert(s.map.holdover && !fresh(s.map, t / 1000));
    t += 64 * NTP_NS;
    ntp_stamp_ns(p + 32, epoch + t + NTP_NS);
    ntp_stamp_ns(p + 40, epoch + t + NTP_NS);
    assert(ip_sample(&s, ip, self, q, p, 48, t, t + 2000000));
    assert(fresh(s.map, t / 1000 + 1000) && s.fit.rate == rate);
}

static void test_long_radio(void)
{
    uint32_t self = address(101), ip = address(12);
    uint8_t frame[RADIO_FRAME];
    mapping_t m = {.source = PPS, .tick = SECOND, .utc = 1800000000LL * SECOND,
                   .uncertainty = 2000};
    ntp_peer_t s = {0};
    int64_t t = m.utc * 1000;
    assert(broadcast_frame(frame, ip, 9, m, SECOND, t, 0, 3600));
    assert(!radio_sample(&s, self, 9, frame, sizeof frame, NTP_NS));
    m.uncertainty = 2;
    assert(broadcast_frame(frame, ip, 9, m, SECOND, t + 3600 * NTP_NS, t, 3600));
    assert(radio_sample(&s, self, 9, frame, sizeof frame, 3601 * NTP_NS + 360000000));
    // The correction carries the previous frame's dispersion, not this one.
    assert(s.map.uncertainty >= 3000);
}

static void test_radio(void)
{
    assert(frame_airtime_us(7, 0, 1) == 112896);
    assert(frame_airtime_us(7, 2, 1) == 28224);
    uint32_t ip = address(106), self = address(101);
    uint8_t f[RADIO_FRAME];
    ntp_peer_t s = {0};
    int64_t t = 1800000000LL * NTP_NS + 125;
    mapping_t m = {.source = PPS, .tick = SECOND, .utc = t / 1000};
    assert(!broadcast_frame(f, ip, 9, m, SECOND, t, 0, 0));
    assert(broadcast_frame(f, ip, 9, m, SECOND, t, 0, 16));
    assert(f[10] == 37 && f[11] == 1 && f[12] == 4 && !memcmp(f + 22, "PPS", 4));
    assert(!radio_sample(&s, ip, 9, f, sizeof f, NTP_NS));
    assert(!radio_sample(&s, self, 8, f, sizeof f, NTP_NS));
    assert(!radio_sample(&s, self, 9, f, 57, NTP_NS));
    assert(!s.previous_rx);
    assert(!radio_sample(&s, self, 9, f, sizeof f, NTP_NS));
    assert(s.previous_rx == NTP_NS && !s.map.source);
    assert(broadcast_frame(f, ip, 9, m, SECOND, t + 16 * NTP_NS, t + 13, 16));
    s.previous_pps_ns = t + 813;
    assert(radio_sample(&s, self, 9, f, sizeof f, 17 * NTP_NS));
    assert(s.map.pps_sender && s.map.pps_comparison && s.map.rx_minus_tx_ns == 800);
    assert(utc_ns_at(&s.map, SECOND) == t + 13);
    assert(s.utc == t + 13 && s.local == NTP_NS && s.map.source == RADIO_TIME &&
           s.map.stratum == 2);
    assert(!radio_sample(&s, self, 9, f, sizeof f, 17 * NTP_NS));
    assert(!broadcast_frame(f, self, 9, s.map, 17 * SECOND, t, 0, 16));
    // Lose one frame. Only the next intact pair can update the clock.
    assert(broadcast_frame(f, ip, 9, m, SECOND, t + 48 * NTP_NS, t + 32 * NTP_NS, 16));
    assert(!radio_sample(&s, self, 9, f, sizeof f, 49 * NTP_NS));
    assert(broadcast_frame(f, ip, 9, m, SECOND, t + 64 * NTP_NS, t + 48 * NTP_NS + 480000, 16));
    assert(radio_sample(&s, self, 9, f, sizeof f, 65 * NTP_NS));
    assert(!s.map.pps_comparison && s.map.samples == 2 && s.map.rate_sigma_ppb < 50000);
    assert(s.map.phase_correction_ns > 470000 && s.map.frequency_adjustment_ppb == s.map.ppb);
    assert(s.map.ppb >= 9998 && s.map.ppb <= 10000 && fresh(s.map, 66 * SECOND) &&
           !fresh(s.map, 98 * SECOND));
    assert(!strcmp(ntp_reference(&s.map, 66 * SECOND), "LoRa"));
    assert(!strcmp(clock_source(s.map, 98 * SECOND), "HOLDOVER"));
}

static void handoff(void)
{
    for (int i = -1; i <= 1; i++) {
        int64_t bias = i ? i * 30000 : SECOND;
        clock_bank_t b = {0};
        mapping_t *p = b.clocks + PPS_SLOT, *s = b.clocks + SAT_SLOT;
        *p = (mapping_t){
            .source = PPS, .tick = SECOND, .utc = 1700000000LL * SECOND, .uncertainty = 2};
        *s = (mapping_t){.source = SIGNAL,
                         .satellite = true,
                         .tick = SECOND,
                         .utc = p->utc + bias,
                         .reference_utc = p->utc + bias,
                         .uncertainty = 45000,
                         .revision = 1};
        maintain_clocks(&b, SECOND);
        assert(b.selected == PPS_SLOT);
        s->utc += 3 * SECOND;
        s->tick += 3 * SECOND;
        s->reference_utc = s->utc;
        maintain_clocks(&b, 4 * SECOND);
        assert(b.selected == SAT_SLOT);
        mapping_t served = serving_clock(&b, b.selected);
        assert(served.utc == served.reference_utc && s->utc == p->utc + 3 * SECOND + bias);
        if (!i) {
            assert(!b.nmea_correction_us);
            continue;
        }
        assert(utc_at(served, 4 * SECOND) == utc_at(*p, 4 * SECOND));
        s->utc += SECOND + 7;
        s->tick += SECOND;
        maintain_clocks(&b, 5 * SECOND);
        assert(serving_clock(&b, SAT_SLOT).utc == served.utc + SECOND + 7);
        s->satellite = false;
        maintain_clocks(&b, 5 * SECOND);
        assert(b.selected == SAT_SLOT && b.nmea_correction_us == -bias);
        assert(!strcmp(ntp_reference(s, 5 * SECOND), "LCL"));
        s->satellite = true;
        s->revision++;
        maintain_clocks(&b, 5 * SECOND);
        assert(!b.nmea_correction_us);
    }
}
static void calibration(void)
{
    clock_bank_t b = {0};
    const int64_t epoch = 1800000000LL * SECOND;
    mapping_t *p = &b.clocks[PPS_SLOT], *s = &b.clocks[FIX3_SLOT];
    for (int i = 1; i <= 10; i++) {
        int64_t t = i * SECOND;
        *p = (mapping_t){.source = PPS, .tick = t, .pps_tick = t, .utc = epoch + t};
        *s = (mapping_t){.source = FIX, .satellite = true, .tick = t,
                         .raw = epoch - (i == 1 ? SECOND : i == 2 ? 99000 : 42000) + 10,
                         .utc = epoch + t - 42000 + 10};
        learn_offset(&b, FIX3_SLOT, t, 10);
        if (i < 10)
            assert(!b.offsets[FIX3_SLOT].value.valid);
    }
    assert(b.offsets[FIX3_SLOT].value.ns == 42000000);
    assert(!b.offsets[SAT_SLOT].value.valid && !b.offsets[FIX2_SLOT].value.valid);
    p->pps_invalid = true;
    maintain_clocks(&b, s->tick);
    assert(b.selected == FIX3_SLOT);
    for (int i = 0; i < 2; i++)
        assert(serving_clock(&b, b.selected).utc == p->utc + 10);
    assert(s->utc == p->utc - 41990);

    mapping_t *r = &b.clocks[RADIO_SLOT];
    *r = (mapping_t){.source = RADIO_TIME, .upstream = address(104), .tick = SECOND,
                     .utc = epoch, .valid_until = 100 * SECOND, .pps_sender = true,
                     .pps_comparison = true, .rx_minus_tx_ns = 1751};
    for (int i = 1; i <= 9; i++) {
        r->event_ns = i * NTP_NS;
        learn_offset(&b, RADIO_SLOT, i * SECOND, 0);
    }
    mapping_t corrected = serving_clock(&b, RADIO_SLOT);
    assert(utc_ns_at(&corrected, SECOND) == epoch * 1000 + 1751);
    r->pps_sender = false;
    assert(serving_clock(&b, RADIO_SLOT).applied_ns == 1751);
    r->pps_sender = true;
    r->upstream = address(107);
    assert(!serving_clock(&b, RADIO_SLOT).applied_ns);
    learn_offset(&b, RADIO_SLOT, 10 * SECOND, 0);
    assert(!b.offsets[RADIO_SLOT].value.valid);

    b = (clock_bank_t){0};
    for (int i = 1; i <= 9; i++) {
        int64_t t = i * SECOND;
        b.clocks[IP_SLOT] = (mapping_t){.source = IP_TIME, .samples = 3, .tick = t,
            .utc = epoch + t, .valid_until = t + SECOND, .upstream = address(11)};
        b.clocks[SAT_SLOT] = (mapping_t){.source = SIGNAL, .tick = t, .satellite = true,
            .raw = epoch + 5000, .utc = epoch + t + 5000};
        *r = (mapping_t){.source = RADIO_TIME, .upstream = address(104), .tick = t,
            .event_ns = t * 1000 + 123, .observation_ns = (epoch + t) * 1000 + 1123,
            .valid_until = t + SECOND, .pps_sender = true};
        capture_ip_reference(&b, RADIO_SLOT, r->event_ns);
        for (int j = 0; j < 3; j++) {
            learn_offset(&b, SAT_SLOT, t, 0);
            learn_offset(&b, RADIO_SLOT, t, 0);
        }
        if (i < 9)
            assert(!b.offsets[SAT_SLOT].value.valid && !b.offsets[RADIO_SLOT].value.valid);
    }
    assert(serving_clock(&b, SAT_SLOT).applied_ns == -5000000);
    assert(serving_clock(&b, SAT_SLOT).uncertainty == 10000);
    assert(serving_clock(&b, RADIO_SLOT).applied_ns == -1000);
}

int main(void)
{
    calibration();
    clock_bank_t local = {0};
    local.clocks[RTC_SLOT] = (mapping_t){.tick = SECOND, .source = COARSE};
    maintain_clocks(&local, SECOND);
    assert(local.selected == RTC_SLOT && !local.live_mask);
    local.clocks[FIX2_SLOT] = (mapping_t){.tick = 2*SECOND, .source = FIX2, .satellite = true};
    maintain_clocks(&local, 2*SECOND);
    assert(local.selected == FIX2_SLOT && local_slot(&local, 2*SECOND) == FIX2_SLOT);
    uint8_t p[8];
    int64_t epoch = 2200000000LL * NTP_NS + 123456789;
    ntp_stamp_ns(p, epoch);
    assert(ntp_read_ns(p) == epoch);
    assert(capture_ns(0, 0xfffffffe, 80, 0, 20000) == 25);
    assert(capture_ns(1, 0, 80, 1, 10000) == 1013);
    assert(capture_ns(0, 0, 80, 1, 53687091) == 53687091213LL);
    assert(interpolate_ns(0, NTP_NS + 20000, epoch, NTP_NS / 2 + 10000) == epoch + NTP_NS / 2);
    assert(!interpolate_ns(0, 2 * NTP_NS, epoch, NTP_NS / 2));
    mapping_t ip = {.source = IP_TIME, .tick = SECOND, .valid_until = 192 * SECOND};
    mapping_t radio = {.source = RADIO_TIME, .tick = SECOND, .valid_until = 48 * SECOND};
    mapping_t gnss = {.source = PPS, .tick = SECOND};
    clock_bank_t bank = {.clocks = {[PPS_SLOT] = gnss, [RADIO_SLOT] = radio, [IP_SLOT] = ip}};
    bank.clocks[PPS_SLOT].uncertainty = 1;
    bank.clocks[IP_SLOT].uncertainty = 2000;
    bank.clocks[RADIO_SLOT].uncertainty = 1000;
    select_clocks(&bank, 2 * SECOND);
    assert(bank.selected == PPS_SLOT);
    select_clocks(&bank, 4 * SECOND);
    assert(bank.selected == RADIO_SLOT);
    bank.clocks[RADIO_SLOT + 1] = radio;
    bank.clocks[RADIO_SLOT + 1].uncertainty = 960;
    select_clocks(&bank, 5 * SECOND);
    assert(bank.selected == RADIO_SLOT);
    bank.clocks[RADIO_SLOT + 1].uncertainty = 600;
    select_clocks(&bank, 6 * SECOND);
    assert(bank.selected == RADIO_SLOT + 1 && bank.radio == bank.selected);
    bank.clocks[IP_SLOT].uncertainty = 10;
    bank.clocks[IP_SLOT].root_delay = 131;
    select_clocks(&bank, 7 * SECOND);
    assert(bank.selected == RADIO_SLOT + 1);
    bank.clocks[IP_SLOT].root_delay = 0;
    select_clocks(&bank, 8 * SECOND);
    assert(bank.selected == IP_SLOT);
    select_clocks(&bank, 50 * SECOND);
    assert(bank.selected == IP_SLOT);
    select_clocks(&bank, 200 * SECOND);
    assert(!strcmp(ntp_reference(&bank.clocks[bank.selected], bank.now), "LCL"));
    // Cost changes wait for the next minute. Availability changes do not.
    bank = (clock_bank_t){0};
    bank.clocks[IP_SLOT] = ip;
    bank.clocks[IP_SLOT].uncertainty = 100;
    radio.valid_until = 180 * SECOND;
    radio.uncertainty = 1000;
    bank.clocks[RADIO_SLOT] = radio;
    maintain_clocks(&bank, SECOND);
    assert(bank.selected == IP_SLOT);
    bank.clocks[RADIO_SLOT].uncertainty = 10;
    maintain_clocks(&bank, 60 * SECOND);
    assert(bank.selected == IP_SLOT && bank.ranked_at == SECOND);
    maintain_clocks(&bank, 61 * SECOND);
    assert(bank.selected == RADIO_SLOT);
    bank.clocks[SAT_SLOT] =
        (mapping_t){.tick = 62 * SECOND, .source = SIGNAL, .satellite = true, .uncertainty = 45000};
    bank.clocks[PPS_SLOT] = (mapping_t){.tick = 62 * SECOND, .source = PPS, .uncertainty = 0};
    maintain_clocks(&bank, 62 * SECOND);
    assert(bank.selected == PPS_SLOT);
    bank.clocks[SAT_SLOT].tick = 65 * SECOND;
    maintain_clocks(&bank, 65 * SECOND);
    assert(bank.selected == RADIO_SLOT && local_slot(&bank, 65 * SECOND) == SAT_SLOT);
    bank.clocks[RADIO_SLOT].valid_until = bank.clocks[IP_SLOT].valid_until = 65 * SECOND;
    maintain_clocks(&bank, 66 * SECOND);
    assert(bank.selected == SAT_SLOT);
    handoff();
    test_udp();
    test_remote_steps();
    test_long_radio();
    test_radio();
    puts("FARID IP and interleaved LoRa tests passed");
}
