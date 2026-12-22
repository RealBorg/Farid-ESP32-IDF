#include "farid.h"
#include "ntp_client.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include <string.h>
#include <unistd.h>

static bool query(ntp_peer_t *peer)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *result = NULL;
    if (getaddrinfo(settings.ntp_server, "123", &hints, &result) != 0 || !result)
        return false;
    struct sockaddr_in server = *(struct sockaddr_in *)result->ai_addr;
    freeaddrinfo(result);
    uint32_t ip = server.sin_addr.s_addr;
    if (ip == local_address() || !ip || (ntohl(ip) >> 24) >= 224 || (ntohl(ip) >> 24) == 127)
        return false;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0)
        return false;
    struct timeval timeout = {.tv_sec = 2};
    bool ok = false;
    if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) &&
        !connect(fd, (struct sockaddr *)&server, sizeof server)) {
        uint8_t q[48] = {0x23, 0, 6, (uint8_t)ntp_precision}, p[49];
        // The server echoes this cookie. The local interval uses the monotonic
        // clock even at cold start, when UTC is unknown.
        esp_fill_random(q + 40, 8);
        int64_t start = esp_timer_get_time() * 1000;
        if (send(fd, q, sizeof q, 0) == sizeof q) {
            int n = recv(fd, p, sizeof p, 0);
            int64_t end = esp_timer_get_time() * 1000;
            ok = n == 48 && network_mode() == LINK_STA &&
                 ip_sample(peer, ip, local_address(), q, p, n, start, end);
        }
    }
    close(fd);
    return ok;
}

static void ip_task(void *arg)
{
    ntp_peer_t peer = {0};
    for (;;) {
        if (network_mode() != LINK_STA || !station_ready()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (query(&peer))
            remote_time(IP_SLOT, peer.map);
        else
            note("NTP upstream unavailable");
        vTaskDelay(pdMS_TO_TICKS(64000));
    }
}

void ip_client_start(void)
{
    if (settings.ntp_server[0])
        ESP_ERROR_CHECK(xTaskCreate(ip_task, "ntp_client", 5120, NULL, 5, NULL) == pdPASS
                            ? ESP_OK
                            : ESP_ERR_NO_MEM);
}
