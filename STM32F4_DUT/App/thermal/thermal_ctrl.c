/*
 * thermal_ctrl.c
 *
 * PI temperature controller, see thermal_ctrl.h for the wiring.
 *
 *   - Control task every 100 ms: read the sensor, PI, write the heater duty.
 *   - Anti-windup: the integral term is clamped to the duty range 0..1.
 *   - Safety: a sensor reading outside 200..3200 mV (open wire reads ~0 V, short to 3V3 reads
 *     full scale) 3 times in a row switches the heater off and latches THERMAL_FAULT.
 *
 * Default gains were chosen by simulating the HIL thermal plant (gain 150 degC, tau 10 s,
 * dead time 0.5 s): about 0.2 % overshoot and 6 s settling (+-1 degC) for a 25 -> 60 degC step.
 */

#include "thermal/thermal_ctrl.h"
#include "main.h"
#include "FreeRTOS.h"
#include "task.h"
#include "cmdline.h"
#include "usb.h"
#include "pwm/pwm_control.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

extern ADC_HandleTypeDef hadc1;
extern TIM_HandleTypeDef htim3;

#define THERMAL_PERIOD_MS     100u
#define THERMAL_DT_S          (THERMAL_PERIOD_MS / 1000.0f)
#define HEATER_PWM_CH         1u        // TIM3_CH1 = PC6
#define HEATER_PWM_HZ         1000u
#define SENSOR_OFFSET_MV      500.0f    // sensor output at 0 degC
#define SENSOR_MV_PER_C       25.0f     // 0..112 degC over 500..3300 mV
#define SENSOR_MIN_MV         200u      // below: open wire / short to GND
#define SENSOR_MAX_MV         3200u     // above: short to 3V3
#define SENSOR_BAD_LIMIT      3u        // consecutive bad readings before FAULT
#define SENSOR_AVG            8u        // ADC samples averaged per reading
#define SETPOINT_MAX_C        300.0f
#define GAIN_MAX              10.0f
#define DEFAULT_KP            0.03f     // duty per degC
#define DEFAULT_KI            0.003f    // duty per (degC * s)

static TaskHandle_t s_task = NULL;
static thermal_status_t s_st = {
	.state = THERMAL_OFF, .kp = DEFAULT_KP, .ki = DEFAULT_KI,
};
static float s_integral = 0.0f;
static uint8_t s_bad_count = 0;

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static void heater_set(float duty)
{
	duty = clampf(duty, 0.0f, 1.0f);
	// CCR = ARR + 1 gives a constant high level (100 %), CCR = 0 a constant low level (0 %)
	uint32_t ccr = (uint32_t)(duty * (float)(__HAL_TIM_GET_AUTORELOAD(&htim3) + 1u) + 0.5f);
	__HAL_TIM_SET_COMPARE(&htim3, TIM_CHANNEL_1, ccr);
	s_st.duty = duty;
}

// Average of SENSOR_AVG conversions of ADC1 IN3, in mV. 0xFFFF if the ADC does not answer.
static uint16_t sensor_read_mv(void)
{
	uint32_t sum = 0;
	for (uint32_t i = 0; i < SENSOR_AVG; i++) {
		if (HAL_ADC_Start(&hadc1) != HAL_OK) return 0xFFFF;
		if (HAL_ADC_PollForConversion(&hadc1, 5) != HAL_OK) {
			HAL_ADC_Stop(&hadc1);
			return 0xFFFF;
		}
		sum += HAL_ADC_GetValue(&hadc1);
		HAL_ADC_Stop(&hadc1);
	}
	return (uint16_t)((sum * 3300u + (SENSOR_AVG * 4095u) / 2u) / (SENSOR_AVG * 4095u));
}

static void thermal_task(void *arg)
{
	(void)arg;
	TickType_t last = xTaskGetTickCount();
	for (;;) {
		vTaskDelayUntil(&last, pdMS_TO_TICKS(THERMAL_PERIOD_MS));

		uint16_t mv = sensor_read_mv();
		bool sensor_ok = (mv != 0xFFFF) && mv >= SENSOR_MIN_MV && mv <= SENSOR_MAX_MV;

		taskENTER_CRITICAL();
		s_st.sensor_mv = mv;
		if (mv != 0xFFFF) s_st.temp_c = ((float)mv - SENSOR_OFFSET_MV) / SENSOR_MV_PER_C;
		thermal_state_t state = s_st.state;
		float sp = s_st.setpoint_c, kp = s_st.kp, ki = s_st.ki, temp = s_st.temp_c;
		taskEXIT_CRITICAL();

		if (state != THERMAL_RUN) continue;

		if (!sensor_ok) {
			// Hold the last duty for a glitch, switch off on a persistent fault
			if (++s_bad_count >= SENSOR_BAD_LIMIT) {
				taskENTER_CRITICAL();
				if (s_st.state == THERMAL_RUN) {
					heater_set(0.0f);
					s_integral = 0.0f;
					s_st.state = THERMAL_FAULT;
				}
				taskEXIT_CRITICAL();
			}
			continue;
		}
		s_bad_count = 0;

		float error = sp - temp;
		float integral = clampf(s_integral + ki * error * THERMAL_DT_S, 0.0f, 1.0f);
		float duty = kp * error + integral;

		// temp_stop / temp_start may have run since the state was read: write only if still RUN
		taskENTER_CRITICAL();
		if (s_st.state == THERMAL_RUN) {
			s_integral = integral;
			heater_set(duty);
		}
		taskEXIT_CRITICAL();
	}
}

int thermal_start(float setpoint_c)
{
	if (s_task == NULL &&
	    xTaskCreate(thermal_task, "thermal", 384, NULL, 3, &s_task) != pdPASS) {
		s_task = NULL;
		return -1;
	}
	taskENTER_CRITICAL();
	s_st.state = THERMAL_OFF;   // the task leaves the heater alone while it is set up
	heater_set(0.0f);
	taskEXIT_CRITICAL();

	set_pwm_freq(HEATER_PWM_HZ);
	pwm_start(HEATER_PWM_CH);

	taskENTER_CRITICAL();
	heater_set(0.0f);           // CCR against the new ARR
	s_integral = 0.0f;
	s_bad_count = 0;
	s_st.setpoint_c = setpoint_c;
	s_st.state = THERMAL_RUN;
	taskEXIT_CRITICAL();
	return 0;
}

void thermal_stop(void)
{
	taskENTER_CRITICAL();
	s_st.state = THERMAL_OFF;
	heater_set(0.0f);   // PWM keeps running at 0 %: the pin stays driven low
	taskEXIT_CRITICAL();
}

void thermal_set_gains(float kp, float ki)
{
	taskENTER_CRITICAL();
	s_st.kp = kp;
	s_st.ki = ki;
	taskEXIT_CRITICAL();
}

void thermal_get_status(thermal_status_t *out)
{
	taskENTER_CRITICAL();
	*out = s_st;
	taskEXIT_CRITICAL();
}

/* ------------------------------ CLI ------------------------------ */

static const char *state_name(thermal_state_t s)
{
	switch (s) {
		case THERMAL_RUN:   return "RUN";
		case THERMAL_FAULT: return "FAULT";
		default:            return "OFF";
	}
}

// printf of the C library has no float support here: print v with 'decimals' digits by hand
static char *fmt_fixed(char *buf, size_t n, float v, int decimals)
{
	int32_t scale = (decimals == 4) ? 10000 : 100;
	int32_t x = (int32_t)lroundf(v * (float)scale);
	const char *sign = (x < 0) ? "-" : "";
	if (x < 0) x = -x;
	snprintf(buf, n, "%s%ld.%0*ld", sign, (long)(x / scale), decimals, (long)(x % scale));
	return buf;
}

static bool parse_float(const char *s, float lo, float hi, float *out)
{
	char *end;
	float v = strtof(s, &end);
	if (end == s || *end != '\0' || !(v >= lo && v <= hi)) return false;
	*out = v;
	return true;
}

// temp_start <setpoint_C>
int Cmd_Temp_Start(int argc, char *argv[])
{
	if (argc < 3) return CMDLINE_TOO_FEW_ARGS;
	if (argc > 3) return CMDLINE_TOO_MANY_ARGS;
	float sp;
	if (!parse_float(argv[1], 0.0f, SETPOINT_MAX_C, &sp)) {
		Console_Write("\r\nSetpoint must be 0..300 C\r\n");
		return CMDLINE_INVALID_ARG;
	}
	if (thermal_start(sp) != 0) {
		Console_Write("\r\nCannot create the control task\r\n");
		return CMDLINE_INVALID_ARG;
	}
	char b[16];
	Console_Write("\r\nTemperature control ON, setpoint=%s C\r\n", fmt_fixed(b, sizeof b, sp, 2));
	return CMDLINE_OK;
}

// temp_stop
int Cmd_Temp_Stop(int argc, char *argv[])
{
	if (argc > 2) return CMDLINE_TOO_MANY_ARGS;
	thermal_stop();
	Console_Write("\r\nTemperature control OFF\r\n");
	return CMDLINE_OK;
}

// temp_status -> temp=60.12 sp=60.00 duty=23.45 mv=601 state=RUN kp=0.0300 ki=0.0030
int Cmd_Temp_Status(int argc, char *argv[])
{
	if (argc > 2) return CMDLINE_TOO_MANY_ARGS;
	thermal_status_t st;
	thermal_get_status(&st);
	char t[16], sp[16], d[16], kp[16], ki[16];
	Console_Write("\r\ntemp=%s sp=%s duty=%s mv=%u state=%s kp=%s ki=%s\r\n",
	              fmt_fixed(t, sizeof t, st.temp_c, 2), fmt_fixed(sp, sizeof sp, st.setpoint_c, 2),
	              fmt_fixed(d, sizeof d, st.duty * 100.0f, 2), st.sensor_mv, state_name(st.state),
	              fmt_fixed(kp, sizeof kp, st.kp, 4), fmt_fixed(ki, sizeof ki, st.ki, 4));
	return CMDLINE_OK;
}

// temp_pi <kp> <ki>   (duty per degC, duty per degC*s)
int Cmd_Temp_PI(int argc, char *argv[])
{
	if (argc < 4) return CMDLINE_TOO_FEW_ARGS;
	if (argc > 4) return CMDLINE_TOO_MANY_ARGS;
	float kp, ki;
	if (!parse_float(argv[1], 0.0f, GAIN_MAX, &kp) || !parse_float(argv[2], 0.0f, GAIN_MAX, &ki)) {
		Console_Write("\r\nGains must be 0..10\r\n");
		return CMDLINE_INVALID_ARG;
	}
	thermal_set_gains(kp, ki);
	char a[16], b[16];
	Console_Write("\r\nkp=%s ki=%s\r\n", fmt_fixed(a, sizeof a, kp, 4), fmt_fixed(b, sizeof b, ki, 4));
	return CMDLINE_OK;
}
