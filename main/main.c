#include "farid.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "nvs_flash.h"

void app_main(void)
{
    ESP_LOGI("farid", "Heltec V4.3; PSRAM %u bytes", (unsigned)esp_psram_get_size());
    receiver_start();
    if (CONFIG_FARID_SSID[0]) {
        ESP_ERROR_CHECK(nvs_flash_init());
        network_start();
    } else
        ESP_LOGW("farid", "Receiver only: set FARID SSID in menuconfig for NTP");
}
