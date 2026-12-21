#include "pages.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "farid.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "nvs_flash.h"

void app_main(void)
{
    ESP_LOGI("farid", "Heltec V4.3; PSRAM %u bytes", (unsigned)esp_psram_get_size());
    measure_precision(esp_timer_get_time);
    ESP_LOGI("ntp", "Measured clock precision 2^%d seconds", ntp_precision);
    load_settings();
    battery_sample();
    stream_init();
    receiver_start();
    display_start();
    radio_start();
    bool network = settings.ssid[0] && ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_init()) == ESP_OK;
    if (network)
        network_start();
    else
        ESP_LOGW("farid", "Receiver only: provision Wi-Fi with configure.py");
    int64_t sample = esp_timer_get_time() + 10 * SECOND, save = esp_timer_get_time() + 900 * SECOND;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (network)
            network_poll();
        int64_t now = esp_timer_get_time();
        if (now >= sample) {
            battery_sample();
            sample = now + 10 * SECOND;
        }
        if (now >= save) {
            mapping_t m = snapshot();
            if (fresh(m, esp_timer_get_time()))
                save_clock(m);
            save = now + 900 * SECOND;
        }
    }
}
