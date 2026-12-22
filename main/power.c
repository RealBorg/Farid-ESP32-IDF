#include "farid.h"
#include "policy.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_pm.h"
#include "esp_private/esp_clk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>

#ifndef CONFIG_PM_ENABLE
#error FARID requires ESP-IDF power management
#endif

static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t cal;
static atomic_int millivolts;
static int last_valid;

int cpu_mhz(void)
{
    return esp_clk_cpu_freq() / 1000000;
}
int battery_mv(void)
{
    return millivolts;
}
static atomic_int timeout = 30;
int display_timeout(void)
{
    return timeout;
}

static bool init_adc(void)
{
    adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    adc_oneshot_chan_cfg_t channel = {.atten = ADC_ATTEN_DB_2_5, .bitwidth = ADC_BITWIDTH_DEFAULT};
    adc_cali_curve_fitting_config_t cfg = {.unit_id = ADC_UNIT_1,
                                           .chan = ADC_CHANNEL_0,
                                           .atten = channel.atten,
                                           .bitwidth = channel.bitwidth};
    return gpio_set_direction(37, GPIO_MODE_OUTPUT) == ESP_OK &&
           adc_oneshot_new_unit(&unit, &adc) == ESP_OK &&
           adc_oneshot_config_channel(adc, ADC_CHANNEL_0, &channel) == ESP_OK &&
           adc_cali_create_scheme_curve_fitting(&cfg, &cal) == ESP_OK;
}
static int read_mv(void)
{
    if (!cal)
        return 0;
    int sum = 0;
    gpio_set_level(37, BATTERY_ON);
    vTaskDelay(pdMS_TO_TICKS(5) + 2);
    for (int i = 0; i < 8; i++) {
        int raw, mv;
        if (adc_oneshot_read(adc, ADC_CHANNEL_0, &raw) || adc_cali_raw_to_voltage(cal, raw, &mv)) {
            sum = 0;
            break;
        }
        sum += mv;
    }
    gpio_set_level(37, !BATTERY_ON);
    int mv = (sum * 49 + 40) / 80; // Average eight readings, nominal 4.9:1 divider.
    return mv >= 2500 && mv <= 4500 ? mv : 0;
}
void battery_sample(void)
{
    static bool started;
    static int applied;
    if (!started) {
        started = true;
        if (!init_adc())
            note("Battery ADC unavailable");
    }
    int mv = read_mv();
    millivolts = mv;
    if (mv)
        last_valid = mv;
    timeout = idle_seconds(last_valid);
    int mhz = profile_mhz(last_valid);
    if (applied == mhz)
        return;
    // Keep APB at 80 MHz for PPS capture and UART. No idle DFS or light sleep.
    esp_pm_config_t cfg = {.max_freq_mhz = mhz, .min_freq_mhz = mhz, .light_sleep_enable = false};
    if (ESP_ERROR_CHECK_WITHOUT_ABORT(esp_pm_configure(&cfg)) == ESP_OK) {
        applied = mhz;
        note("Battery %d mV, CPU %d MHz", mv, mhz);
    }
}
