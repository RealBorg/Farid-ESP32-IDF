#include "observations.h"
#include "block.h"
#include "pages.h"
#include "track_file.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "farid.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "nvs_flash.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_sleep.h"
#include "esp_system.h"

static SemaphoreHandle_t housekeeping;

static void released(void)
{
    do {
        while (!gpio_get_level(0))
            vTaskDelay(pdMS_TO_TICKS(20));
        vTaskDelay(pdMS_TO_TICKS(50));
    } while (!gpio_get_level(0));
}

static void sleep_boot(void)
{
    gpio_deep_sleep_hold_dis();
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1) {
        rtc_gpio_hold_dis(GPIO_NUM_0);
        rtc_gpio_deinit(GPIO_NUM_0);
        gpio_set_direction(0, GPIO_MODE_INPUT);
        gpio_set_pull_mode(0, GPIO_PULLUP_ONLY);
        released();
    }
}

void sleep_request(bool shutdown, void (*accepted)(void))
{
    released();
    xSemaphoreTake(housekeeping, portMAX_DELAY);
    enum link_mode prior = network_policy();
    if (!network_select(LINK_OFF)) {
        note("Wi-Fi stop failed");
        xSemaphoreGive(housekeeping);
        return;
    }
    ip_client_reset();
    radio_pause(true);
    if (shutdown)
        checkpoint_clocks();
    receiver_pause(true);
    // Finish any concurrent track I/O before stopping the CPUs.
    tracks_quiesce();
    if (shutdown && (!checkpoint_position() || !tracks_flush_locked())) {
        note("Unable to save state before power off");
        tracks_resume();
        receiver_pause(false);
        radio_pause(false);
        network_select(prior);
        xSemaphoreGive(housekeeping);
        return;
    }
    rtc_gpio_pullup_en(GPIO_NUM_0);
    rtc_gpio_pulldown_dis(GPIO_NUM_0);
    ESP_ERROR_CHECK(esp_sleep_enable_ext1_wakeup_io(1ULL << GPIO_NUM_0, ESP_EXT1_WAKEUP_ANY_LOW));
    if (shutdown) {
        if (accepted)
            accepted();
        gpio_set_level(36, 1); // OLED Vext off
        if (BOARD_GNSS) {
            gpio_set_level(34, 1); // GNSS supply off
            gpio_set_level(42, 0);
            gpio_reset_pin(GPIO_NUM_38); // Avoid back-powering through UART TX.
            gpio_set_pull_mode(GPIO_NUM_38, GPIO_FLOATING);
        }
        gpio_set_level(37, !BATTERY_ON);
        gpio_deep_sleep_hold_en();
        esp_deep_sleep_start();
    }
    const gpio_num_t pins[] = {36, 37, 2, 5, 7, 34, 40, 42};
    for (unsigned i = 0; i < (BOARD_GNSS ? sizeof pins / sizeof *pins : 2); i++)
        gpio_hold_en(pins[i]);
    int64_t before = esp_timer_get_time();
    esp_err_t err = esp_light_sleep_start();
    int64_t after = esp_timer_get_time();
    clock_resume_from_sleep(before, after);
    for (unsigned i = 0; i < (BOARD_GNSS ? sizeof pins / sizeof *pins : 2); i++)
        gpio_hold_dis(pins[i]);
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
    rtc_gpio_hold_dis(GPIO_NUM_0);
    rtc_gpio_deinit(GPIO_NUM_0);
    gpio_set_direction(0, GPIO_MODE_INPUT);
    gpio_set_pull_mode(0, GPIO_PULLUP_ONLY);
    tracks_resume();
    receiver_pause(false);
    radio_pause(false);
    if (!network_select(prior))
        note("Wi-Fi resume failed");
    note("Standby exit: %s", esp_err_to_name(err));
    xSemaphoreGive(housekeeping);
    released();
}

void device_sleep(bool shutdown)
{
    sleep_request(shutdown, NULL);
}

void state_files_lock(void)
{
    xSemaphoreTake(housekeeping, portMAX_DELAY);
}

void state_files_unlock(void)
{
    xSemaphoreGive(housekeeping);
}

const char *upload_config(const char *data)
{
    xSemaphoreTake(housekeeping, portMAX_DELAY);
    const char *error = config_write(data);
    xSemaphoreGive(housekeeping);
    return error;
}

void reboot_request(void (*accepted)(void))
{
    xSemaphoreTake(housekeeping, portMAX_DELAY);
    tracks_quiesce();
    checkpoint_clocks();
    if (checkpoint_position() && (!settings.tracking_autosave || tracks_flush_locked())) {
        accepted();
        esp_restart();
    }
    tracks_resume();
    xSemaphoreGive(housekeeping);
}

void app_main(void)
{
    sleep_boot();
#ifdef CONFIG_SPIRAM
    ESP_LOGI("farid", BOARD_NAME "; PSRAM %u bytes", (unsigned)esp_psram_get_size());
#else
    ESP_LOGI("farid", BOARD_NAME);
#endif
    measure_precision(esp_timer_get_time);
    ESP_LOGI("ntp", "Measured clock precision 2^%d seconds", ntp_precision);
    tracks_init();
    load_settings();
    observations_init();
    battery_sample();
    housekeeping = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(housekeeping ? ESP_OK : ESP_ERR_NO_MEM);
    stream_init();
    receiver_start();
    radio_start();
    bool network = settings.ssid[0] && ESP_ERROR_CHECK_WITHOUT_ABORT(nvs_flash_init()) == ESP_OK;
    if (network)
        network_start();
    else
        ESP_LOGW("farid", "Receiver only: upload config.json with faridctl");
    display_start();
    usb_start();
    int64_t beacon = esp_timer_get_time() + settings.beacon_interval * SECOND;
    int64_t autosave = esp_timer_get_time() + settings.tracking_autosave * SECOND;
    int64_t sample = esp_timer_get_time() + 10 * SECOND, save = esp_timer_get_time() + 900 * SECOND;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        xSemaphoreTake(housekeeping, portMAX_DELAY);
        clock_housekeeping();
        tracks_poll();
        if (network)
            network_poll();
        int64_t now = esp_timer_get_time();
        if (settings.lora_tx && settings.beacon_interval && now >= beacon) {
            send_beacon();
            beacon = now + settings.beacon_interval * SECOND;
        }
        if (settings.tracking_autosave && now >= autosave) {
            bool ok = tracks_save();
            autosave = now + (ok ? settings.tracking_autosave : 5) * SECOND;
        }
        if (now >= sample) {
            battery_sample();
            observations_temperature();
            sample = now + 10 * SECOND;
        }
        if (now >= save) {
            checkpoint_clocks();
            if (!checkpoint_position())
                note("Position checkpoint failed");
            save = now + 900 * SECOND;
        }
        xSemaphoreGive(housekeeping);
    }
}
