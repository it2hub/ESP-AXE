#include <math.h>

#include "fan_control.h"

#define TEMPERATURE_DEADBAND_C 0.5f
#define FILTER_TIME_CONSTANT_SECONDS 6.0f
#define MAX_ELAPSED_SECONDS 4.0f
#define PROPORTIONAL_GAIN 3.0f
#define INTEGRAL_GAIN 0.1f

static float clamp(float value, float minimum, float maximum)
{
    return fminf(maximum, fmaxf(minimum, value));
}

static float temperature_error(float temperature, float target)
{
    const float error = temperature - target;
    return copysignf(fmaxf(0.0f, fabsf(error) - TEMPERATURE_DEADBAND_C), error);
}

void FAN_CONTROL_reset(FanControl *state, float chip_temp, float target_temp, float seed_pwm)
{
    state->filtered_temp = chip_temp;
    state->pwm = isfinite(seed_pwm) ? clamp(seed_pwm, FAN_CONTROL_MIN_PWM, FAN_CONTROL_MAX_PWM) : FAN_CONTROL_MAX_PWM;
    state->integral = state->pwm - PROPORTIONAL_GAIN * temperature_error(chip_temp, target_temp);
}

float FAN_CONTROL_step(FanControl *state, float chip_temp, float target_temp, float elapsed_seconds)
{
    if (!isfinite(chip_temp) || !isfinite(target_temp) || !isfinite(elapsed_seconds) || elapsed_seconds <= 0.0f) {
        return state->pwm;
    }

    const float elapsed = fminf(elapsed_seconds, MAX_ELAPSED_SECONDS);
    const float filter_weight = 1.0f - expf(-elapsed / FILTER_TIME_CONSTANT_SECONDS);
    state->filtered_temp += filter_weight * (chip_temp - state->filtered_temp);

    const float error = temperature_error(state->filtered_temp, target_temp);
    const float pwm_without_step = PROPORTIONAL_GAIN * error + state->integral;
    const float integral_step = INTEGRAL_GAIN * error * elapsed;

    // Let integration reach either limit exactly, and only block further movement outward.
    const float bounded_step = clamp(integral_step,
                                    fminf(0.0f, FAN_CONTROL_MIN_PWM - pwm_without_step),
                                    fmaxf(0.0f, FAN_CONTROL_MAX_PWM - pwm_without_step));
    state->integral += bounded_step;
    state->pwm = clamp(pwm_without_step + bounded_step, FAN_CONTROL_MIN_PWM, FAN_CONTROL_MAX_PWM);
    return state->pwm;
}
