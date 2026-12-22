#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "DS4432U.h"
#include "INA260.h"
#include "TPS546.h"
#include "adc.h"
#include "nvs_config.h"
#include "power.h"
#include "vcore.h"

static struct {
    TPS546_CONFIG tps_config;
    int tps_revision;
    unsigned int tps_init_calls;
    unsigned int tps_set_calls;
    unsigned int tps_fault_calls;
    unsigned int legacy_init_calls;
    unsigned int legacy_set_calls;
    unsigned int gpio_calls;
    uint32_t asic_enable_level;
    float last_tps_voltage;
    float last_legacy_voltage;
    uint16_t saved_voltage;
    esp_err_t tps_init_error;
    esp_err_t tps_set_error;
    esp_err_t tps_fault_error;
} fixture;

esp_err_t TPS546_init(TPS546_CONFIG config, int board_version)
{
    fixture.tps_config = config;
    fixture.tps_revision = board_version;
    ++fixture.tps_init_calls;
    return fixture.tps_init_error;
}

esp_err_t TPS546_set_vout(float volts)
{
    fixture.last_tps_voltage = volts;
    ++fixture.tps_set_calls;
    return fixture.tps_set_error;
}

esp_err_t TPS546_check_status(GlobalState *state)
{
    assert(Power_uses_tps546(state));
    ++fixture.tps_fault_calls;
    return fixture.tps_fault_error;
}

float TPS546_get_temperature(void) { return 66.5f; }
float TPS546_get_vin(void) { return 4.875f; }
float TPS546_get_iout(void) { return 8.0f; }
float TPS546_get_vout(void) { return 1.25f; }
const char *TPS546_get_error_message(void) { return "TPS fault"; }

esp_err_t DS4432U_init(void)
{
    ++fixture.legacy_init_calls;
    return ESP_OK;
}

esp_err_t DS4432U_set_voltage(float vout)
{
    fixture.last_legacy_voltage = vout;
    ++fixture.legacy_set_calls;
    return ESP_OK;
}

esp_err_t INA260_init(void)
{
    ++fixture.legacy_init_calls;
    return ESP_OK;
}

bool INA260_installed(void) { return true; }
float INA260_read_current(void) { return 2500.0f; }
float INA260_read_voltage(void) { return 5000.0f; }
float INA260_read_power(void) { return 12500.0f; }
int16_t ADC_get_vcore(void) { return 1200; }

esp_err_t gpio_set_level(int pin, uint32_t level)
{
    assert(pin == CONFIG_GPIO_ASIC_ENABLE);
    fixture.asic_enable_level = level;
    ++fixture.gpio_calls;
    return ESP_OK;
}

esp_err_t gpio_set_direction(int pin, gpio_mode_t mode)
{
    assert(pin == CONFIG_GPIO_ASIC_ENABLE && mode == GPIO_MODE_OUTPUT);
    ++fixture.gpio_calls;
    return ESP_OK;
}

esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->pin_bit_mask == (1ULL << CONFIG_GPIO_PLUG_SENSE) && config->mode == GPIO_MODE_INPUT);
    ++fixture.gpio_calls;
    return ESP_OK;
}

int gpio_get_level(int pin)
{
    assert(pin == CONFIG_GPIO_PLUG_SENSE);
    ++fixture.gpio_calls;
    return 1;
}

uint16_t nvs_config_get_u16_clamped(const char *key, uint16_t default_value, uint16_t min_value, uint16_t max_value)
{
    assert(strcmp(key, NVS_CONFIG_ASIC_VOLTAGE) == 0);
    assert(min_value == NVS_CONFIG_ASIC_VOLTAGE_MIN_MV && max_value == NVS_CONFIG_ASIC_VOLTAGE_MAX_MV);
    const uint16_t value = fixture.saved_voltage != 0 ? fixture.saved_voltage : default_value;
    return value < min_value ? min_value : value > max_value ? max_value : value;
}

static void test_tps_routing_when_board_revision_varies_matches_hardware(void)
{
    static const struct {
        DeviceModel model;
        int revision;
        bool tps;
    } boards[] = {
        { DEVICE_ULTRA, 206, false }, { DEVICE_ULTRA, 207, true }, { DEVICE_ULTRA, 208, false },
        { DEVICE_ULTRA, 401, false }, { DEVICE_ULTRA, 402, true }, { DEVICE_ULTRA, 499, true },
        { DEVICE_ULTRA, 500, false }, { DEVICE_SUPRA, 207, false }, { DEVICE_SUPRA, 401, false },
        { DEVICE_SUPRA, 402, true }, { DEVICE_SUPRA, 499, true }, { DEVICE_SUPRA, 500, false },
        { DEVICE_GAMMA, 600, true }, { DEVICE_GAMMATURBO, 801, true },
        { DEVICE_HEX, 300, true }, { DEVICE_SUPRAHEX, 303, true },
        { DEVICE_UNKNOWN, 207, false },
    };
    for (size_t i = 0; i < sizeof(boards) / sizeof(boards[0]); ++i) {
        const GlobalState state = { .device_model = boards[i].model, .board_version = boards[i].revision };
        assert(Power_uses_tps546(&state) == boards[i].tps);
    }
}

static void test_ultra_207_when_power_starts_uses_its_tps_thresholds(void)
{
    memset(&fixture, 0, sizeof(fixture));
    GlobalState ultra = { .device_model = DEVICE_ULTRA, .board_version = 207 };
    assert(VCORE_init(&ultra) == ESP_OK);
    assert(fixture.tps_init_calls == 1 && fixture.tps_revision == 207);
    assert(fixture.tps_config.TPS546_INIT_VIN_ON == 4.8f);
    assert(fixture.tps_config.TPS546_INIT_VIN_OFF == 4.5f);
    assert(fixture.tps_config.TPS546_INIT_VOUT_COMMAND == 1.2f);
    assert(fixture.gpio_calls == 0 && fixture.legacy_init_calls == 0);

    fixture.tps_init_error = ESP_ERR_TIMEOUT;
    assert(VCORE_init(&ultra) == ESP_ERR_TIMEOUT);
    assert(fixture.gpio_calls == 0 && fixture.legacy_init_calls == 0);

    fixture.tps_init_error = ESP_OK;
    GlobalState supra = { .device_model = DEVICE_SUPRA, .board_version = 402 };
    assert(VCORE_init(&supra) == ESP_OK);
    assert(fixture.tps_init_calls == 3 && fixture.tps_revision == 402);
    assert(fixture.tps_config.TPS546_INIT_VIN_ON == 4.5f);
    assert(fixture.tps_config.TPS546_INIT_VIN_OFF == 4.0f);
    assert(fixture.gpio_calls == 0 && fixture.legacy_init_calls == 0);
}

static void test_legacy_boards_when_rail_is_disabled_use_gpio_and_not_the_dac(void)
{
    GlobalState boards[] = {
        { .device_model = DEVICE_ULTRA, .board_version = 206 },
        { .device_model = DEVICE_SUPRA, .board_version = 207 },
    };
    for (size_t i = 0; i < sizeof(boards) / sizeof(boards[0]); ++i) {
        memset(&fixture, 0, sizeof(fixture));
        GlobalState *state = &boards[i];
        assert(VCORE_init(state) == ESP_OK);
        assert(fixture.legacy_init_calls == 2 && fixture.tps_init_calls == 0);
        assert(fixture.gpio_calls > 0 && fixture.asic_enable_level == 0);
        assert(Power_get_input_voltage(state) == 5000.0f && Power_get_current(state) == 2500.0f);
        assert(Power_get_power(state) == 12.5f && Power_get_vreg_temp(state) == 0.0f);

        assert(VCORE_set_voltage(1.25f, state) == ESP_OK && fixture.last_legacy_voltage == 1.25f);
        assert(VCORE_check_fault(state) == ESP_OK && VCORE_get_fault_string(state) == NULL);
        assert(Power_disable(state) == ESP_OK && fixture.asic_enable_level == 1);
        assert(fixture.legacy_set_calls == 1 && fixture.tps_set_calls == 0 && fixture.tps_fault_calls == 0);
    }
}

static void test_ultra_207_when_power_reports_or_shuts_down_uses_tps(void)
{
    memset(&fixture, 0, sizeof(fixture));
    GlobalState state = { .device_model = DEVICE_ULTRA, .board_version = 207 };
    assert(Power_get_input_voltage(&state) == 4875.0f);
    assert(Power_get_current(&state) == 8000.0f);
    assert(Power_get_power(&state) == 15.0f);
    assert(Power_get_vreg_temp(&state) == 66.5f);
    assert(VCORE_get_voltage_mv(&state) == 1200);

    fixture.tps_fault_error = ESP_ERR_TIMEOUT;
    assert(VCORE_check_fault(&state) == ESP_ERR_TIMEOUT && fixture.tps_fault_calls == 1);
    assert(strcmp(VCORE_get_fault_string(&state), "TPS fault") == 0);
    assert(VCORE_set_voltage(1.25f, &state) == ESP_OK && fixture.last_tps_voltage == 1.25f);
    fixture.tps_set_error = ESP_ERR_TIMEOUT;
    assert(Power_disable(&state) == ESP_ERR_TIMEOUT && fixture.last_tps_voltage == 0.0f);
    fixture.tps_set_error = ESP_OK;
    assert(Power_disable(&state) == ESP_OK && fixture.last_tps_voltage == 0.0f);
    assert(fixture.tps_set_calls == 3 && fixture.legacy_set_calls == 0 && fixture.gpio_calls == 0);
}

static void test_voltage_when_nvs_is_empty_uses_board_default_and_accepts_override(void)
{
    memset(&fixture, 0, sizeof(fixture));
    const GlobalState ultra = { .device_model = DEVICE_ULTRA, .board_version = 207 };
    const GlobalState legacy = { .device_model = DEVICE_ULTRA, .board_version = 206 };
    const GlobalState supra = { .device_model = DEVICE_SUPRA, .board_version = 207 };
    assert(VCORE_get_configured_voltage_mv(&ultra) == 1200);
    assert(VCORE_get_configured_voltage_mv(&legacy) == CONFIG_ASIC_VOLTAGE);
    assert(VCORE_get_configured_voltage_mv(&supra) == CONFIG_ASIC_VOLTAGE);

    fixture.saved_voltage = 1275;
    assert(VCORE_get_configured_voltage_mv(&ultra) == 1275);
    fixture.saved_voltage = 1;
    assert(VCORE_get_configured_voltage_mv(&ultra) == NVS_CONFIG_ASIC_VOLTAGE_MIN_MV);
}

static void test_series_rail_when_voltage_changes_uses_three_chip_voltage(void)
{
    memset(&fixture, 0, sizeof(fixture));
    GlobalState state = { .device_model = DEVICE_HEX, .board_version = 300 };
    assert(VCORE_set_voltage(1.25f, &state) == ESP_OK && fixture.last_tps_voltage == 3.75f);
    assert(Power_disable(&state) == ESP_OK && fixture.last_tps_voltage == 0.0f);
    assert(VCORE_set_voltage(NAN, &state) == ESP_ERR_INVALID_ARG);
    assert(fixture.tps_set_calls == 2 && fixture.legacy_set_calls == 0 && fixture.gpio_calls == 0);
}

int main(void)
{
    test_tps_routing_when_board_revision_varies_matches_hardware();
    test_ultra_207_when_power_starts_uses_its_tps_thresholds();
    test_legacy_boards_when_rail_is_disabled_use_gpio_and_not_the_dac();
    test_ultra_207_when_power_reports_or_shuts_down_uses_tps();
    test_voltage_when_nvs_is_empty_uses_board_default_and_accepts_override();
    test_series_rail_when_voltage_changes_uses_three_chip_voltage();
    puts("Board power routing: 6 passed, 0 failed");
    return 0;
}
