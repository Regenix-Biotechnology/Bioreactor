// Heating test HEAT_TEST (7 steps): description of the steps and commands in heat_test.h.
#include "heat_test.h"
#include "main.h"
#include "test_conditions.h" // getConfiguredCulturePumpSpeeds(), isConditionTestActive()
#include "water_temperature.h"
#include <math.h>

// mode, setpoint (°C, NAN = keep the previous one), circulation (ml/min), end, duration (min, FIXED_DURATION)
static const HeatTestStep HEAT_TEST_STEPS[HEAT_TEST_STEP_COUNT] = {
    {eHeatTestMode::RUN, 30.0f, 50.0f, eHeatTestEnd::HOLD_AT_SETPOINT, 0},      // 1
    {eHeatTestMode::RETURN, NAN, 0.0f, eHeatTestEnd::FIXED_DURATION, 15},       // 2
    {eHeatTestMode::PREPARE, 37.0f, 50.0f, eHeatTestEnd::HOLD_AT_SETPOINT, 0},  // 3
    {eHeatTestMode::RUN, 30.0f, 100.0f, eHeatTestEnd::HOLD_AT_SETPOINT, 0},     // 4
    {eHeatTestMode::RETURN, NAN, 0.0f, eHeatTestEnd::FIXED_DURATION, 15},       // 5
    {eHeatTestMode::PREPARE, 37.0f, 100.0f, eHeatTestEnd::HOLD_AT_SETPOINT, 0}, // 6
    {eHeatTestMode::RUN, 37.0f, 100.0f, eHeatTestEnd::NONE, 0},                 // 7 (last, no end)
};

// Former CELL_RETURN outputs: liquid back to the media reservoir
static constexpr float RETURN_CIRCULATION_SPEED = -80.0f;
static constexpr float RETURN_CULTURE_PUMP_SPEED = -30.0f;

static bool heatTestActive = false;
static uint8_t stepIndex = 0; // 0..6
static unsigned long stepStartMs = 0;
static unsigned long inBandSinceMs = 0; // 0: not within the band
static float stepSetpointC = 37.0f;     // setpoint in use during the step

// ---------------------------------------------------------------------------- helpers

/** @brief Name of the outputs mode, for the event fields. */
static const char *modeName(eHeatTestMode mode)
{
    switch (mode)
    {
    case eHeatTestMode::RUN:
        return "RUN";
    case eHeatTestMode::RETURN:
        return "RETURN";
    default:
        return "PREPARE";
    }
}

/** @brief Name of the end condition, for the event fields. */
static const char *endName(eHeatTestEnd end)
{
    switch (end)
    {
    case eHeatTestEnd::HOLD_AT_SETPOINT:
        return "HOLD_AT_SETPOINT";
    case eHeatTestEnd::FIXED_DURATION:
        return "FIXED_DURATION";
    default:
        return "NONE";
    }
}

/** @brief ";STEP=..;TOTAL=7;MODE=..;SP_C=..;END=..[;CIRCULATION=..][;HOLD_S=..;BAND_C=..|;DURATION_S=..]" */
static String stepFields(uint8_t index)
{
    const HeatTestStep &s = HEAT_TEST_STEPS[index];
    String fields = ";STEP=" + String(index + 1) +
                    ";TOTAL=" + String(HEAT_TEST_STEP_COUNT) +
                    ";MODE=" + String(modeName(s.mode)) +
                    ";SP_C=" + String(stepSetpointC, 1) +
                    ";END=" + String(endName(s.end));
    if (s.mode != eHeatTestMode::RETURN)
        fields += ";CIRCULATION=" + String(s.circulationPumpSpeed, 1);
    if (s.end == eHeatTestEnd::HOLD_AT_SETPOINT)
        fields += ";HOLD_S=" + String(HEAT_TEST_HOLD_MIN * 60UL) + ";BAND_C=" + String(HEAT_TEST_BAND_C, 1);
    else if (s.end == eHeatTestEnd::FIXED_DURATION)
        fields += ";DURATION_S=" + String(s.durationMin * 60UL);
    return fields;
}

/** @brief Save active / step / setpoint in flash, to resume the test after a reboot. */
static void saveProgress()
{
    bioreactorParameter.putBool("htActive", heatTestActive);
    bioreactorParameter.putUChar("htStep", stepIndex);
    bioreactorParameter.putFloat("htSp", stepSetpointC);
}

/** @brief Start a step: setpoint of the step (or the previous one if NAN), saved, EVENT:HEAT_TEST:STEP_START. */
static void startStep(uint8_t index, unsigned long now)
{
    stepIndex = index;
    stepStartMs = now;
    inBandSinceMs = 0;
    const HeatTestStep &s = HEAT_TEST_STEPS[index];
    if (!isnan(s.setpointC))
        stepSetpointC = s.setpointC;
    temperatureController.setReferenceTemperature(stepSetpointC);
    saveProgress();
    Serial.println("EVENT:HEAT_TEST:STEP_START" + stepFields(index));
}

/** @brief EVENT:HEAT_TEST:STEP_END, then next step (the last step never ends by itself). */
static void endStep(unsigned long now)
{
    Serial.println("EVENT:HEAT_TEST:STEP_END" + stepFields(stepIndex) +
                   ";ELAPSED_S=" + String((now - stepStartMs) / 1000UL));
    if (stepIndex + 1 < HEAT_TEST_STEP_COUNT)
        startStep(stepIndex + 1, now);
}

/**
 * @brief Outputs of the step mode, applied at every loop instead of the TEST outputs:
 * RUN = culture outputs, RETURN = liquid back to the media reservoir, PREPARE = circulation only.
 * Heater always regulated, no gas.
 */
static void applyOutputs()
{
    const HeatTestStep &s = HEAT_TEST_STEPS[stepIndex];
    switch (s.mode)
    {
    case eHeatTestMode::RUN:
    {
        float culturePump1Speed = 10.0f; // channel (same default as RUN)
        float culturePump2Speed = 20.0f; // bain (same default as RUN)
        getConfiguredCulturePumpSpeeds(culturePump1Speed, culturePump2Speed);
        setFansState(ON, ON, ON, ON, ON, ON, ON);
        setPumpsSpeed(OFF, s.circulationPumpSpeed, culturePump1Speed, culturePump2Speed);
        setValvesState(CLOSE, OPEN, CLOSE);
        break;
    }
    case eHeatTestMode::RETURN:
        setFansState(OFF, ON, ON, ON, ON, ON, ON);
        setPumpsSpeed(OFF, RETURN_CIRCULATION_SPEED, RETURN_CULTURE_PUMP_SPEED, RETURN_CULTURE_PUMP_SPEED);
        setValvesState(CLOSE, OPEN, OPEN);
        break;
    default: // PREPARE
        setFansState(ON, ON, ON, ON, ON, ON, ON);
        setPumpsSpeed(OFF, s.circulationPumpSpeed, OFF, OFF);
        setValvesState(CLOSE, CLOSE, CLOSE);
        break;
    }
    // No gas during the heating test
    setPressureChamberState(OFF);
    setPressureChamberValvesState(OFF, OFF, OFF, OFF);
    setHeatersState(ON);
}

// ---------------------------------------------------------------------------- API

eHeatTestStartResult startHeatTest(uint8_t firstStep)
{
    if (heatTestActive)
        return HEAT_TEST_START_ALREADY_RUNNING;
    if (bioreactorState != eBioreactorState::TEST)
        return HEAT_TEST_START_WRONG_STATE;
    if (isConditionTestActive() || isPressureChamberFlowTestMode())
        return HEAT_TEST_START_OTHER_TEST;
    if (firstStep < 1 || firstStep > HEAT_TEST_STEP_COUNT)
        return HEAT_TEST_START_INVALID_STEP;

    // A RETURN step started directly keeps the setpoint of the step before it
    stepSetpointC = temperatureController.getReferenceTemperature();
    for (int8_t i = firstStep - 1; i >= 0; i--)
    {
        if (!isnan(HEAT_TEST_STEPS[i].setpointC))
        {
            stepSetpointC = HEAT_TEST_STEPS[i].setpointC;
            break;
        }
    }

    heatTestActive = true;
    Serial.println("EVENT:HEAT_TEST:START;FIRST_STEP=" + String(firstStep) +
                   ";TOTAL=" + String(HEAT_TEST_STEP_COUNT));
    startStep(firstStep - 1, millis());
    return HEAT_TEST_START_OK;
}

bool stopHeatTest(const char *reason)
{
    if (!heatTestActive)
        return false;
    const unsigned long now = millis();
    heatTestActive = false;
    saveProgress();
    applyCultureTemperatureForCurrentState(); // setpoint used outside the test
    Serial.println("EVENT:HEAT_TEST:STOPPED" + stepFields(stepIndex) +
                   ";ELAPSED_S=" + String((now - stepStartMs) / 1000UL) +
                   ";REASON=" + String(reason));
    return true;
}

bool advanceHeatTest()
{
    if (!heatTestActive)
        return false;
    if (stepIndex + 1 >= HEAT_TEST_STEP_COUNT)
        return false; // last step: no next step
    endStep(millis());
    return true;
}

bool isHeatTestActive()
{
    return heatTestActive;
}

uint8_t getHeatTestStep()
{
    return heatTestActive ? stepIndex + 1 : 0;
}

/**
 * @brief Called by main.cpp in TEST while the test runs: outputs, then end of step (fixed duration,
 * or HEAT_TEST_HOLD_MIN minutes within ± HEAT_TEST_BAND_C of the setpoint), with AT_SETPOINT /
 * LEFT_SETPOINT events.
 */
void updateHeatTest()
{
    if (!heatTestActive)
        return;

    applyOutputs();

    const unsigned long now = millis();
    const HeatTestStep &s = HEAT_TEST_STEPS[stepIndex];

    if (s.end == eHeatTestEnd::FIXED_DURATION)
    {
        if (now - stepStartMs >= s.durationMin * MINUTE)
            endStep(now);
        return;
    }

    // Time within the band (also tracked on the last step, for information)
    if (!isWaterTemperatureValid())
        return; // invalid reading: the counter is neither advanced nor reset
    const float waterTemperature = getWaterTemperature();
    const bool inBand = fabsf(waterTemperature - stepSetpointC) <= HEAT_TEST_BAND_C;
    if (inBand && inBandSinceMs == 0)
    {
        inBandSinceMs = (now == 0) ? 1 : now;
        Serial.println("EVENT:HEAT_TEST:AT_SETPOINT" + stepFields(stepIndex) +
                       ";WATER_T_C=" + String(waterTemperature, 2) +
                       ";ELAPSED_S=" + String((now - stepStartMs) / 1000UL));
    }
    else if (!inBand && inBandSinceMs != 0)
    {
        Serial.println("EVENT:HEAT_TEST:LEFT_SETPOINT" + stepFields(stepIndex) +
                       ";WATER_T_C=" + String(waterTemperature, 2) +
                       ";IN_BAND_S=" + String((now - inBandSinceMs) / 1000UL));
        inBandSinceMs = 0;
    }

    if (s.end == eHeatTestEnd::HOLD_AT_SETPOINT && inBandSinceMs != 0 &&
        now - inBandSinceMs >= HEAT_TEST_HOLD_MIN * MINUTE)
        endStep(now);
}

/** @brief After a reboot in TEST: restart the saved step from its beginning (EVENT:HEAT_TEST:RESUMED). */
void restoreHeatTestAfterBoot()
{
    if (!bioreactorParameter.getBool("htActive", false))
        return;
    const uint8_t step = bioreactorParameter.getUChar("htStep", 0xFF);
    if (step >= HEAT_TEST_STEP_COUNT || bioreactorState != eBioreactorState::TEST)
    {
        bioreactorParameter.putBool("htActive", false);
        Serial.println("EVENT:HEAT_TEST:RESUME_ABORTED;STEP=" + String(step + 1));
        return;
    }
    heatTestActive = true;
    stepSetpointC = bioreactorParameter.getFloat("htSp", 37.0f);
    Serial.println("EVENT:HEAT_TEST:RESUMED;STEP=" + String(step + 1));
    startStep(step, millis()); // the step restarts from its beginning
}

String getHeatTestStatusFields()
{
    if (!heatTestActive)
        return "HEAT_TEST=IDLE";
    const unsigned long now = millis();
    String fields = "HEAT_TEST=RUNNING" + stepFields(stepIndex) +
                    ";ELAPSED_S=" + String((now - stepStartMs) / 1000UL) +
                    ";IN_BAND_S=" + String(inBandSinceMs == 0 ? 0UL : (now - inBandSinceMs) / 1000UL);
    if (isWaterTemperatureValid())
        fields += ";WATER_T_C=" + String(getWaterTemperature(), 2);
    return fields;
}