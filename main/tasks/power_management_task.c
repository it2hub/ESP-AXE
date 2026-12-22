#include <math.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "asic.h"
#include "fan_control.h"
#include "global_state.h"
#include "nvs_config.h"
#include "power.h"
#include "system.h"
#include "thermal.h"
#include "vcore.h"

#define POLL_RATE_MS 2000
#define FAN_LIMIT_HOLD_MS 60000ULL
#define FAN_LIMIT_MAX_SAMPLE_GAP_MS 4000ULL
#define FAN_LIMIT_ERROR_C 1.0f
#define THROTTLE_TEMP 79.0f
#define THROTTLE_VR_TEMP 105.0f
#define HARD_STOP_TEMP 85.0f
#define HARD_STOP_VR_TEMP 115.0f
#define OVERHEAT_RECOVERY_TEMP 74.0f
#define OVERHEAT_RECOVERY_VR_TEMP 100.0f
#define OVERHEAT_PROTECT_FREQUENCY_MHZ 50
#define OVERHEAT_PROTECT_VOLTAGE_MV 1000
#define HARD_STOP_TIMEOUT_MS (15ULL * 1000ULL)
#define RECOVERY_HOLD_MS (30ULL * 1000ULL)
#define THERMAL_FREQ_STEP_MHZ 5U
#define STARTUP_VOLTAGE_RELEASE_STEP_MV 25U
#define FREQUENCY_RAMP_STEP_MHZ 6.25f
#define FREQUENCY_RAMP_INTERVAL_MS 100U

static const char *TAG = "power_management";

static uint64_t monotonic_time_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static float clamp_ratiof(float value)
{
    if (value < 0.0f) {
        return 0.0f;
    }
    if (value > 1.0f) {
        return 1.0f;
    }
    return value;
}

static float calculate_throttle_ratio(float temperature, float throttle_temp, float hard_stop_temp)
{
    float range = hard_stop_temp - throttle_temp;

    if (range <= 0.0f) {
        return 1.0f;
    }

    return clamp_ratiof((temperature - throttle_temp) / range);
}

static uint16_t quantize_frequency_step(uint16_t frequency_mhz)
{
    if (frequency_mhz <= OVERHEAT_PROTECT_FREQUENCY_MHZ) {
        return OVERHEAT_PROTECT_FREQUENCY_MHZ;
    }

    frequency_mhz = (uint16_t)((frequency_mhz / THERMAL_FREQ_STEP_MHZ) * THERMAL_FREQ_STEP_MHZ);
    if (frequency_mhz < OVERHEAT_PROTECT_FREQUENCY_MHZ) {
        return OVERHEAT_PROTECT_FREQUENCY_MHZ;
    }

    return frequency_mhz;
}

static uint16_t calculate_thermal_frequency_cap(uint16_t requested_frequency_mhz, float chip_temp, float vr_temp)
{
    if (requested_frequency_mhz <= OVERHEAT_PROTECT_FREQUENCY_MHZ) {
        return requested_frequency_mhz;
    }

    float chip_ratio = calculate_throttle_ratio(chip_temp, THROTTLE_TEMP, HARD_STOP_TEMP);
    float vr_ratio = calculate_throttle_ratio(vr_temp, THROTTLE_VR_TEMP, HARD_STOP_VR_TEMP);
    float throttle_ratio = fmaxf(chip_ratio, vr_ratio);

    if (throttle_ratio <= 0.0f) {
        return requested_frequency_mhz;
    }

    uint32_t frequency_range = requested_frequency_mhz - OVERHEAT_PROTECT_FREQUENCY_MHZ;
    float capped_frequency_f =
        (float)requested_frequency_mhz - ((float)frequency_range * throttle_ratio);
    uint16_t capped_frequency = (uint16_t)capped_frequency_f;

    if (capped_frequency >= requested_frequency_mhz) {
        capped_frequency = requested_frequency_mhz - 1U;
    }

    capped_frequency = quantize_frequency_step(capped_frequency);
    if (capped_frequency >= requested_frequency_mhz) {
        if (requested_frequency_mhz > THERMAL_FREQ_STEP_MHZ) {
            capped_frequency =
                quantize_frequency_step((uint16_t)(requested_frequency_mhz - THERMAL_FREQ_STEP_MHZ));
        } else {
            capped_frequency = OVERHEAT_PROTECT_FREQUENCY_MHZ;
        }
    }

    return capped_frequency;
}

bool POWER_MANAGEMENT_should_apply_startup_warmup(uint8_t asic_count, uint16_t requested_core_voltage_mv)
{
    return asic_count > 1 &&
           requested_core_voltage_mv < POWER_MANAGEMENT_STARTUP_WARMUP_VOLTAGE_MV;
}

uint16_t POWER_MANAGEMENT_get_startup_voltage_mv(uint8_t asic_count, uint16_t requested_core_voltage_mv)
{
    if (POWER_MANAGEMENT_should_apply_startup_warmup(asic_count, requested_core_voltage_mv)) {
        return POWER_MANAGEMENT_STARTUP_WARMUP_VOLTAGE_MV;
    }

    return requested_core_voltage_mv;
}

// Preserve the default fan curve for configurations without a setpoint.
static float automatic_fan_speed(float chip_temp)
{
    const float min_temp = 40.0f;
    const float min_fan_speed = 38.0f;

    if (chip_temp < min_temp) {
        return min_fan_speed;
    }
    if (chip_temp >= THROTTLE_TEMP) {
        return FAN_CONTROL_MAX_PWM;
    }
    return min_fan_speed + (chip_temp - min_temp) / (THROTTLE_TEMP - min_temp) *
           (FAN_CONTROL_MAX_PWM - min_fan_speed);
}

typedef struct {
    FanControl controller;
    float applied_pwm;
    uint64_t last_target_update_ms;
    uint64_t limit_since_ms;
    uint16_t target_temp;
    FanTargetStatus pending_limit;
    bool controller_initialized;
    bool write_failed;
} FanManagementState;

static FanTargetStatus update_fan_limit(FanManagementState *fan, uint64_t now_ms)
{
    const float error = fan->controller.filtered_temp - (float)fan->target_temp;
    FanTargetStatus limit = FAN_TARGET_INACTIVE;
    if (fan->applied_pwm == FAN_CONTROL_MAX_PWM && error > FAN_LIMIT_ERROR_C) {
        limit = FAN_TARGET_COOLING_LIMITED;
    } else if (fan->applied_pwm == FAN_CONTROL_MIN_PWM && error < -FAN_LIMIT_ERROR_C) {
        limit = FAN_TARGET_MINIMUM_FAN;
    }

    if (limit != fan->pending_limit) {
        fan->pending_limit = limit;
        fan->limit_since_ms = now_ms;
    }
    if (limit != FAN_TARGET_INACTIVE && now_ms - fan->limit_since_ms >= FAN_LIMIT_HOLD_MS) {
        return limit;
    }
    return FAN_TARGET_REGULATING;
}

static void update_fan(GlobalState *state, FanManagementState *fan, float chip_temp,
                       bool protection_active, uint64_t now_ms)
{
    const bool automatic = !protection_active && nvs_config_get_u16(NVS_CONFIG_AUTO_FAN_SPEED, 1) == 1;
    // The default curve already commands full duty at the ASIC throttle boundary.
    const bool full_fan = protection_active || (automatic && chip_temp >= THROTTLE_TEMP);
    const uint16_t target = automatic && !full_fan ? nvs_config_get_fan_target_temp() : 0;
    const bool target_changed = fan->target_temp != target;
    const uint64_t elapsed_ms = now_ms - fan->last_target_update_ms;

    if (target != 0 && !target_changed && elapsed_ms < POLL_RATE_MS) {
        return;
    }
    if (target_changed) {
        fan->target_temp = target;
        fan->controller_initialized = false;
        fan->pending_limit = FAN_TARGET_INACTIVE;
    }

    float pwm;
    FanControl candidate = fan->controller;
    FanTargetStatus status = FAN_TARGET_INACTIVE;
    if (full_fan) {
        pwm = FAN_CONTROL_MAX_PWM;
        status = protection_active ? FAN_TARGET_PROTECTION : FAN_TARGET_INACTIVE;
    } else if (target != 0) {
        fan->last_target_update_ms = now_ms;
        if (elapsed_ms > FAN_LIMIT_MAX_SAMPLE_GAP_MS) {
            fan->pending_limit = FAN_TARGET_INACTIVE;
        }
        if (fan->controller_initialized) {
            pwm = FAN_CONTROL_step(&candidate, chip_temp, (float)target, (float)elapsed_ms / 1000.0f);
        } else {
            const float seed_pwm = fan->applied_pwm > 0.0f ? fan->applied_pwm : automatic_fan_speed(chip_temp);
            FAN_CONTROL_reset(&candidate, chip_temp, (float)target, seed_pwm);
            pwm = candidate.pwm;
        }
    } else if (automatic) {
        pwm = automatic_fan_speed(chip_temp);
    } else {
        pwm = (float)nvs_config_get_u16_clamped(NVS_CONFIG_FAN_SPEED,
                                              NVS_CONFIG_FAN_SPEED_MAX_PERCENT,
                                              NVS_CONFIG_FAN_SPEED_MIN_PERCENT,
                                              NVS_CONFIG_FAN_SPEED_MAX_PERCENT);
    }

    const esp_err_t error = Thermal_set_fan_percent(state->device_model, pwm / 100.0f);
    if (error == ESP_OK) {
        fan->applied_pwm = pwm;
        if (target != 0) {
            fan->controller = candidate;
            fan->controller_initialized = true;
            status = update_fan_limit(fan, now_ms);
        }
    } else {
        if (!fan->write_failed) {
            ESP_LOGW(TAG, "Failed to set fan PWM to %.1f%%: %s", pwm, esp_err_to_name(error));
        }
        fan->pending_limit = FAN_TARGET_INACTIVE;
        if (target != 0) {
            status = FAN_TARGET_WRITE_ERROR;
        }
    }
    fan->write_failed = error != ESP_OK;

    SYSTEM_stats_lock();
    state->POWER_MANAGEMENT_MODULE.fan_perc = (uint16_t)fan->applied_pwm;
    state->POWER_MANAGEMENT_MODULE.active_fan_target_temp = target;
    state->POWER_MANAGEMENT_MODULE.fan_target_status = status;
    SYSTEM_stats_unlock();
}

void POWER_MANAGEMENT_task(void *pvParameters)
{
    ESP_LOGI(TAG, "Starting");

    GlobalState *GLOBAL_STATE = (GlobalState *)pvParameters;
    PowerManagementModule *power_management = &GLOBAL_STATE->POWER_MANAGEMENT_MODULE;
    SystemModule *sys_module = &GLOBAL_STATE->SYSTEM_MODULE;

    power_management->frequency_multiplier = 1;
    power_management->thermal_protect_active = false;
    power_management->thermal_protect_since_ms = 0;
    sys_module->overheat_mode = 0;

    vTaskDelay(pdMS_TO_TICKS(500));

    uint8_t asic_count = ASIC_get_asic_count(GLOBAL_STATE);
    uint16_t last_core_voltage = 0;
    uint16_t last_asic_frequency = (uint16_t)power_management->frequency_value;
    float frequency_command = power_management->actual_frequency;
    uint16_t thermal_frequency_cap = UINT16_MAX;
    uint64_t recovery_since_ms = 0;
    uint64_t temperature_fault_since_ms = 0;
    bool thermal_shutdown_latched = false;
    FanManagementState fan = {0};
    const bool has_secondary_fan = Thermal_has_secondary_fan(GLOBAL_STATE->device_model);
    uint64_t last_secondary_fan_poll_ms = 0;
    bool startup_release_active = false;
    uint16_t startup_release_voltage = 0;
    float protect_entry_chip_temp = 0.0f;
    float protect_entry_vr_temp = 0.0f;
    uint16_t startup_requested_voltage = VCORE_get_configured_voltage_mv(GLOBAL_STATE);
    bool startup_warmup_active =
        POWER_MANAGEMENT_should_apply_startup_warmup(asic_count, startup_requested_voltage);
    uint64_t startup_warmup_started_ms = monotonic_time_ms();
    uint64_t next_voltage_release_ms = 0;

    if (startup_warmup_active) {
        ESP_LOGI(TAG,
                 "Startup warm-up enabled for %u ASICs: forcing vcore to %umV for %llums",
                 asic_count,
                 POWER_MANAGEMENT_STARTUP_WARMUP_VOLTAGE_MV,
                 (unsigned long long)POWER_MANAGEMENT_STARTUP_WARMUP_DURATION_MS);
    }

    while (1) {
        float measured_input_voltage = Power_get_input_voltage(GLOBAL_STATE);
        float measured_power = Power_get_power(GLOBAL_STATE);
        float measured_current = Power_get_current(GLOBAL_STATE);
        float measured_core_voltage = (float)VCORE_get_voltage_mv(GLOBAL_STATE);
        uint16_t measured_fan_rpm = Thermal_get_fan_speed(GLOBAL_STATE->device_model, 0);
        float chip_temp = Thermal_get_chip_temp(GLOBAL_STATE);
        float vr_temp = Power_get_vreg_temp(GLOBAL_STATE);
        bool temperature_fault = !isfinite(chip_temp) || !isfinite(vr_temp);
        SYSTEM_stats_lock();
        power_management->voltage = measured_input_voltage;
        power_management->power = measured_power;
        power_management->current = measured_current;
        power_management->core_voltage = measured_core_voltage;
        power_management->fan_rpm = measured_fan_rpm;
        if (isfinite(chip_temp)) {
            power_management->chip_temp_avg = chip_temp;
        } else {
            ESP_LOGW(TAG, "Invalid ASIC temperature reading; retaining %.1fC",
                     power_management->chip_temp_avg);
        }
        if (isfinite(vr_temp)) {
            power_management->vr_temp = vr_temp;
        } else {
            ESP_LOGW(TAG, "Invalid regulator temperature reading; retaining %.1fC",
                     power_management->vr_temp);
        }
        SYSTEM_stats_unlock();

        uint64_t now_ms = monotonic_time_ms();
        if (temperature_fault) {
            if (temperature_fault_since_ms == 0) {
                temperature_fault_since_ms = now_ms;
            }
        } else {
            temperature_fault_since_ms = 0;
        }
        bool overheat_triggered =
            temperature_fault ||
            power_management->chip_temp_avg > THROTTLE_TEMP ||
            power_management->vr_temp > THROTTLE_VR_TEMP;
        bool overheat_cleared =
            !temperature_fault &&
            power_management->chip_temp_avg < OVERHEAT_RECOVERY_TEMP &&
            power_management->vr_temp < OVERHEAT_RECOVERY_VR_TEMP;
        bool hard_stop_threshold_reached =
            power_management->chip_temp_avg > HARD_STOP_TEMP ||
            power_management->vr_temp > HARD_STOP_VR_TEMP;

        if (!thermal_shutdown_latched &&
                !power_management->thermal_protect_active &&
                overheat_triggered) {
            power_management->thermal_protect_active = true;
            power_management->thermal_protect_since_ms = now_ms;
            recovery_since_ms = 0;
            protect_entry_chip_temp = power_management->chip_temp_avg;
            protect_entry_vr_temp = power_management->vr_temp;

            ESP_LOGW(TAG,
                     "Thermal protection enabled. VR: %.1fC ASIC: %.1fC",
                     power_management->vr_temp,
                     power_management->chip_temp_avg);
        }

        if (!thermal_shutdown_latched && power_management->thermal_protect_active) {
            bool chip_not_cooling = protect_entry_chip_temp > THROTTLE_TEMP &&
                                    power_management->chip_temp_avg >= protect_entry_chip_temp;
            bool vr_not_cooling = protect_entry_vr_temp > THROTTLE_VR_TEMP &&
                                  power_management->vr_temp >= protect_entry_vr_temp;

            if (hard_stop_threshold_reached ||
                    (temperature_fault && now_ms - temperature_fault_since_ms >= HARD_STOP_TIMEOUT_MS) ||
                    ((now_ms - power_management->thermal_protect_since_ms) >= HARD_STOP_TIMEOUT_MS &&
                     (chip_not_cooling || vr_not_cooling))) {
                ESP_LOGE(TAG,
                         "Thermal hard stop triggered. VR: %.1fC ASIC: %.1fC",
                         power_management->vr_temp,
                         power_management->chip_temp_avg);
                esp_err_t disable_err = Power_disable(GLOBAL_STATE);
                if (disable_err != ESP_OK) {
                    ESP_LOGE(TAG, "Core power disable failed; retrying while shutdown is latched");
                }
                SYSTEM_stats_lock();
                power_management->frequency_value = 0;
                power_management->actual_frequency = 0;
                SYSTEM_stats_unlock();
                SYSTEM_update_hashrate_estimate(GLOBAL_STATE);
                thermal_shutdown_latched = true;
                recovery_since_ms = 0;
                last_core_voltage = disable_err == ESP_OK ? 0 : UINT16_MAX;
                last_asic_frequency = 0;
            } else if (overheat_cleared) {
                if (recovery_since_ms == 0) {
                    recovery_since_ms = now_ms;
                } else if ((now_ms - recovery_since_ms) >= RECOVERY_HOLD_MS) {
                    power_management->thermal_protect_active = false;
                    power_management->thermal_protect_since_ms = 0;
                    recovery_since_ms = 0;
                    ESP_LOGI(TAG,
                             "Thermal protection cleared. VR: %.1fC ASIC: %.1fC",
                             power_management->vr_temp,
                             power_management->chip_temp_avg);
                }
            } else {
                recovery_since_ms = 0;
            }
        }

        if (thermal_shutdown_latched) {
            if (overheat_cleared) {
                if (recovery_since_ms == 0) {
                    recovery_since_ms = now_ms;
                } else if ((now_ms - recovery_since_ms) >= RECOVERY_HOLD_MS) {
                    ESP_LOGW(TAG,
                             "Thermal hard stop cooled down. Restarting controller to safely reinitialize ASICs.");
                    vTaskDelay(pdMS_TO_TICKS(100));
                    esp_restart();
                }
            } else {
                recovery_since_ms = 0;
            }
        }

        const bool protection_active = power_management->thermal_protect_active || thermal_shutdown_latched;
        SYSTEM_stats_lock();
        sys_module->overheat_mode = protection_active;
        SYSTEM_stats_unlock();
        update_fan(GLOBAL_STATE, &fan, chip_temp, protection_active, now_ms);

        uint16_t user_core_voltage = VCORE_get_configured_voltage_mv(GLOBAL_STATE);
        uint16_t user_asic_frequency =
            nvs_config_get_u16_clamped(NVS_CONFIG_ASIC_FREQ,
                                       CONFIG_ASIC_FREQUENCY,
                                       NVS_CONFIG_ASIC_FREQUENCY_MIN_MHZ,
                                       NVS_CONFIG_ASIC_FREQUENCY_MAX_MHZ);
        uint16_t target_core_voltage = user_core_voltage;
        uint16_t target_asic_frequency = user_asic_frequency;
        bool startup_warmup_forcing_voltage = false;

        if (startup_warmup_active) {
            uint64_t warmup_elapsed_ms = now_ms - startup_warmup_started_ms;
            if (warmup_elapsed_ms < POWER_MANAGEMENT_STARTUP_WARMUP_DURATION_MS) {
                uint16_t warmup_voltage =
                    POWER_MANAGEMENT_get_startup_voltage_mv(asic_count, user_core_voltage);
                if (warmup_voltage > target_core_voltage) {
                    target_core_voltage = warmup_voltage;
                    startup_warmup_forcing_voltage = true;
                }
            } else {
                startup_warmup_active = false;
                startup_release_active = true;
                startup_release_voltage = POWER_MANAGEMENT_STARTUP_WARMUP_VOLTAGE_MV;
                ESP_LOGI(TAG,
                         "Startup warm-up window expired after %llums. Returning to normal vcore control (configured %umV)",
                         (unsigned long long)warmup_elapsed_ms,
                         user_core_voltage);
            }
        }

        if (startup_release_active) {
            if (now_ms >= next_voltage_release_ms) {
                startup_release_voltage = last_core_voltage > user_core_voltage + STARTUP_VOLTAGE_RELEASE_STEP_MV
                    ? last_core_voltage - STARTUP_VOLTAGE_RELEASE_STEP_MV : user_core_voltage;
                next_voltage_release_ms = now_ms + POLL_RATE_MS;
            }
            target_core_voltage = startup_release_voltage;
            startup_release_active = startup_release_voltage > user_core_voltage;
        }

        if (power_management->thermal_protect_active) {
            uint16_t cap = temperature_fault ? OVERHEAT_PROTECT_FREQUENCY_MHZ : calculate_thermal_frequency_cap(
                user_asic_frequency,
                power_management->chip_temp_avg,
                power_management->vr_temp);
            // Keep the lowest protective cap until the existing recovery hold
            // completes, so ambient changes do not repeatedly raise/lower PLLs.
            if (cap < thermal_frequency_cap) {
                thermal_frequency_cap = cap;
            }
            target_asic_frequency = thermal_frequency_cap;
        } else {
            thermal_frequency_cap = UINT16_MAX;
        }

        if (thermal_shutdown_latched) {
            target_core_voltage = 0;
            target_asic_frequency = 0;
        }

        // Raise voltage before raising the clock. Finish a downward clock
        // transition before lowering voltage on the series-powered ASICs.
        bool frequency_target_reached =
            fabsf(frequency_command - (float)target_asic_frequency) <= 0.001f;
        bool voltage_change_ready = thermal_shutdown_latched ||
                                    target_core_voltage > last_core_voltage ||
                                    frequency_target_reached;
        bool voltage_ready = true;
        if (target_core_voltage != last_core_voltage && voltage_change_ready) {
            if (thermal_shutdown_latched) {
                ESP_LOGW(TAG, "Thermal hard stop leaving ASIC core voltage disabled");
            } else if (startup_warmup_forcing_voltage) {
                ESP_LOGI(TAG, "Startup warm-up active: forcing vcore voltage to %umV", target_core_voltage);
            } else {
                ESP_LOGI(TAG, "Setting new vcore voltage to %umV", target_core_voltage);
            }

            if (VCORE_set_voltage((float)target_core_voltage / 1000.0f, GLOBAL_STATE) == ESP_OK) {
                last_core_voltage = target_core_voltage;
            } else {
                voltage_ready = false;
            }
        }

        bool ramp_active = !thermal_shutdown_latched && !frequency_target_reached;
        if (ramp_active && (voltage_ready || frequency_command > target_asic_frequency)) {
            if (target_asic_frequency != last_asic_frequency) {
                if (power_management->thermal_protect_active) {
                    ESP_LOGW(TAG,
                             "Thermal protection capping ASIC frequency to %uMHz (requested %uMHz, VR %.1fC, ASIC %.1fC)",
                             target_asic_frequency,
                             user_asic_frequency,
                             power_management->vr_temp,
                             power_management->chip_temp_avg);
                } else {
                    ESP_LOGI(TAG,
                             "New ASIC frequency requested: %uMHz (current: %uMHz)",
                             target_asic_frequency,
                             last_asic_frequency);
                }

                last_asic_frequency = target_asic_frequency;
            }
            float delta = (float)target_asic_frequency - frequency_command;
            float next_command = frequency_command + fminf(FREQUENCY_RAMP_STEP_MHZ,
                                                           fmaxf(-FREQUENCY_RAMP_STEP_MHZ, delta));
            if (ASIC_set_frequency(GLOBAL_STATE, next_command)) {
                frequency_command = next_command;
                if (fabsf(frequency_command - (float)target_asic_frequency) <= 0.001f) {
                    SYSTEM_reset_hashrate_estimate(GLOBAL_STATE);
                }
            }
        }

        if (!thermal_shutdown_latched) {
            VCORE_check_fault(GLOBAL_STATE);
        }
        if (has_secondary_fan &&
                (last_secondary_fan_poll_ms == 0 || now_ms - last_secondary_fan_poll_ms >= POLL_RATE_MS)) {
            const uint16_t fan_rpm = Thermal_get_fan_speed(GLOBAL_STATE->device_model, 1);
            last_secondary_fan_poll_ms = now_ms;
            SYSTEM_stats_lock();
            power_management->fan_rpm_secondary = fan_rpm;
            SYSTEM_stats_unlock();
        }
        SYSTEM_publish_power_snapshot(GLOBAL_STATE);
        vTaskDelay(pdMS_TO_TICKS(ramp_active ? FREQUENCY_RAMP_INTERVAL_MS : POLL_RATE_MS));
    }
}
