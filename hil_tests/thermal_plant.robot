*** Settings ***
# Closed-loop HIL: the DUT PI controller (App/thermal) regulates a simulated oven.
#
#   DUT PC6 (TIM3_CH1, heater PWM 1 kHz) ---> HIL PC6 (TIM8_CH1, PWM input)
#   HIL PA5 (DAC2, sensor voltage)       ---> DUT PA3 (ADC1_IN3)
#   GND ---------------------------------- GND
#
# The oven model runs on the PC (plant_lib, models/oven.yaml: first order, tau 10 s, gain 150 degC
# at 100 % duty, dead time 0.5 s). Every 50 ms one 'plant_io' exchange with the HIL writes the
# sensor voltage (500 mV + 25 mV/degC) and measures the heater duty.
# Every test leaves a CSV, an SVG plot and a line in plant/metrics.jsonl in the Robot output folder.
# HIL_ROOT is injected by the CI runner.
Resource          ${HIL_ROOT}/HIL_robot/resources/HIL_keywords.robot
Resource          ${HIL_ROOT}/HIL_robot/user_resources/DUT_keywords.robot

Suite Setup       Run Keywords    Connect To HIL    AND    HIL Power DUT On
...               AND    Wait Until Keyword Succeeds    30s    2s    Connect To DUT
Suite Teardown    Run Keywords    Run Keyword And Ignore Error    DUT Stop Temperature Control
...               AND    Run Keyword And Ignore Error    HIL Set DAC Millivolts    0
...               AND    Disconnect from DUT    AND    Disconnect from HIL
Test Teardown     Stop Heater And Plant

*** Variables ***
${SENSOR_MV_TOL}      25        # HIL DAC + DUT ADC error, about 1 degC
${SETPOINT}           60
${KP}                 0.03
${KI}                 0.003
${OVEN_MODEL}         ${CURDIR}/models/oven.yaml

*** Test Cases ***
Sensor Chain Is Calibrated
    [Documentation]    HIL DAC2 -> DUT ADC: the reading must match within ${SENSOR_MV_TOL} mV
    ...                over the sensor range, otherwise every temperature below is offset.
    FOR    ${mv}    IN    300    800    1500    2500    3100
        HIL Set DAC Millivolts    ${mv}
        Sleep    20ms
        ${read}=    DUT Read ADC Millivolts
        Log    DAC ${mv} mV -> ADC ${read} mV
        Should Be True    abs(${read} - ${mv}) <= ${SENSOR_MV_TOL}
        ...    DUT ADC reads ${read} mV for ${mv} mV
    END

HIL Measures DUT Heater PWM
    [Documentation]    The DUT PWM on PC6 measured by the HIL TIM8 input capture.
    DUT Set PWM freq    1000
    DUT Start PWM    1
    FOR    ${duty}    IN    30    70
        DUT Set duty cycle    1    ${duty}
        Sleep    50ms
        HIL PWM Should Be    ${duty}    freq=1000
    END
    DUT Set duty cycle    1    0
    Sleep    50ms
    ${pwm}=    HIL PWM Should Be    0
    Should Be True    ${pwm}[constant]
    DUT Set duty cycle    1    100
    Sleep    50ms
    ${pwm}=    HIL PWM Should Be    100
    Should Be True    ${pwm}[constant]
    [Teardown]    Run Keywords    DUT Set duty cycle    1    0    AND    DUT Stop PWM    1

Open Loop Response Matches Model
    [Documentation]    30 % heater for 8 s: the measured duty drives the model, the temperature must
    ...                follow the analytic first-order response, and the DUT must read the same
    ...                sensor voltage the plant sends.
    DUT Set PWM freq    1000
    DUT Start PWM    1
    DUT Set duty cycle    1    30
    Start Plant    ${OVEN_MODEL}    t0=25
    Sleep    8s
    Plant Duty Should Be    30    tolerance=0.3
    Plant Should Follow Open Loop Response    tolerance=0.5
    ${plant_mv}=    Get Plant Sensor Millivolts
    ${dut_mv}=    DUT Read ADC Millivolts
    Should Be True    abs(${dut_mv} - ${plant_mv}) <= ${SENSOR_MV_TOL}
    ...    DUT reads ${dut_mv} mV, plant sends ${plant_mv} mV
    Plant Loop Should Be Real Time
    [Teardown]    Run Keywords    DUT Set duty cycle    1    0    AND    Stop Heater And Plant

Closed Loop Step Response Meets Spec
    [Documentation]    25 -> ${SETPOINT} degC step. Spec: overshoot < 5 %, settling (+-1.5 degC) < 30 s,
    ...                steady-state error < 1 degC. The DUT status must agree with the plant.
    DUT Set Temperature PI    ${KP}    ${KI}
    Start Plant    ${OVEN_MODEL}    t0=25
    Mark Plant Step    ${SETPOINT}
    DUT Start Temperature Control    ${SETPOINT}
    Plant Temperature Should Settle    ${SETPOINT}    tolerance=1.5    timeout=45s    hold=4s
    Get Plant Step Metrics    tolerance=1.5
    Plant Metric Should Be Below    overshoot_pct    5
    Plant Metric Should Be Below    settling_time_s    30
    Plant Metric Should Be Below    abs_steady_state_error_c    1.0
    ${status}=    DUT Temperature State Should Be    RUN
    ${plant_t}=    Get Plant Temperature
    Should Be True    abs(${status}[temp] - ${plant_t}) <= 1.5
    ...    DUT sees ${status}[temp] degC, plant is at ${plant_t} degC
    Plant Loop Should Be Real Time

Sensor Open Circuit Turns Heater Off
    [Documentation]    At setpoint, the sensor wire opens (0 mV). The DUT must cut the heater within
    ...                2 s and latch FAULT: the heater stays off when the sensor comes back.
    DUT Set Temperature PI    ${KP}    ${KI}
    Start Plant    ${OVEN_MODEL}    t0=25
    DUT Start Temperature Control    ${SETPOINT}
    Plant Temperature Should Settle    ${SETPOINT}    tolerance=1.5    timeout=45s    hold=2s
    Set Plant Fault    sensor_open
    Plant Duty Should Become Below    0.5    within=2s
    DUT Temperature State Should Be    FAULT
    Set Plant Fault    none
    Sleep    1s
    DUT Temperature State Should Be    FAULT
    Plant Duty Should Be    0    tolerance=0.1    average_over=0.5s

Aggressive Gains Are Detected As Overshoot
    [Documentation]    Negative test: with 5x the gains the overshoot check must fail. This proves
    ...                the closed-loop test can tell a bad controller from a good one.
    DUT Set Temperature PI    0.16    0.016
    Start Plant    ${OVEN_MODEL}    t0=25
    Mark Plant Step    ${SETPOINT}
    DUT Start Temperature Control    ${SETPOINT}
    Sleep    12s
    Get Plant Step Metrics    tolerance=1.5
    Plant Metric Should Be Above    overshoot_pct    5
    [Teardown]    Run Keywords    Run Keyword And Ignore Error    DUT Set Temperature PI    ${KP}    ${KI}
    ...           AND    Stop Heater And Plant

*** Keywords ***
Stop Heater And Plant
    Run Keyword And Ignore Error    DUT Stop Temperature Control
    Stop Plant
