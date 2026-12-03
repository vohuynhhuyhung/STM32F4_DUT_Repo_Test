/*
 * thermal_ctrl.h
 *
 * Heater temperature controller (PI) tested in closed loop on the HIL bench: the PC simulates
 * the oven, the HIL board writes its temperature sensor voltage and measures the heater PWM.
 *
 *   sensor : ADC1 IN3 (PA3), analog sensor 500 mV at 0 degC + 25 mV/degC  <- HIL DAC2 (PA5)
 *   heater : TIM3_CH1 (PC6), PWM 1 kHz, duty 0..100 %                -> HIL TIM8_CH1 (PC6)
 */

#ifndef THERMAL_THERMAL_CTRL_H_
#define THERMAL_THERMAL_CTRL_H_

#include <stdint.h>

typedef enum {
	THERMAL_OFF = 0,   // heater off, not regulating
	THERMAL_RUN,       // PI regulating to the setpoint
	THERMAL_FAULT,     // sensor out of range: heater forced off until the next temp_start
} thermal_state_t;

typedef struct {
	thermal_state_t state;
	float temp_c;       // last measured temperature
	float setpoint_c;
	float duty;         // heater duty 0..1
	uint16_t sensor_mv; // last ADC reading
	float kp;           // duty per degC
	float ki;           // duty per (degC * s)
} thermal_status_t;

int  thermal_start(float setpoint_c);    // 0 = OK
void thermal_stop(void);
void thermal_set_gains(float kp, float ki);
void thermal_get_status(thermal_status_t *out);

/* CLI commands (table in CMDLine/command.c) */
int Cmd_Temp_Start(int argc, char *argv[]);
int Cmd_Temp_Stop(int argc, char *argv[]);
int Cmd_Temp_Status(int argc, char *argv[]);
int Cmd_Temp_PI(int argc, char *argv[]);

#endif /* THERMAL_THERMAL_CTRL_H_ */
