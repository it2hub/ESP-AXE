#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "thermal.h"

typedef struct TestI2cDevice {
    uint8_t registers[256][2];
    unsigned int reads[256];
    unsigned int writes[256];
    esp_err_t read_error[256];
    esp_err_t write_error[256];
    esp_err_t add_error;
    bool added;
} TestI2cDevice;

static TestI2cDevice bus[128];

esp_err_t i2c_bitaxe_add_device(uint8_t address, i2c_master_dev_handle_t *handle, const char *tag)
{
    (void)tag;
    assert(address < sizeof(bus) / sizeof(bus[0]));
    TestI2cDevice *device = &bus[address];
    if (device->add_error != ESP_OK) {
        return device->add_error;
    }
    assert(!device->added);
    device->added = true;
    *handle = device;
    return ESP_OK;
}

esp_err_t i2c_bitaxe_register_read(i2c_master_dev_handle_t device, uint8_t reg, uint8_t *buffer, size_t size)
{
    assert(device != NULL && device->added && size <= sizeof(device->registers[reg]));
    ++device->reads[reg];
    if (device->read_error[reg] != ESP_OK) {
        return device->read_error[reg];
    }
    memcpy(buffer, device->registers[reg], size);
    return ESP_OK;
}

esp_err_t i2c_bitaxe_register_write_byte(i2c_master_dev_handle_t device, uint8_t reg, uint8_t value)
{
    assert(device != NULL && device->added);
    ++device->writes[reg];
    if (device->write_error[reg] != ESP_OK) {
        return device->write_error[reg];
    }
    device->registers[reg][0] = value;
    return ESP_OK;
}

static void init_board(DeviceModel board)
{
    memset(bus, 0, sizeof(bus));
    assert(Thermal_init(board, false) == ESP_OK);
}

typedef struct {
    DeviceModel model;
    uint8_t address;
    uint8_t pwm_reg;
    uint8_t min_byte;
    uint8_t max_byte;
    uint8_t tach_lsb;
    uint8_t tach_msb;
    uint16_t tach_bits;
    uint16_t rpm;
} FanCase;

static const FanCase fan_cases[] = {
    { DEVICE_ULTRA, EMC2101_I2CADDR_DEFAULT, EMC2101_REG_FAN_SETTING, 6, 63,
      EMC2101_TACH_LSB, EMC2101_TACH_MSB, 3000, 1800 },
    { DEVICE_SUPRA, EMC2101_I2CADDR_DEFAULT, EMC2101_REG_FAN_SETTING, 6, 63,
      EMC2101_TACH_LSB, EMC2101_TACH_MSB, 3000, 1800 },
    { DEVICE_GAMMA, EMC2101_I2CADDR_DEFAULT, EMC2101_REG_FAN_SETTING, 6, 63,
      EMC2101_TACH_LSB, EMC2101_TACH_MSB, 3000, 1800 },
    { DEVICE_GAMMATURBO, EMC2103_I2CADDR_DEFAULT, EMC2103_FAN_SETTING, 25, 255,
      EMC2103_TACH_LSB, EMC2103_TACH_MSB, 16384, 3840 },
    { DEVICE_HEX, EMC2302_I2CADDR_DEFAULT, EMC2302_FAN1_SETTING, 229, 0,
      EMC2302_TACH1_LSB, EMC2302_TACH1_MSB, 16384, 1920 },
    { DEVICE_SUPRAHEX, EMC2302_I2CADDR_DEFAULT, EMC2302_FAN1_SETTING, 229, 0,
      EMC2302_TACH1_LSB, EMC2302_TACH1_MSB, 16384, 1920 },
};

_Static_assert(sizeof(fan_cases) / sizeof(fan_cases[0]) == THERMAL_TEST_SUPPORTED_MODEL_COUNT,
               "Add a thermal test case for each supported device model");

static void test_fan_when_pwm_is_at_bounds_uses_board_driver(void)
{
    for (size_t i = 0; i < sizeof(fan_cases) / sizeof(fan_cases[0]); ++i) {
        const FanCase *board = &fan_cases[i];
        init_board(board->model);
        TestI2cDevice *device = &bus[board->address];
        assert(device->added);

        assert(Thermal_set_fan_percent(board->model, 0.1f) == ESP_OK);
        assert(device->writes[board->pwm_reg] == 1);
        assert(device->registers[board->pwm_reg][0] == board->min_byte);
        assert(Thermal_set_fan_percent(board->model, 1.0f) == ESP_OK);
        assert(device->writes[board->pwm_reg] == 2);
        assert(device->registers[board->pwm_reg][0] == board->max_byte);

        device->registers[board->tach_lsb][0] = (uint8_t)board->tach_bits;
        device->registers[board->tach_msb][0] = (uint8_t)(board->tach_bits >> 8);
        assert(Thermal_get_fan_speed(board->model, 0) == board->rpm);
        assert(device->reads[board->tach_lsb] == 1 && device->reads[board->tach_msb] == 1);
        device->read_error[board->tach_msb] = ESP_ERR_TIMEOUT;
        assert(Thermal_get_fan_speed(board->model, 0) == 0);

        const bool dual_fan = board->model == DEVICE_HEX || board->model == DEVICE_SUPRAHEX;
        assert(Thermal_has_secondary_fan(board->model) == dual_fan);
        assert(Thermal_get_fan_speed(board->model, 2) == 0);
        if (!dual_fan) {
            device->read_error[board->tach_msb] = ESP_OK;
            assert(Thermal_get_fan_speed(board->model, 1) == 0);
            assert(device->reads[board->tach_msb] == 2);
        }
    }
}

static void test_dual_fan_when_tach_data_differs_reports_both_channels_independently(void)
{
    const DeviceModel models[] = { DEVICE_HEX, DEVICE_SUPRAHEX };
    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        init_board(models[i]);
        TestI2cDevice *device = &bus[EMC2302_I2CADDR_DEFAULT];
        device->registers[EMC2302_TACH1_MSB][0] = 0x40;
        device->registers[EMC2302_TACH2_MSB][0] = 0x20;
        assert(Thermal_get_fan_speed(models[i], 0) == 1920);
        assert(Thermal_get_fan_speed(models[i], 1) == 3840);
        assert(device->reads[EMC2302_TACH1_MSB] == 1 && device->reads[EMC2302_TACH2_MSB] == 1);

        device->read_error[EMC2302_TACH2_LSB] = ESP_ERR_TIMEOUT;
        assert(Thermal_get_fan_speed(models[i], 1) == 0);
        assert(Thermal_get_fan_speed(models[i], 0) == 1920);
    }
}

static void test_dual_fan_when_writes_fail_returns_first_error_and_still_writes_both(void)
{
    const DeviceModel models[] = { DEVICE_HEX, DEVICE_SUPRAHEX };
    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        init_board(models[i]);
        TestI2cDevice *device = &bus[EMC2302_I2CADDR_DEFAULT];
        assert(bus[TMP1075_I2CADDR_U7].added && bus[TMP1075_I2CADDR_U8].added);
        assert(device->registers[EMC2302_PWM_POLARITY][0] == 0x1f);

        assert(Thermal_set_fan_percent(models[i], 0.1f) == ESP_OK);
        assert(device->registers[EMC2302_FAN1_SETTING][0] == 229);
        assert(device->registers[EMC2302_FAN2_SETTING][0] == 229);

        device->write_error[EMC2302_FAN1_SETTING] = ESP_ERR_TIMEOUT;
        assert(Thermal_set_fan_percent(models[i], 1.0f) == ESP_ERR_TIMEOUT);
        assert(device->registers[EMC2302_FAN1_SETTING][0] == 229);
        assert(device->registers[EMC2302_FAN2_SETTING][0] == 0);

        device->write_error[EMC2302_FAN2_SETTING] = ESP_FAIL;
        assert(Thermal_set_fan_percent(models[i], 0.5f) == ESP_ERR_TIMEOUT);
        device->write_error[EMC2302_FAN1_SETTING] = ESP_OK;
        assert(Thermal_set_fan_percent(models[i], 0.5f) == ESP_FAIL);
        assert(device->registers[EMC2302_FAN1_SETTING][0] == 127);
        assert(device->registers[EMC2302_FAN2_SETTING][0] == 0);
        assert(device->writes[EMC2302_FAN1_SETTING] == 4 && device->writes[EMC2302_FAN2_SETTING] == 4);
    }
}

static void set_split_temperature(uint8_t address, uint8_t msb, uint8_t lsb, uint16_t raw)
{
    bus[address].registers[msb][0] = (uint8_t)(raw >> 8);
    bus[address].registers[lsb][0] = (uint8_t)raw;
}

static void test_ultra_and_supra_when_revision_changes_choose_correct_sensor(void)
{
    const DeviceModel models[] = { DEVICE_ULTRA, DEVICE_SUPRA };
    const int revisions[] = { 206, 207, 208, 401, 402, 499, 500 };
    const float expected[][7] = {
        { 47.0f, 65.375f, 47.0f, 47.0f, 65.375f, 65.375f, 47.0f },
        { 47.0f, 47.0f, 47.0f, 47.0f, 65.375f, 65.375f, 47.0f },
    };
    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        init_board(models[i]);
        bus[EMC2101_I2CADDR_DEFAULT].registers[EMC2101_INTERNAL_TEMP][0] = 42;
        set_split_temperature(EMC2101_I2CADDR_DEFAULT, EMC2101_EXTERNAL_TEMP_MSB,
                              EMC2101_EXTERNAL_TEMP_LSB, 0x4160);
        for (size_t j = 0; j < sizeof(revisions) / sizeof(revisions[0]); ++j) {
            GlobalState state = { .device_model = models[i], .board_version = revisions[j], .ASIC_initalized = true };
            assert(Thermal_get_chip_temp(&state) == expected[i][j]);
        }
        bus[EMC2101_I2CADDR_DEFAULT].read_error[EMC2101_INTERNAL_TEMP] = ESP_ERR_TIMEOUT;
        GlobalState state = { .device_model = models[i], .board_version = 401, .ASIC_initalized = true };
        assert(isnan(Thermal_get_chip_temp(&state)));
    }
}

static void test_gamma_when_initialized_uses_calibrated_external_sensor(void)
{
    init_board(DEVICE_GAMMA);
    TestI2cDevice *device = &bus[EMC2101_I2CADDR_DEFAULT];
    assert(device->writes[EMC2101_IDEALITY_FACTOR] == 1);
    assert(device->registers[EMC2101_IDEALITY_FACTOR][0] == EMC2101_IDEALITY_1_0319);
    assert(device->writes[EMC2101_BETA_COMPENSATION] == 1);
    assert(device->registers[EMC2101_BETA_COMPENSATION][0] == EMC2101_BETA_11);
    set_split_temperature(EMC2101_I2CADDR_DEFAULT, EMC2101_EXTERNAL_TEMP_MSB,
                          EMC2101_EXTERNAL_TEMP_LSB, 0x4160);

    GlobalState state = { .device_model = DEVICE_GAMMA, .ASIC_initalized = true };
    assert(Thermal_get_chip_temp(&state) == 65.375f);
    device->read_error[EMC2101_EXTERNAL_TEMP_LSB] = ESP_ERR_TIMEOUT;
    assert(isnan(Thermal_get_chip_temp(&state)));
}

static void test_gamma_turbo_when_one_die_is_hotter_returns_its_temperature(void)
{
    init_board(DEVICE_GAMMATURBO);
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP1_MSB,
                          EMC2103_EXTERNAL_TEMP1_LSB, 0x4160);
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP2_MSB,
                          EMC2103_EXTERNAL_TEMP2_LSB, 0x4720);

    GlobalState state = { .device_model = DEVICE_GAMMATURBO, .board_version = 801, .ASIC_initalized = true };
    assert(Thermal_get_chip_temp(&state) == 71.125f);
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP1_MSB,
                          EMC2103_EXTERNAL_TEMP1_LSB, 0x4800);
    assert(Thermal_get_chip_temp(&state) == 72.0f);

    // Negative values use the same signed 11-bit encoding on both channels.
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP1_MSB,
                          EMC2103_EXTERNAL_TEMP1_LSB, 0xfcc0);
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP2_MSB,
                          EMC2103_EXTERNAL_TEMP2_LSB, 0xfa80);
    assert(Thermal_get_chip_temp(&state) == -3.25f);
}

static void test_gamma_turbo_when_either_sensor_fails_returns_invalid_temperature(void)
{
    init_board(DEVICE_GAMMATURBO);
    GlobalState state = { .device_model = DEVICE_GAMMATURBO, .board_version = 801, .ASIC_initalized = true };

    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP2_MSB,
                          EMC2103_EXTERNAL_TEMP2_LSB, EMC2103_TEMP_DIODE_FAULT | 0x60U);
    assert(isnan(Thermal_get_chip_temp(&state)));
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP2_MSB,
                          EMC2103_EXTERNAL_TEMP2_LSB, 0x4160);
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP1_MSB,
                          EMC2103_EXTERNAL_TEMP1_LSB, EMC2103_TEMP_DIODE_FAULT);
    assert(isnan(Thermal_get_chip_temp(&state)));
    set_split_temperature(EMC2103_I2CADDR_DEFAULT, EMC2103_EXTERNAL_TEMP1_MSB,
                          EMC2103_EXTERNAL_TEMP1_LSB, 0x4160);

    bus[EMC2103_I2CADDR_DEFAULT].read_error[EMC2103_EXTERNAL_TEMP1_MSB] = ESP_ERR_TIMEOUT;
    assert(isnan(Thermal_get_chip_temp(&state)));
    bus[EMC2103_I2CADDR_DEFAULT].read_error[EMC2103_EXTERNAL_TEMP1_MSB] = ESP_OK;
    bus[EMC2103_I2CADDR_DEFAULT].read_error[EMC2103_EXTERNAL_TEMP2_LSB] = ESP_ERR_TIMEOUT;
    assert(isnan(Thermal_get_chip_temp(&state)));
}

static void set_tmp1075_temperature(uint8_t address, uint16_t raw)
{
    bus[address].registers[TMP1075_TEMP_REG][0] = (uint8_t)(raw >> 8);
    bus[address].registers[TMP1075_TEMP_REG][1] = (uint8_t)raw;
}

static void test_hex_and_suprahex_when_one_side_is_hotter_return_its_temperature(void)
{
    const DeviceModel models[] = { DEVICE_HEX, DEVICE_SUPRAHEX };
    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        init_board(models[i]);
        GlobalState state = { .device_model = models[i], .ASIC_initalized = true };
        set_tmp1075_temperature(TMP1075_I2CADDR_U7, 0x3b80);
        set_tmp1075_temperature(TMP1075_I2CADDR_U8, 0x4160);
        assert(Thermal_get_chip_temp(&state) == 65.375f);
        set_tmp1075_temperature(TMP1075_I2CADDR_U7, 0x4800);
        assert(Thermal_get_chip_temp(&state) == 72.0f);

        bus[TMP1075_I2CADDR_U7].read_error[TMP1075_TEMP_REG] = ESP_ERR_TIMEOUT;
        assert(isnan(Thermal_get_chip_temp(&state)));
        bus[TMP1075_I2CADDR_U7].read_error[TMP1075_TEMP_REG] = ESP_OK;
        bus[TMP1075_I2CADDR_U8].read_error[TMP1075_TEMP_REG] = ESP_ERR_TIMEOUT;
        assert(isnan(Thermal_get_chip_temp(&state)));
    }
}

static void test_init_when_a_component_fails_returns_error_without_following_writes(void)
{
    memset(bus, 0, sizeof(bus));
    bus[TMP1075_I2CADDR_U8].add_error = ESP_ERR_TIMEOUT;
    assert(Thermal_init(DEVICE_HEX, false) == ESP_ERR_TIMEOUT);
    assert(!bus[EMC2302_I2CADDR_DEFAULT].added);

    bus[EMC2101_I2CADDR_DEFAULT].write_error[EMC2101_IDEALITY_FACTOR] = ESP_ERR_TIMEOUT;
    assert(Thermal_init(DEVICE_GAMMA, false) == ESP_ERR_TIMEOUT);
    assert(bus[EMC2101_I2CADDR_DEFAULT].writes[EMC2101_BETA_COMPENSATION] == 0);
}

static void test_unsupported_board_and_invalid_pwm_return_errors_without_hardware(void)
{
    memset(bus, 0, sizeof(bus));
    GlobalState state = { .device_model = DEVICE_UNKNOWN, .ASIC_initalized = true };
    assert(Thermal_init(state.device_model, false) == ESP_ERR_NOT_SUPPORTED);
    assert(Thermal_set_fan_percent(state.device_model, 0.5f) == ESP_ERR_NOT_SUPPORTED);
    assert(isnan(Thermal_get_chip_temp(&state)));
    assert(!Thermal_has_secondary_fan(state.device_model));
    assert(Thermal_get_fan_speed(state.device_model, 0) == 0);
    state = (GlobalState){ .device_model = DEVICE_GAMMA, .ASIC_initalized = false };
    assert(isnan(Thermal_get_chip_temp(&state)));

    assert(Thermal_set_fan_percent(DEVICE_HEX, NAN) == ESP_ERR_INVALID_ARG);
    assert(Thermal_set_fan_percent(DEVICE_HEX, INFINITY) == ESP_ERR_INVALID_ARG);
    assert(Thermal_set_fan_percent(DEVICE_HEX, -0.1f) == ESP_ERR_INVALID_ARG);
    assert(Thermal_set_fan_percent(DEVICE_HEX, 1.1f) == ESP_ERR_INVALID_ARG);
}

int main(void)
{
    test_fan_when_pwm_is_at_bounds_uses_board_driver();
    test_dual_fan_when_writes_fail_returns_first_error_and_still_writes_both();
    test_dual_fan_when_tach_data_differs_reports_both_channels_independently();
    test_ultra_and_supra_when_revision_changes_choose_correct_sensor();
    test_gamma_when_initialized_uses_calibrated_external_sensor();
    test_gamma_turbo_when_one_die_is_hotter_returns_its_temperature();
    test_gamma_turbo_when_either_sensor_fails_returns_invalid_temperature();
    test_hex_and_suprahex_when_one_side_is_hotter_return_its_temperature();
    test_init_when_a_component_fails_returns_error_without_following_writes();
    test_unsupported_board_and_invalid_pwm_return_errors_without_hardware();
    puts("Thermal driver dispatch: 10 passed, 0 failed");
    return 0;
}
