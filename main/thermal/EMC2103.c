#include <stdio.h>
#include <math.h>
#include "esp_log.h"
#include "esp_check.h"

#include "i2c_bitaxe.h"
#include "EMC2103.h"

static const char * TAG = "EMC2103";

static i2c_master_dev_handle_t EMC2103_dev_handle;

/**
 * @brief Initialize the EMC2103 sensor.
 *
 * @return esp_err_t ESP_OK on success, or an error code on failure.
 */
esp_err_t EMC2103_init(bool invertPolarity) {

    if (i2c_bitaxe_add_device(EMC2103_I2CADDR_DEFAULT, &EMC2103_dev_handle, TAG) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add device");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "EMC2103 init with polarity %d", invertPolarity);

    // Configure the fan setting
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(EMC2103_dev_handle, EMC2103_CONFIGURATION1, 0), TAG, "Failed to configure EMC2103");

    if (invertPolarity) {
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(EMC2103_dev_handle, EMC2103_PWM_CONFIG, 0x01), TAG, "Failed to configure fan polarity");
    }

    return ESP_OK;

}

/**
 * @brief Set the fan speed as a percentage.
 *
 * @param percent The desired fan speed as a percentage (0.0 to 1.0).
 */
esp_err_t EMC2103_set_fan_speed(float percent)
{
    if (!isfinite(percent) || percent < 0.0f || percent > 1.0f) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t setting = (uint8_t) (255.0 * percent);
    //ESP_LOGI(TAG, "Setting fan speed to %.2f%% (%d)", percent*100.0, setting);
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(EMC2103_dev_handle, EMC2103_FAN_SETTING, setting), TAG, "Failed to set fan speed");
    return ESP_OK;
}

/**
 * @brief Get the current fan speed in RPM.
 *
 * @return uint16_t The fan speed in RPM.
 */
uint16_t EMC2103_get_fan_speed(void)
{
    uint8_t tach_lsb, tach_msb;
    uint16_t reading;
    uint32_t RPM;

    if (i2c_bitaxe_register_read(EMC2103_dev_handle, EMC2103_TACH_LSB, &tach_lsb, 1) != ESP_OK ||
            i2c_bitaxe_register_read(EMC2103_dev_handle, EMC2103_TACH_MSB, &tach_msb, 1) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read fan tachometer");
        return 0;
    }

    // ESP_LOGI(TAG, "Raw Fan Speed = %02X %02X", tach_msb, tach_lsb);

    reading = tach_lsb | (tach_msb << 8);
    reading >>= 3;
    if (reading == 0 || reading == 0x1fffU) {
        return 0;
    }

    //RPM = (3,932,160 * m)/reading
    //m is the multipler, which is default 2
    RPM = 7864320 / reading;

    // ESP_LOGI(TAG, "Fan Speed = %d RPM", RPM);
    if (RPM == 82) {
        return 0;
    }
    return (uint16_t)(RPM > UINT16_MAX ? UINT16_MAX : RPM);
}

static float read_external_temp(uint8_t msb_reg, uint8_t lsb_reg, unsigned int channel)
{
    uint8_t temp_msb, temp_lsb;
    if (i2c_bitaxe_register_read(EMC2103_dev_handle, msb_reg, &temp_msb, 1) != ESP_OK ||
            i2c_bitaxe_register_read(EMC2103_dev_handle, lsb_reg, &temp_lsb, 1) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read external temperature %u", channel);
        return NAN;
    }

    const uint16_t reading = ((uint16_t)temp_msb << 8) | temp_lsb;
    if ((reading & 0xff00U) == EMC2103_TEMP_DIODE_FAULT) {
        ESP_LOGE(TAG, "EMC2103 external temperature diode %u fault", channel);
        return NAN;
    }

    int16_t signed_reading = (int16_t)(reading >> 5);
    if (signed_reading & 0x0400) {
        signed_reading -= 0x0800;
    }
    return (float)signed_reading / 8.0f;
}

float EMC2103_get_external_temp(void)
{
    const float temp1 = read_external_temp(EMC2103_EXTERNAL_TEMP1_MSB, EMC2103_EXTERNAL_TEMP1_LSB, 1);
    if (!isfinite(temp1)) {
        return NAN;
    }

    const float temp2 = read_external_temp(EMC2103_EXTERNAL_TEMP2_MSB, EMC2103_EXTERNAL_TEMP2_LSB, 2);
    if (!isfinite(temp2)) {
        return NAN;
    }

    // Gamma Turbo connects a thermodiode from each ASIC.
    return fmaxf(temp1, temp2);
}
