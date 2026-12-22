#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "fan_control.h"

static void test_reset_when_seed_is_from_previous_mode_returns_bounded_pwm(void)
{
    FanControl control;
    FAN_CONTROL_reset(&control, 65.0f, 60.0f, 55.0f);
    assert(control.filtered_temp == 65.0f);
    assert(control.pwm == 55.0f);

    FAN_CONTROL_reset(&control, 55.0f, 60.0f, 0.0f);
    assert(control.pwm == 10.0f);
    FAN_CONTROL_reset(&control, 55.0f, 60.0f, 110.0f);
    assert(control.pwm == 100.0f);
}

static void test_step_when_temperature_stays_in_deadband_returns_seed_pwm(void)
{
    FanControl control;
    FAN_CONTROL_reset(&control, 65.0f, 65.0f, 40.0f);

    for (int step = 0; step < 20; ++step) {
        assert(FAN_CONTROL_step(&control, 65.25f, 65.0f, 2.0f) == 40.0f);
    }
}

static void test_step_when_hot_at_pwm_limit_returns_full_pwm_and_can_unwind(void)
{
    FanControl control;
    FAN_CONTROL_reset(&control, 66.0f, 65.0f, 99.95f);

    for (int step = 0; step < 120; ++step) {
        assert(FAN_CONTROL_step(&control, 66.0f, 65.0f, 2.0f) == 100.0f);
    }

    assert(FAN_CONTROL_step(&control, 60.0f, 65.0f, 2.0f) < 98.0f);
}

static void test_step_when_cold_at_pwm_limit_returns_minimum_pwm_and_can_unwind(void)
{
    FanControl control;
    FAN_CONTROL_reset(&control, 64.0f, 65.0f, 10.05f);

    for (int step = 0; step < 120; ++step) {
        assert(FAN_CONTROL_step(&control, 64.0f, 65.0f, 2.0f) == 10.0f);
    }

    assert(FAN_CONTROL_step(&control, 70.0f, 65.0f, 2.0f) > 12.0f);
}

static void test_step_when_elapsed_time_is_large_returns_four_second_update(void)
{
    FanControl delayed;
    FAN_CONTROL_reset(&delayed, 65.0f, 60.0f, 45.0f);
    FanControl reference = delayed;

    assert(FAN_CONTROL_step(&delayed, 66.0f, 60.0f, 500.0f) ==
           FAN_CONTROL_step(&reference, 66.0f, 60.0f, 4.0f));
    assert(delayed.filtered_temp == reference.filtered_temp);
}

static void test_step_when_input_is_invalid_returns_previous_pwm(void)
{
    FanControl control;
    FAN_CONTROL_reset(&control, 65.0f, 60.0f, 45.0f);
    FanControl saved = control;

    assert(FAN_CONTROL_step(&control, NAN, 60.0f, 2.0f) == saved.pwm);
    assert(FAN_CONTROL_step(&control, 65.0f, INFINITY, 2.0f) == saved.pwm);
    assert(FAN_CONTROL_step(&control, 65.0f, 60.0f, -2.0f) == saved.pwm);
    assert(FAN_CONTROL_step(&control, 65.0f, 60.0f, INFINITY) == saved.pwm);
    assert(control.filtered_temp == saved.filtered_temp);
    assert(control.integral == saved.integral);
}

static void test_step_when_thermal_load_increases_returns_to_target_band(void)
{
    const float target = 65.0f;
    const float sample_seconds = 2.0f;
    float chip_temp = target;
    FanControl control;
    FAN_CONTROL_reset(&control, chip_temp, target, 75.0f);

    for (int step = 0; step < 300; ++step) {
        // First-order thermal response to a sustained 4 C rise in heat load.
        const float pwm = FAN_CONTROL_step(&control, chip_temp, target, sample_seconds);
        const float steady_temp = 87.5f + 4.0f - 0.3f * pwm;
        chip_temp += (1.0f - expf(-sample_seconds / 65.0f)) * (steady_temp - chip_temp);
    }

    assert(fabsf(chip_temp - target) <= 1.0f);
    assert(control.pwm > 85.0f && control.pwm < 100.0f);
}

int main(void)
{
    test_reset_when_seed_is_from_previous_mode_returns_bounded_pwm();
    test_step_when_temperature_stays_in_deadband_returns_seed_pwm();
    test_step_when_hot_at_pwm_limit_returns_full_pwm_and_can_unwind();
    test_step_when_cold_at_pwm_limit_returns_minimum_pwm_and_can_unwind();
    test_step_when_elapsed_time_is_large_returns_four_second_update();
    test_step_when_input_is_invalid_returns_previous_pwm();
    test_step_when_thermal_load_increases_returns_to_target_band();
    puts("Fan control: 7 passed, 0 failed");
    return 0;
}
