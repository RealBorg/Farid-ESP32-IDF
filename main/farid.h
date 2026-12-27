#pragma once
#include "board.h"
#include "casic.h"
#include "settings.h"
#include "ntp_client.h"
void receiver_start(void);
const char *gnss_query(const char *name, uint8_t out[CASIC_PAYLOAD_BYTES], size_t *size);
mapping_t snapshot(void);
const char *gnss_set_tmode(const casic_tmode_t *mode);
const char *gnss_set_tp(const casic_tp_t *tp);
void network_start(void);
void display_start(void);
void stream_init(void);
void stream_start(void);
void incoming(const char *line, size_t len, int64_t tick);
void station_ip(uint32_t ip);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
typedef struct {
    int64_t nmea, signal, fix;
} activity_t;
mapping_t receiver_status(activity_t *activity);
void battery_sample(void);
int battery_mv(void);
int display_timeout(void);
int cpu_mhz(void);
void network_poll(void);
bool wifi_enabled(void);
bool ap_available(void);
int home_distance(void);

enum link_mode { LINK_OFF, LINK_STA, LINK_AP, LINK_AUTO };
enum link_mode network_mode(void);
enum link_mode network_policy(void);
bool network_select(enum link_mode mode);
bool send_beacon(void);
bool radio_send_beacon(unsigned addr, unsigned net, int dbm);
bool send_ntp_beacon(unsigned net, int dbm);
void receiver_pause(bool pause);
void radio_pause(bool pause);
void device_sleep(bool shutdown);
bool send_text(const char *text);
void usb_start(void);
void sleep_request(bool shutdown, void (*accepted)(void));
void reboot_request(void (*accepted)(void));
const char *upload_config(const char *data);
// Serialize direct access to configuration and persisted state with housekeeping.
void state_files_lock(void);
void state_files_unlock(void);
void remote_time(unsigned slot, mapping_t m);
mapping_t clock_snapshot(clock_bank_t *copy, activity_t *activity);
void clock_housekeeping(void);
void checkpoint_clocks(void);
void remember_radio_reference(unsigned slot, int64_t edge);
mapping_t gnss_snapshot(void);
mapping_t nmea_snapshot(void);
void clock_resume_from_sleep(int64_t before, int64_t after);
void ip_client_reset(void);
void discard_radio_edges(void);
int64_t radio_edge_ns(bool tx, bool done);
int64_t pps_event_ns(int64_t event);
uint32_t local_address(void);
bool station_ready(void);
const char *ip_client_status(void);
void ip_client_start(void);
