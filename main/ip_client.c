#include "farid.h"
#include "ntp_client.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include <string.h>
#include <unistd.h>

#include <stdatomic.h>

static atomic_uint reset_generation;

void ip_client_reset(void)
{
    atomic_fetch_add(&reset_generation, 1);
}

static _Atomic(const char *) result_code = "waiting_for_sta";

const char *ip_client_status(void)
{
    return settings.ntp_server[0] ? atomic_load(&result_code) : "disabled";
}

static const char *query(ntp_peer_t *peer)
{
    struct sockaddr_in server = {.sin_family = AF_INET, .sin_port = htons(123)};
    if (inet_pton(AF_INET, settings.ntp_server, &server.sin_addr) != 1) {
        struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *result = NULL;
        if (getaddrinfo(settings.ntp_server, NULL, &hints, &result) != 0 || !result)
            return "resolution_failed";
        server.sin_addr = ((struct sockaddr_in *)result->ai_addr)->sin_addr;
        freeaddrinfo(result);
    }
    uint32_t ip = server.sin_addr.s_addr;
    if (ip == local_address() || !ip || (ntohl(ip) >> 24) >= 224 || (ntohl(ip) >> 24) == 127)
        return "invalid_or_local_address";
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0)
        return "socket_failed";
    struct timeval timeout = {.tv_sec = 2};
    const char *status = "socket_setup_failed";
    if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) &&
        !connect(fd, (struct sockaddr *)&server, sizeof server)) {
        uint8_t q[48] = {0x23, 0, 6, (uint8_t)ntp_precision}, p[49];
        // The server echoes this cookie. The local interval uses the monotonic
        // clock even at cold start, when UTC is unknown.
        esp_fill_random(q + 40, 8);
        int64_t start = esp_timer_get_time() * 1000;
        status = "send_failed";
        if (send(fd, q, sizeof q, 0) == sizeof q) {
            int n = recv(fd, p, sizeof p, 0);
            int64_t end = esp_timer_get_time() * 1000;
            uint32_t self = local_address();
            if (n < 0)
                status = "receive_failed_or_timeout";
            else if (n != 48)
                status = "unexpected_length";
            else if (network_mode() != LINK_STA || !station_ready())
                status = "waiting_for_sta";
            else if (memcmp(p + 24, q + 40, 8))
                status = "origin_mismatch";
            else if (!p[1])
                status = "kiss_of_death";
            else if (p[1] >= 16 || p[0] >> 6 == 3)
                status = "unsynchronized";
            else if (self && p[1] > 1 && !memcmp(p + 12, &self, 4))
                status = "reference_loop";
            else
                status = ip_sample(peer, ip, self, q, p, n, start, end)
                             ? "accepted" : "sample_rejected";
        }
    }
    close(fd);
    return status;
}

static void ip_task(void *arg)
{
    ntp_peer_t peer = {0};
    unsigned generation = atomic_load(&reset_generation);
    for (;;) {
        unsigned current = atomic_load(&reset_generation);
        if (generation != current) {
            peer = (ntp_peer_t){0};
            generation = current;
        }
        if (network_mode() != LINK_STA || !station_ready()) {
            result_code = "waiting_for_sta";
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        const char *status = query(&peer);
        if (atomic_load(&reset_generation) != generation)
            continue;
        result_code = status;
        if (!strcmp(status, "accepted"))
            remote_time(IP_SLOT, peer.map);
        else {
            // Withdraw a previously accepted estimate immediately on a feedback loop.
            if (!strcmp(status, "reference_loop") || !strcmp(status, "unsynchronized")) {
                peer = (ntp_peer_t){0};
                remote_time(IP_SLOT, peer.map);
            } else if (peer.map.holdover)
                remote_time(IP_SLOT, peer.map);
            note("NTP: %s", status);
        }
        for (int i = 0; i < 64 && atomic_load(&reset_generation) == generation; i++)
            vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void ip_client_start(void)
{
    if (settings.ntp_server[0])
        ESP_ERROR_CHECK(xTaskCreate(ip_task, "ntp_client", 5120, NULL, 5, NULL) == pdPASS
                            ? ESP_OK
                            : ESP_ERR_NO_MEM);
}
