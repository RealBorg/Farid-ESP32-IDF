#include "clock_report.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static void address(char out[16], uint32_t ip)
{
    const uint8_t *p = (const uint8_t *)&ip;
    snprintf(out, 16, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
}

static void difference(char out[32], const mapping_t *a, const mapping_t *b, int64_t now)
{
    if (root_distance_us(a, now) == UINT64_MAX || root_distance_us(b, now) == UINT64_MAX)
        strcpy(out, "null");
    else
        snprintf(out, 32, "%" PRId64, utc_ns_at(a, now) - utc_ns_at(b, now));
}

static int describe(char *buf, size_t cap, const clock_bank_t *bank, unsigned i)
{
    const mapping_t *m = bank->clocks + i;
    if (!m->source)
        return snprintf(buf, cap, "null");
    int64_t now = bank->now;
    mapping_t candidate = serving_clock(bank, i);
    uint64_t distance = root_distance_us(&candidate, now);
    bool live = distance != UINT64_MAX;
    char peer[16] = "", delta[32], pps_delta[32], raw[32] = "null", score[32] = "null";
    if (m->upstream)
        address(peer, m->upstream);
    if (m->pps_comparison)
        snprintf(raw, sizeof raw, "%" PRId64, m->rx_minus_tx_ns);
    if (live)
        snprintf(score, sizeof score, "%" PRIu64, distance);
    mapping_t served = selected_clock(bank);

    const learner_t *l = bank->offsets + i;
    char learned[24] = "null", residual[32];
    if (l->value.valid && l->value.peer == m->upstream)
        snprintf(learned, sizeof learned, "%" PRId32, l->value.ns);
    difference(residual, &candidate, &served, now);
    difference(delta, m, &served, now);
    // Include a coasting serial estimate so a quality transition can be inspected.
    if (m->source >= COARSE && m->source < PPS && served.source)
        snprintf(delta, sizeof delta, "%" PRId64, utc_ns_at(m, now) - utc_ns_at(&served, now));
    difference(pps_delta, m, bank->clocks + PPS_SLOT, now);
    int64_t ns = utc_ns_at(m, now);
    return snprintf(
        buf, cap,
        "{\"source\":\"%s\",\"upstream\":\"%s\",\"selected\":%s,\"synchronized\":%s,"
        "\"stratum\":%u,\"samples\":%" PRIu32 ",\"age_us\":%" PRId64 ","
        "\"baseline_us\":%" PRId64 ",\"last_step_us\":%" PRId64 ","
        "\"utc_s\":%" PRId64 ",\"utc_ns\":%" PRId64 ",\"offset_us\":%" PRId64 ","
        "\"minus_selected_ns\":%s,\"minus_pps_ns\":%s,\"phase_correction_ns\":%" PRId64 ","
        "\"frequency_ppb\":%" PRId32 ",\"frequency_adjustment_ppb\":%" PRId32 ","
        "\"fit_ppb\":%.6f,\"fit_sigma_ppb\":%.6g,"
        "\"phase_sigma_ns\":%.0f,\"frequency_sigma_ppb\":%" PRIu32 ","
        "\"dispersion_us\":%" PRId64 ",\"root_distance_us\":%s,\"rx_minus_tx_ns\":%s,"
        "\"learned_offset_ns\":%s,\"applied_offset_ns\":%" PRId32 ",\"calibration_samples\":%u,"
        "\"corrected_minus_selected_ns\":%s,\"calibration_floor_us\":%" PRIu32 "}",
        clock_kind(m), peer, i == bank->selected && !bank->standby.source ? "true" : "false",
        live ? "true" : "false", (unsigned)(live ? (m->stratum ? m->stratum : 1) : 16), m->samples,
        now - m->tick, m->baseline_us, m->step, (int64_t)(ns / NTP_NS), (int64_t)(ns % NTP_NS), ns / 1000 - now, delta, pps_delta,
        m->phase_correction_ns, m->ppb, m->frequency_adjustment_ppb, m->fit_ppb,
        1000 * sqrt(m->rate_var), 1000 * predicted_sigma_us(m, now), m->rate_sigma_ppb,
        dispersion_us(&candidate, now), score, raw, learned, candidate.applied_ns, l->count,
        residual, l->value.floor_us);
}

static bool send_clock(const clock_bank_t *bank, unsigned i, const char *key, bool comma,
                       report_sink_t send, void *ctx)
{
    char buf[1280];
    int start = snprintf(buf, sizeof buf, "%s\"%s\":", comma ? "," : "", key);
    if (start < 0 || (size_t)start >= sizeof buf)
        return false;
    int n = describe(buf + start, sizeof buf - start, bank, i);
    return n >= 0 && (size_t)n < sizeof buf - start && send(ctx, buf, start + n);
}

bool clock_report(const clock_bank_t *bank, report_sink_t send, void *ctx)
{
    char buf[640], ln[32], np[32], lp[32], ipps[32], ls[32], is[32];
    const mapping_t *radio = bank->clocks + bank->radio;
    const mapping_t *ip = bank->clocks + IP_SLOT, *pps = bank->clocks + PPS_SLOT,
                    *serial = bank->clocks + serial_slot(bank);
    difference(ln, radio, ip, bank->now);
    difference(np, serial, pps, bank->now);
    difference(lp, radio, pps, bank->now);
    difference(ipps, ip, pps, bank->now);
    difference(ls, radio, serial, bank->now);
    difference(is, ip, serial, bank->now);
    char input[24] = "null";
    if (pps->pps_input_ns && fresh(*pps, bank->now))
        snprintf(input, sizeof input, "%" PRIu32, pps->pps_input_ns);
    int n = snprintf(
        buf, sizeof buf,
        ",\"pps_input_sigma_ns\":%s,\"nmea_correction_us\":%" PRId32
        ",\"selected_clock\":\"%s\",\"comparison_tick_us\":%" PRId64
        ",\"selection_tick_us\":%" PRId64 ","
        "\"comparisons_ns\":{\"lora_minus_ntp\":%s,"
        "\"nmea_minus_pps\":%s,\"lora_minus_pps\":%s,\"ntp_minus_pps\":%s,"
        "\"lora_minus_nmea\":%s,\"ntp_minus_nmea\":%s},\"clocks\":{",
        input, bank->nmea_correction_us, bank->standby.source ? "standby" : clock_kind(bank->clocks + bank->selected), bank->now,
        bank->ranked_at, ln, np, lp, ipps, ls, is);
    if (n < 0 || (size_t)n >= sizeof buf || !send(ctx, buf, n))
        return false;
    const char *names[] = {"NMEA_RTC", "NMEA_SAT", "NMEA_2D", "NMEA_3D", "NMEA_PPS", "ntp", "lora"};
    const unsigned slots[] = {RTC_SLOT, SAT_SLOT, FIX2_SLOT, FIX3_SLOT, PPS_SLOT, IP_SLOT, bank->radio};
    for (unsigned j = 0; j < sizeof slots / sizeof slots[0]; j++) {
        if (!send_clock(bank, slots[j], names[j], j != 0, send, ctx))
            return false;
    }
    const char *peers = "},\"lora_peers\":{";
    if (!send(ctx, peers, strlen(peers)))
        return false;
    bool comma = false;
    for (unsigned i = RADIO_SLOT; i < CLOCK_COUNT; i++) {
        if (!bank->clocks[i].source)
            continue;
        char key[16];
        address(key, bank->clocks[i].upstream);
        if (!send_clock(bank, i, key, comma, send, ctx))
            return false;
        comma = true;
    }
    return send(ctx, "}}", 2);
}
