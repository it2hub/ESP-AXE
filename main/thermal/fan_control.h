#ifndef FAN_CONTROL_H
#define FAN_CONTROL_H

#define FAN_CONTROL_MIN_PWM 10.0f
#define FAN_CONTROL_MAX_PWM 100.0f

typedef struct {
    float filtered_temp;
    float integral;
    float pwm;
} FanControl;

// Seed the controller with the last applied duty, in percent.
void FAN_CONTROL_reset(FanControl *state, float chip_temp, float target_temp, float seed_pwm);

// Update from a fresh sample. An invalid sample leaves the previous state intact.
float FAN_CONTROL_step(FanControl *state, float chip_temp, float target_temp, float elapsed_seconds);

#endif
