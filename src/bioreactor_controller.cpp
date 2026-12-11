/**
 * @file bioreactor_controller.cpp
 * @brief Core of the firmware: global objects, outputs, sensors, telemetry and saved settings.
 *
 * Sections of this file:
 *   - global objects (sensors, pump drivers, regulators) and variables;
 *   - RUN pump speeds (RUN_PUMPS=) and culture setpoints (CULTURE=);
 *   - gas flow calibration of the pressure chamber (FLOW_TEST, anonymous namespace);
 *   - state changes (setBioreactorState) and cleaning sequence (cleaning_sequence.h for the rules);
 *   - saved settings (beginBioreactorPreferences, NVS namespace "bioreactor");
 *   - outputs: fans, process valves, chamber valves, pumps, heater (with safety limits);
 *   - sensor validity (same rules as the ENV / SENSORS lines, used by the alarms and the LEDs);
 *   - regulators update (temperature, pressure chamber), telemetry (ENV / SENSORS), LEDs,
 *     enclosure CO2.
 */

#include "bioreactor_controller.h"
#include "test_conditions.h"
#include "heat_test.h"
#include "ph_co2_regulation.h"
#include "water_temperature.h"
#include "alarm_monitor.h"
#include <math.h>

bool advancePressureChamberFlowTest(); // used by the FLOW_TEST AUTO mode (defined below)

// Objects declaration
SHT40 sht40(&Wire);
GMP251 co2Sensor(RS485_RX_PIN, RS485_TX_PIN, RS485_DE_PIN, Serial1);
O2Sensor o2Sensor;
DriveTmc5041 driveStepper1(&SPI, SPI_CS_DRV_1_PIN);
DriveTmc5041 driveStepper3(&SPI, SPI_CS_DRV_3_PIN);
// Calibration propre à chaque pompe (voir stepper_motor.h)
StepperMotor approvPump(&driveStepper3, MOTOR_2, StepperMotor::APPROV_RPM_PER_ML_MIN);
StepperMotor cultureChamberPump2(&driveStepper1, MOTOR_2, StepperMotor::CULTURE_2_RPM_PER_ML_MIN);
StepperMotor circulationPump(&driveStepper3, MOTOR_1, StepperMotor::CIRCULATION_RPM_PER_ML_MIN);
StepperMotor cultureChamberPump1(&driveStepper1, MOTOR_1, StepperMotor::CULTURE_1_RPM_PER_ML_MIN);
SSR_Relay heater(HEATER_PIN);
CO2Controller co2Controller;
IOExpander ioExpander(&Wire);
TemperatureController temperatureController;
PressureChamberController pressureChamber;
VisiFermRS485 dissolvedOxygenSensor(RS485_2_RX_PIN, RS485_2_TX_PIN, Serial2);
AtlasPHSensor pHSensor(&Wire);
AtlasTempSensor tempSensor(&Wire);
LimitSwitch limitSwitch(LIMIT_SWITCH_PIN);
LedI2C ledI2C(&Wire);
Preferences bioreactorParameter;

// Global variables
// Real start-up state read from flash in beginBioreactorPreferences() (made safe by getSafeStartupState).
eBioreactorState bioreactorState = eBioreactorState::TEST;
eCleaningCycle cleaningCycle = eCleaningCycle::NONE;
unsigned long lastTemperatureControllerTime = 0;
unsigned long lastPressureChamberControllerTime = 0;
unsigned long lastPressureChamberControllerTimePrint = 0;
unsigned long lastPrintTime = 0;
unsigned long lastLEDUpdateTime = 0;
unsigned long lastCO2UpdateValueTime = millis() + 2200; // 2 secondes (le capteur mesure toutes les 2 secondes)
unsigned long lastCO2UpdateTime = millis() + 2200;      // 2 secondes (le capteur mesure toutes les 2 secondes)
static LedStatus lastLEDStatus;
float CO2_Value = 0.0f;                     // enclosure CO2 (%) read from the Arduino, -1 if the I2C read failed
static unsigned long lastValidAirCO2Ms = 0; // time of the last successful read of the enclosure CO2
static float airCO2BaseReference = 4.5f;    // enclosure CO2 setpoint (%) chosen by the user (AIR_CO2=), saved
static constexpr float AIR_CO2_DEFAULT_PCT = 4.5f;
unsigned long lastMotorSetSpeedTime = 0;
static float lastRequestedPumpSpeeds[4] = {NAN, NAN, NAN, NAN};
static eSHT40Status airTemperatureStatus = SHT40_STATUS_NOT_INITIALISED;
static unsigned long lastValidAirTemperatureTime = 0;
static const char *lastCleaningErrorCode = "NONE";
static float baseTemperatureReference = 37.0f;
static constexpr float WATER_T_TOLERANCE_DEFAULT_C = 0.5f; // tolerance shown by the front when no culture range applies

// Heater safety limits (used by setHeatersState)
// AIR_TEMP_MAX_C and WATER_OVERTEMP_MARGIN_C are in bioreactor_controller.h (shared with alarm_monitor)
static constexpr unsigned long SAFETY_PRINT_INTERVAL_MS = 60000UL;
static unsigned long lastAirLimitPrintMs = 0;
static unsigned long lastOvertempPrintMs = 0;

// Output failures are printed at most once per second and per channel
static constexpr unsigned long OUTPUT_ERROR_PRINT_INTERVAL_MS = 1000UL;
static unsigned long lastOutputErrorPrintMs[IOExpander::OUTPUT_COUNT] = {};

/**
 * @brief Report an output that could not be written (IO expander): ERR:IO:OUTPUT_FAILURE line
 * (at most once per second and per channel) and IO_OUTPUT_FAILURE warning of the alarm monitor.
 */
static void reportOutputFailure(const char *name, int channel)
{
    const unsigned long now = millis();
    if (channel >= 0 && channel < IOExpander::OUTPUT_COUNT)
    {
        unsigned long &last = lastOutputErrorPrintMs[channel];
        if (last != 0 && now - last < OUTPUT_ERROR_PRINT_INTERVAL_MS)
            return;
        last = (now == 0) ? 1 : now;
    }
    notifyOutputFailureForAlarms();
    Serial.print("ERR:IO:OUTPUT_FAILURE;OUTPUT=");
    Serial.print(name);
    Serial.print(";CHANNEL=");
    Serial.println(channel);
}
// Setpoints of the culture staged by CULTURE= (temperature range, pump speeds), saved ("cultureCfg")
static CultureSetpoints activeCultureSetpoints = {};
static bool cultureSetpointsAvailable = false;

// Vitesses des pompes appliquées en RUN (ml/min). Valeurs de secours tant que le front
// n'a rien envoyé : mêmes valeurs d'usine que le front (50 / 10 / 20).
struct RunPumpSpeeds
{
    float circulation;
    float culture1;
    float culture2;
};
static constexpr RunPumpSpeeds RUN_PUMP_SPEEDS_DEFAULT = {50.0f, 10.0f, 20.0f};
static RunPumpSpeeds runPumpSpeeds = RUN_PUMP_SPEEDS_DEFAULT;

/** @brief Pump speed accepted in RUN / culture: 0 to PUMP_MAX_SPEED mL/min. */
static bool isValidPumpSpeed(float speed)
{
    return isfinite(speed) && speed >= 0.0f && speed <= PUMP_MAX_SPEED;
}

static bool isValidRunPumpSpeeds(const RunPumpSpeeds &speeds)
{
    return isValidPumpSpeed(speeds.circulation) && isValidPumpSpeed(speeds.culture1) && isValidPumpSpeed(speeds.culture2);
}

/** @brief Check, save ("runPumps") and apply the RUN pump speeds. false if invalid or not saved. */
static bool storeRunPumpSpeeds(const RunPumpSpeeds &speeds)
{
    if (!isValidRunPumpSpeeds(speeds))
        return false;
    if (bioreactorParameter.putBytes("runPumps", &speeds, sizeof(speeds)) != sizeof(speeds))
        return false;
    runPumpSpeeds = speeds;
    return true;
}
uint8_t testState = 0;
unsigned long stateTimer;

// ---------------------------------------------------------------------------- gas flow calibration (FLOW_TEST)
// Measures how much one valve pulse raises the O2 (points) or CO2 (ppm) of the pressure chamber,
// to size the pulses of pressure_chamber_controller. For each gas: pulses of 175, 200 and 225 ms,
// 2 repetitions each. One trial:
//   BASELINE  15 samples (1 s): mean before the pulse and slope of the signal (drift);
//   PULSE     the valve is opened for the trial duration;
//   RESPONSE  sampling until the CO2 is stable again (slope within the baseline noise for 10 s,
//             max 180 s) or for 15 s for the O2 (fast sensor); peak - before, corrected by the drift.
// After the 6 trials, a least-squares fit through 0 gives the gain (FLOW_TEST;FIT;...).
// Changing gas requires a purge of the chamber confirmed by the operator (FLOW_TEST=PURGE_DONE).
namespace
{
    enum class FlowCalibrationPhase
    {
        BASELINE,
        PULSE,
        RESPONSE
    };

    constexpr unsigned long FLOW_CALIBRATION_SAMPLE_INTERVAL_MS = 1000UL;
    constexpr unsigned long FLOW_CALIBRATION_MAX_WAIT_MS = 180000UL;
    constexpr unsigned long FLOW_CALIBRATION_STABLE_DURATION_MS = 10000UL;
    constexpr unsigned long FLOW_O2_OBSERVATION_MS = 15000UL;
    constexpr size_t FLOW_CALIBRATION_WINDOW_SIZE = 15;
    constexpr size_t FLOW_CALIBRATION_REPETITIONS = 2;
    constexpr unsigned long FLOW_CALIBRATION_DURATIONS_MS[] = {175UL, 200UL, 225UL};

    bool flowCalibrationMode = false;
    bool flowCalibrationActive = false;
    bool flowCalibrationWaitingForNext = false;
    bool flowCalibrationHasRunGas = false;
    bool flowCalibrationPurgeConfirmed = false;
    bool flowCalibrationPulsePendingStart = false;
    bool flowCalibrationAuto = false;                                 // AUTO mode: no FLOW_TEST=NEXT needed between pulses
    unsigned long flowCalibrationWaitStartMs = 0;                     // start of the pause between two pulses (AUTO mode)
    constexpr unsigned long FLOW_CALIBRATION_AUTO_PAUSE_MS = 30000UL; // pause before the next baseline (AUTO)
    eValves flowCalibrationValve = O2;
    eValves flowCalibrationLastValve = O2;
    size_t flowCalibrationTrialIndex = 0;
    size_t flowCalibrationRepetition = 0;
    FlowCalibrationPhase flowCalibrationPhase = FlowCalibrationPhase::BASELINE;
    unsigned long flowCalibrationPulseStartMs = 0;
    unsigned long flowCalibrationPhaseStartMs = 0;
    unsigned long flowCalibrationNextSampleMs = 0;
    unsigned long flowCalibrationStableStartMs = 0;
    float flowCalibrationBefore = 0.0f;
    float flowCalibrationPeak = 0.0f;
    unsigned long flowCalibrationPeakTimeMs = 0;
    float flowCalibrationBaselineSlope = 0.0f;
    float flowCalibrationStabilityThreshold = 0.0f;
    float flowCalibrationBaselineSamples[FLOW_CALIBRATION_WINDOW_SIZE] = {};
    float flowCalibrationResponseSamples[FLOW_CALIBRATION_WINDOW_SIZE] = {};
    size_t flowCalibrationBaselineSampleCount = 0;
    size_t flowCalibrationResponseSampleCount = 0;
    float flowCalibrationSumX2 = 0.0f;
    float flowCalibrationSumXY = 0.0f;
    float flowCalibrationNormalizedSumX2 = 0.0f;
    float flowCalibrationNormalizedSumXY = 0.0f;

    /** @brief Current reading of the gas under test. false if the sensor is not valid (test aborted). */
    bool readFlowCalibrationValue(eValves valve, float &value)
    {
        if (valve == O2)
        {
            value = o2Sensor.getO2();
            return o2Sensor.getStatus() == O2_SENSOR_STATUS_OK && isfinite(value);
        }

        value = co2Sensor.getCO2();
        return co2Sensor.getStatus() == GMP_251_STATUS_OK && isfinite(value);
    }

    float getFlowCalibrationTrialDurationSeconds()
    {
        return static_cast<float>(FLOW_CALIBRATION_DURATIONS_MS[flowCalibrationTrialIndex]) / 1000.0f;
    }

    /** @brief Linear regression of samples (one per second): slope per sample and its standard error. */
    void calculateFlowCalibrationSlope(
        const float *samples,
        size_t count,
        float &slope,
        float &slopeStandardError)
    {
        slope = 0.0f;
        slopeStandardError = 0.0f;
        if (count < 3)
            return;

        float sumX = 0.0f;
        float sumY = 0.0f;
        float sumXX = 0.0f;
        float sumXY = 0.0f;
        for (size_t i = 0; i < count; ++i)
        {
            const float x = static_cast<float>(i);
            sumX += x;
            sumY += samples[i];
            sumXX += x * x;
            sumXY += x * samples[i];
        }

        const float countAsFloat = static_cast<float>(count);
        const float centeredXX = sumXX - sumX * sumX / countAsFloat;
        if (!(centeredXX > 0.0f))
            return;

        slope = (sumXY - sumX * sumY / countAsFloat) / centeredXX;
        float residualSumSquares = 0.0f;
        const float intercept = (sumY - slope * sumX) / countAsFloat;
        for (size_t i = 0; i < count; ++i)
        {
            const float residual = samples[i] - (intercept + slope * static_cast<float>(i));
            residualSumSquares += residual * residual;
        }

        const float residualVariance = residualSumSquares / static_cast<float>(count - 2);
        slopeStandardError = sqrtf(residualVariance / centeredXX);
    }

    void clearFlowCalibrationResponseWindow()
    {
        flowCalibrationResponseSampleCount = 0;
        flowCalibrationStableStartMs = 0;
    }

    /** @brief Close every chamber valve and print a CHAMBER_VALVES line tagged with the event. */
    void writeFlowCalibrationValveStatus(const char *event)
    {
        const bool outputsWritten = setPressureChamberValvesState(OFF, OFF, OFF, OFF);
        Serial.println(
            "CHAMBER_VALVES;O2=CLOSED;O2_MS=0;CO2=CLOSED;CO2_MS=0;AIR=CLOSED;AIR_MS=0;OUTPUTS=" +
            String(outputsWritten ? "OK" : "ERROR") + ";EVENT=" + String(event));
    }

    /** @brief Stop the running calibration on an error: ERR:FLOW_TEST:<reason>, valves closed. */
    void abortPressureChamberFlowTest(const char *reason)
    {
        flowCalibrationActive = false;
        flowCalibrationWaitingForNext = false;
        flowCalibrationAuto = false;
        flowCalibrationBaselineSampleCount = 0;
        flowCalibrationResponseSampleCount = 0;
        flowCalibrationStableStartMs = 0;
        Serial.println("ERR:FLOW_TEST:" + String(reason));
        writeFlowCalibrationValveStatus("ABORT");
    }

    /**
     * @brief One step of the calibration (called by updatePressureChamberController in flow test
     * mode). Sets o2ValveOpen / co2ValveOpen for this loop and prints the results.
     */
    void updatePressureChamberFlowTest(bool &o2ValveOpen, bool &co2ValveOpen)
    {
        // AUTO mode: go to the next pulse by itself after the pause (the 15 s baseline that
        // follows still checks that the signal is stable before pulsing).
        if (flowCalibrationActive && flowCalibrationWaitingForNext && flowCalibrationAuto &&
            millis() - flowCalibrationWaitStartMs >= FLOW_CALIBRATION_AUTO_PAUSE_MS)
        {
            advancePressureChamberFlowTest();
        }

        if (!flowCalibrationActive || flowCalibrationWaitingForNext)
            return;

        const unsigned long now = millis();
        const unsigned long pulseDurationMs = FLOW_CALIBRATION_DURATIONS_MS[flowCalibrationTrialIndex];
        float value = 0.0f;

        if (flowCalibrationPhase == FlowCalibrationPhase::BASELINE)
        {
            if (flowCalibrationBaselineSampleCount > 0 &&
                now - flowCalibrationNextSampleMs < FLOW_CALIBRATION_SAMPLE_INTERVAL_MS)
                return;

            flowCalibrationNextSampleMs = now;
            if (!readFlowCalibrationValue(flowCalibrationValve, value))
            {
                abortPressureChamberFlowTest("SENSOR_FAILURE");
                return;
            }

            flowCalibrationBaselineSamples[flowCalibrationBaselineSampleCount++] = value;
            if (flowCalibrationBaselineSampleCount < FLOW_CALIBRATION_WINDOW_SIZE)
                return;

            flowCalibrationBefore = 0.0f;
            for (float sample : flowCalibrationBaselineSamples)
                flowCalibrationBefore += sample;
            flowCalibrationBefore /= static_cast<float>(FLOW_CALIBRATION_WINDOW_SIZE);
            if (flowCalibrationValve == O2 && flowCalibrationBefore >= 100.0f)
            {
                abortPressureChamberFlowTest("O2_HEADROOM_TOO_LOW");
                return;
            }

            float baselineSlopeStandardError = 0.0f;
            calculateFlowCalibrationSlope(
                flowCalibrationBaselineSamples,
                FLOW_CALIBRATION_WINDOW_SIZE,
                flowCalibrationBaselineSlope,
                baselineSlopeStandardError);
            flowCalibrationStabilityThreshold =
                fabsf(flowCalibrationBaselineSlope) + 3.0f * baselineSlopeStandardError;
            flowCalibrationPhase = FlowCalibrationPhase::PULSE;
            flowCalibrationPulsePendingStart = true;
            o2ValveOpen = flowCalibrationValve == O2;
            co2ValveOpen = flowCalibrationValve == CO2;
            return;
        }

        if (flowCalibrationPhase == FlowCalibrationPhase::PULSE)
        {
            if (flowCalibrationPulseStartMs == 0)
            {
                o2ValveOpen = flowCalibrationValve == O2;
                co2ValveOpen = flowCalibrationValve == CO2;
                return;
            }

            if (now - flowCalibrationPulseStartMs < pulseDurationMs)
            {
                o2ValveOpen = flowCalibrationValve == O2;
                co2ValveOpen = flowCalibrationValve == CO2;
                return;
            }

            flowCalibrationPhase = FlowCalibrationPhase::RESPONSE;
            flowCalibrationPhaseStartMs = now;
            flowCalibrationNextSampleMs = 0;
            flowCalibrationPeak = flowCalibrationBefore;
            flowCalibrationPeakTimeMs = 0;
            clearFlowCalibrationResponseWindow();
            return;
        }

        const unsigned long responseElapsedMs = now - flowCalibrationPhaseStartMs;
        if (flowCalibrationNextSampleMs == 0 ||
            now - flowCalibrationNextSampleMs >= FLOW_CALIBRATION_SAMPLE_INTERVAL_MS)
        {
            flowCalibrationNextSampleMs = now;
            if (!readFlowCalibrationValue(flowCalibrationValve, value))
            {
                abortPressureChamberFlowTest("SENSOR_FAILURE");
                return;
            }

            if (value > flowCalibrationPeak)
            {
                flowCalibrationPeak = value;
                flowCalibrationPeakTimeMs = now - flowCalibrationPulseStartMs;
            }

            if (flowCalibrationResponseSampleCount < FLOW_CALIBRATION_WINDOW_SIZE)
            {
                flowCalibrationResponseSamples[flowCalibrationResponseSampleCount++] = value;
            }
            else
            {
                for (size_t i = 1; i < FLOW_CALIBRATION_WINDOW_SIZE; ++i)
                    flowCalibrationResponseSamples[i - 1] = flowCalibrationResponseSamples[i];
                flowCalibrationResponseSamples[FLOW_CALIBRATION_WINDOW_SIZE - 1] = value;
            }

            if (flowCalibrationValve == CO2 && flowCalibrationResponseSampleCount == FLOW_CALIBRATION_WINDOW_SIZE)
            {
                float responseSlope = 0.0f;
                float responseSlopeStandardError = 0.0f;
                calculateFlowCalibrationSlope(
                    flowCalibrationResponseSamples,
                    FLOW_CALIBRATION_WINDOW_SIZE,
                    responseSlope,
                    responseSlopeStandardError);
                (void)responseSlopeStandardError;

                if (fabsf(responseSlope) <= flowCalibrationStabilityThreshold)
                {
                    if (flowCalibrationStableStartMs == 0)
                        flowCalibrationStableStartMs = now;
                }
                else
                {
                    flowCalibrationStableStartMs = 0;
                }
            }
        }

        const bool co2Stable =
            flowCalibrationValve == CO2 &&
            flowCalibrationStableStartMs != 0 &&
            now - flowCalibrationStableStartMs >= FLOW_CALIBRATION_STABLE_DURATION_MS;
        const bool o2ObservationComplete =
            flowCalibrationValve == O2 && responseElapsedMs >= FLOW_O2_OBSERVATION_MS;
        const bool timedOut = flowCalibrationValve == CO2 && responseElapsedMs >= FLOW_CALIBRATION_MAX_WAIT_MS;
        if (!co2Stable && !o2ObservationComplete && !timedOut)
            return;

        const float pulseSeconds = getFlowCalibrationTrialDurationSeconds();
        const float peakElapsedSeconds = static_cast<float>(flowCalibrationPeakTimeMs) / 1000.0f;
        const float correctedDelta = flowCalibrationPeak - flowCalibrationBefore -
                                     flowCalibrationBaselineSlope * peakElapsedSeconds;
        const float normalizedDelta = flowCalibrationValve == O2
                                          ? correctedDelta / (100.0f - flowCalibrationBefore)
                                          : 0.0f;

        flowCalibrationSumX2 += pulseSeconds * pulseSeconds;
        flowCalibrationSumXY += pulseSeconds * correctedDelta;
        if (flowCalibrationValve == O2 && flowCalibrationBefore < 100.0f)
        {
            flowCalibrationNormalizedSumX2 += pulseSeconds * pulseSeconds;
            flowCalibrationNormalizedSumXY += pulseSeconds * normalizedDelta;
        }

        const String normalizedDeltaOutput = flowCalibrationValve == O2
                                                 ? ";DELTA_NORMALIZED=" + String(normalizedDelta, 6)
                                                 : "";
        Serial.println(
            "FLOW_TEST;RESULT;GAS=" + String(flowCalibrationValve == O2 ? "O2" : "CO2") +
            ";REPETITION=" + String(flowCalibrationRepetition + 1) +
            ";PULSE_MS=" + String(pulseDurationMs) +
            ";BEFORE=" + String(flowCalibrationBefore, 2) +
            ";BASELINE_SLOPE_PER_S=" + String(flowCalibrationBaselineSlope, 4) +
            ";STABILITY_THRESHOLD_PER_S=" + String(flowCalibrationStabilityThreshold, 4) +
            ";PEAK=" + String(flowCalibrationPeak, 2) +
            ";PEAK_AFTER_S=" + String(peakElapsedSeconds, 1) +
            ";DELTA_CORRECTED=" + String(correctedDelta, 2) +
            normalizedDeltaOutput +
            ";STABILIZATION=" + String(flowCalibrationValve == O2 ? "NOT_REQUIRED" : (timedOut ? "TIMEOUT" : "OK")) +
            ";WAIT_S=" + String(static_cast<float>(responseElapsedMs) / 1000.0f, 1));

        ++flowCalibrationRepetition;
        if (flowCalibrationRepetition >= FLOW_CALIBRATION_REPETITIONS)
        {
            flowCalibrationRepetition = 0;
            ++flowCalibrationTrialIndex;
        }

        if (flowCalibrationTrialIndex >= (sizeof(FLOW_CALIBRATION_DURATIONS_MS) / sizeof(FLOW_CALIBRATION_DURATIONS_MS[0])))
        {
            const float regressionGain = flowCalibrationSumX2 > 0.0f
                                             ? flowCalibrationSumXY / flowCalibrationSumX2
                                             : 0.0f;
            if (flowCalibrationValve == O2)
            {
                const float normalizedRegressionGain = flowCalibrationNormalizedSumX2 > 0.0f
                                                           ? flowCalibrationNormalizedSumXY / flowCalibrationNormalizedSumX2
                                                           : 0.0f;
                Serial.println("FLOW_TEST;FIT;GAS=O2;GAIN_PTS_PER_S=" + String(regressionGain, 4) +
                               ";GAIN_NORMALIZED_PER_S=" + String(normalizedRegressionGain, 6));
            }
            else
            {
                Serial.println("FLOW_TEST;FIT;GAS=CO2;GAIN_PPM_PER_S=" + String(regressionGain, 2));
            }

            flowCalibrationActive = false;
            flowCalibrationAuto = false;
            Serial.println("FLOW_TEST;STATUS=COMPLETE;GAS=" + String(flowCalibrationValve == O2 ? "O2" : "CO2"));
        }
        else
        {
            flowCalibrationWaitingForNext = true;
            flowCalibrationWaitStartMs = now;
            Serial.println(
                "FLOW_TEST;STATUS=WAITING_FOR_NEXT;NEXT_COMMAND=FLOW_TEST=NEXT;NEXT_GAS=" +
                String(flowCalibrationValve == O2 ? "O2" : "CO2") +
                ";NEXT_REPETITION=" + String(flowCalibrationRepetition + 1) +
                ";NEXT_PULSE_MS=" + String(FLOW_CALIBRATION_DURATIONS_MS[flowCalibrationTrialIndex]) +
                (flowCalibrationAuto ? String(";AUTO_NEXT_IN_S=") + String(FLOW_CALIBRATION_AUTO_PAUSE_MS / 1000UL) : String("")));
        }

        flowCalibrationPulseStartMs = 0;
        flowCalibrationPhaseStartMs = 0;
        flowCalibrationPeakTimeMs = 0;
        clearFlowCalibrationResponseWindow();
    }

    /** @brief Start time of the pulse, taken when the valve output has really been written. */
    void startNextFlowCalibrationPulse()
    {
        flowCalibrationPulseStartMs = millis();
        flowCalibrationPulsePendingStart = false;
        flowCalibrationPhaseStartMs = 0;
        flowCalibrationNextSampleMs = 0;
        flowCalibrationPeak = flowCalibrationBefore;
        flowCalibrationPeakTimeMs = 0;
        Serial.println(
            "FLOW_TEST;PULSE_START;GAS=" + String(flowCalibrationValve == O2 ? "O2" : "CO2") +
            ";DURATION_MS=" + String(FLOW_CALIBRATION_DURATIONS_MS[flowCalibrationTrialIndex]) +
            ";REPETITION=" + String(flowCalibrationRepetition + 1) +
            ";BASELINE=" + String(flowCalibrationBefore, 2) +
            ";BASELINE_SLOPE_PER_S=" + String(flowCalibrationBaselineSlope, 4) +
            ";STABILITY_THRESHOLD_PER_S=" + String(flowCalibrationStabilityThreshold, 4));
    }

    void resetFlowCalibrationFit()
    {
        flowCalibrationSumX2 = 0.0f;
        flowCalibrationSumXY = 0.0f;
        flowCalibrationNormalizedSumX2 = 0.0f;
        flowCalibrationNormalizedSumXY = 0.0f;
    }
}

/** @brief States in which the culture temperature range (CULTURE=) replaces the base setpoint (TEMP=). */
static bool isCultureTemperatureState(eBioreactorState state)
{
    return state == eBioreactorState::APPROV ||
           state == eBioreactorState::PREPARE ||
           state == eBioreactorState::RUN;
}

/** @brief Finite values, TEMP_MIN <= TEMP_MAX, pump speeds within 0..PUMP_MAX_SPEED. */
static bool isValidCultureSetpoints(const CultureSetpoints &setpoints)
{
    return isfinite(setpoints.temperatureMin) &&
           isfinite(setpoints.temperatureMax) &&
           setpoints.temperatureMin <= setpoints.temperatureMax &&
           isfinite(setpoints.circulationPumpSpeed) &&
           setpoints.circulationPumpSpeed >= 0.0f &&
           setpoints.circulationPumpSpeed <= PUMP_MAX_SPEED &&
           isfinite(setpoints.culturePump1Speed) &&
           setpoints.culturePump1Speed >= 0.0f &&
           setpoints.culturePump1Speed <= PUMP_MAX_SPEED &&
           isfinite(setpoints.culturePump2Speed) &&
           setpoints.culturePump2Speed >= 0.0f &&
           setpoints.culturePump2Speed <= PUMP_MAX_SPEED;
}

/** @brief Water temperature tolerance (± around the setpoint): culture range if it applies, else 0.5 °C. */
float getWaterTemperatureTolerance()
{
    if (cultureSetpointsAvailable && isCultureTemperatureState(bioreactorState))
    {
        const float halfRange = (activeCultureSetpoints.temperatureMax - activeCultureSetpoints.temperatureMin) * 0.5f;
        if (isfinite(halfRange) && halfRange > 0.0f)
            return halfRange;
    }
    return WATER_T_TOLERANCE_DEFAULT_C;
}

/**
 * @brief Water setpoint of the heater: middle of the culture range in APPROV / PREPARE / RUN when a
 * culture is staged, otherwise the base setpoint (TEMP=). Called at every state change.
 */
void applyCultureTemperatureForCurrentState()
{
    float reference = baseTemperatureReference;
    if (cultureSetpointsAvailable && isCultureTemperatureState(bioreactorState))
    {
        reference = activeCultureSetpoints.temperatureMin * 0.5f +
                    activeCultureSetpoints.temperatureMax * 0.5f;
    }
    temperatureController.setReferenceTemperature(reference);
}

/**
 * @brief Start every sensor and driver, then read the saved settings (state, setpoints, tests in
 * progress). Called once by setup().
 */
void beginBioreactorController()
{
    ioExpander.begin(); // Initialize the IO Expander first to ensure a short delay before turning the valves and fans off
    sht40.begin();
    co2Sensor.begin();
    o2Sensor.begin();
    dissolvedOxygenSensor.begin();
    pHSensor.begin();
    tempSensor.begin();
    heater.begin();
    limitSwitch.begin();

    // Pumps
    SPI.begin();
    driveStepper1.begin();
    driveStepper3.begin();
    approvPump.begin();
    circulationPump.begin();
    cultureChamberPump1.begin();
    cultureChamberPump2.begin();
    beginBioreactorPreferences();
}

/** @brief States that can be entered (the others of eBioreactorState are old, removed states). */
bool isBioreactorStateSupported(eBioreactorState state)
{
    return state == eBioreactorState::IDLE ||
           state == eBioreactorState::APPROV ||
           state == eBioreactorState::PREPARE ||
           state == eBioreactorState::RUN ||
           state == eBioreactorState::CELL_RETURN ||
           state == eBioreactorState::CLEANING_APPROV ||
           state == eBioreactorState::CLEANING_CIRCULATION ||
           state == eBioreactorState::CLEANING_RETURN ||
           state == eBioreactorState::CLEANING_WAITING_WATER ||
           state == eBioreactorState::CLEANING_WAITING_DETERGENT ||
           state == eBioreactorState::TEST ||
           state == eBioreactorState::TRASH ||
           state == eBioreactorState::MEDIA_CHANGE_TRASH ||
           state == eBioreactorState::MEDIA_CHANGE_APPROV ||
           state == eBioreactorState::ASSEMBLY;
}

/**
 * @brief Change the state of the bioreactor (the only place where bioreactorState changes).
 *
 * Refused (silently) if the state is not supported, or if it is a cleaning state without a
 * cleaning cycle. Leaving TEST stops the flow / condition / heat tests; leaving a cleaning state
 * ends the cleaning cycle. The state is saved (restored after a reboot), stateTimer restarts,
 * the water setpoint is updated and EVENT:STATE=<n> is printed if the state changed.
 * @param state_int Value of eBioreactorState.
 */
void setBioreactorState(uint8_t state_int)
{
    eBioreactorState state = (eBioreactorState)state_int;
    if (!isBioreactorStateSupported(state))
    {
        return;
    }

    const bool stateChanged = state != bioreactorState;

    const bool isCleaningState =
        state == eBioreactorState::CLEANING_APPROV ||
        state == eBioreactorState::CLEANING_CIRCULATION ||
        state == eBioreactorState::CLEANING_RETURN ||
        state == eBioreactorState::CLEANING_WAITING_WATER ||
        state == eBioreactorState::CLEANING_WAITING_DETERGENT;
    if (isCleaningState && cleaningCycle == eCleaningCycle::NONE)
    {
        return;
    }

    if (stateChanged && state != eBioreactorState::TEST)
    {
        resetPressureChamberFlowTest();
        stopConditionTest("STATE_CHANGED"); // no effect if the condition test is not running
        stopHeatTest("STATE_CHANGED");      // no effect if the heating test is not running
    }

    if (!isCleaningState)
    {
        const bool wasCleaningState =
            bioreactorState == eBioreactorState::CLEANING_APPROV ||
            bioreactorState == eBioreactorState::CLEANING_CIRCULATION ||
            bioreactorState == eBioreactorState::CLEANING_RETURN ||
            bioreactorState == eBioreactorState::CLEANING_WAITING_WATER ||
            bioreactorState == eBioreactorState::CLEANING_WAITING_DETERGENT;
        if (wasCleaningState)
        {
            setHeatersState(OFF);
        }
        cleaningCycle = eCleaningCycle::NONE;
    }

    bioreactorState = state;
    bioreactorParameter.putShort("state", (int16_t)state);
    stateTimer = millis();
    if (isCleaningState)
    {
        setHeatersState(OFF);
    }
    applyCultureTemperatureForCurrentState();
    if (stateChanged)
        Serial.println("EVENT:STATE=" + String(static_cast<int>(state)));
    return;
}

/**
 * @brief Operator command of the cleaning sequence (CLEANING=<cycle>,<phase>): checks the transition
 * (cleaning_sequence.h), the water temperature for the warm detergent, puts the outputs in a safe
 * state, then enters the phase.
 */
eCleaningCommandResult setCleaningCyclePhase(eCleaningCycle cycle, eBioreactorState phase)
{
    if (!isValidCleaningOperatorCommand(bioreactorState, cleaningCycle, cycle, phase))
    {
        return eCleaningCommandResult::INVALID_TRANSITION;
    }

    if (cycle == eCleaningCycle::DETERGENT &&
        phase == eBioreactorState::CLEANING_APPROV &&
        !isCleaningTemperatureSafe())
    {
        return eCleaningCommandResult::TEMPERATURE_SENSOR_NOT_READY;
    }

    if (!setCleaningSafeOutputs())
    {
        return eCleaningCommandResult::ACTUATOR_FAILURE;
    }

    lastCleaningErrorCode = "NONE";
    clearLatchedAlarms(); // a new cleaning command acknowledges the previous cleaning error
    // While waiting for the water of the first rinse, the generic "water added" command
    // (CLEANING=RINSE,APPROV) starts the PRE_RINSE cycle.
    if (cycle == eCleaningCycle::RINSE && cleaningCycle == eCleaningCycle::PRE_RINSE)
        cycle = eCleaningCycle::PRE_RINSE;
    cleaningCycle = cycle;
    setBioreactorState((uint8_t)phase);
    setHeatersState(cycle == eCleaningCycle::DETERGENT);
    return eCleaningCommandResult::ACCEPTED;
}

const char *getLastCleaningErrorCode()
{
    return lastCleaningErrorCode;
}

/** @brief Timed transition to the next phase of the same cycle (APPROV -> CIRCULATION -> RETURN). */
void advanceCleaningPhase(eBioreactorState phase)
{
    if (!isValidCleaningPhaseTransition(bioreactorState, cleaningCycle, phase))
    {
        failCleaningSequence("INVALID_INTERNAL_TRANSITION");
        return;
    }

    setBioreactorState((uint8_t)phase);
    setHeatersState(cleaningCycle == eCleaningCycle::DETERGENT);
    Serial.println("EVENT:CLEANING:PHASE;CYCLE=" + String(cleaningCycleName(cleaningCycle)) +
                   ";PHASE=" + String(cleaningPhaseName(phase)));
    Serial.println("EVENT:CLEANING:" + String(cleaningCycleName(cleaningCycle)) + ":" +
                   String(cleaningPhaseName(phase)) + "_STARTED");
}

/**
 * @brief End of the RETURN phase of a cycle: PRE_RINSE -> wait for the detergent, DETERGENT -> wait
 * for the water of the last rinse, RINSE -> cleaning complete.
 */
void finishCleaningCycle()
{
    setHeatersState(OFF);
    if (!setCleaningSafeOutputs())
    {
        failCleaningSequence("ACTUATOR_FAILURE_AT_CYCLE_END");
        return;
    }

    if (cleaningCycle == eCleaningCycle::PRE_RINSE)
    {
        // First water rinse done: the detergent cycle waits for the operator
        Serial.println("EVENT:CLEANING:CYCLE_END;CYCLE=PRE_RINSE;PHASE=RETURN");
        Serial.println("EVENT:CLEANING:PRE_RINSE_COMPLETE");
        cleaningCycle = eCleaningCycle::DETERGENT;
        setBioreactorState((uint8_t)nextCleaningStateAfterCycle(eCleaningCycle::PRE_RINSE));
        Serial.println("EVENT:CLEANING:WAITING_FOR_DETERGENT;CYCLE=DETERGENT;PHASE=WAITING_FOR_DETERGENT");
        Serial.println("EVENT:CLEANING:WAITING_FOR_DETERGENT_CONFIRMATION");
    }
    else if (cleaningCycle == eCleaningCycle::DETERGENT)
    {
        Serial.println("EVENT:CLEANING:CYCLE_END;CYCLE=DETERGENT;PHASE=RETURN");
        setBioreactorState((uint8_t)nextCleaningStateAfterCycle(cleaningCycle));
        Serial.println("EVENT:CLEANING:WAITING_FOR_WATER;CYCLE=DETERGENT;PHASE=WAITING_FOR_WATER");
        Serial.println("EVENT:CLEANING:DETERGENT_COMPLETE");
        Serial.println("EVENT:CLEANING:WAITING_FOR_WATER_CONFIRMATION");
    }
    else if (cleaningCycle == eCleaningCycle::RINSE)
    {
        // Last water rinse: its RETURN empties the circuit, the sequence is complete
        Serial.println("EVENT:CLEANING:CYCLE_END;CYCLE=RINSE;PHASE=RETURN");
        Serial.println("EVENT:CLEANING:RINSE_COMPLETE");
        setBioreactorState((uint8_t)nextCleaningStateAfterCycle(eCleaningCycle::RINSE));
        Serial.println("EVENT:CLEANING:COMPLETE;CYCLE=RINSE;PHASE=COMPLETE");
        Serial.println("EVENT:CLEANING:COMPLETE");
    }
    else
    {
        failCleaningSequence("INVALID_CYCLE_AT_CYCLE_END");
    }
}

/** @brief Everything off and closed (heater, fans, valves, chamber, pumps). false if an output failed. */
bool setCleaningSafeOutputs()
{
    setHeatersState(OFF);
    bool success = setFansState(OFF, OFF, OFF, OFF, OFF, OFF, OFF);
    success = setValvesState(CLOSE, CLOSE, CLOSE) && success;
    success = setPressureChamberValvesState(OFF, OFF, OFF, OFF) && success;
    setPressureChamberState(OFF);
    success = setPumpsSpeed(OFF, OFF, OFF, OFF) && success;
    return success;
}

/**
 * @brief Stop the cleaning on an error: safe outputs, IDLE, EVENT:CLEANING:ERROR + ERR:CLEANING lines
 * and CLEANING_ERROR alarm latched until ALARM=ACK (or a new cleaning command).
 */
void failCleaningSequence(const char *reason)
{
    failCleaningSequence(reason, cleaningCycle, bioreactorState);
}

void failCleaningSequence(const char *reason, eCleaningCycle cycle, eBioreactorState phase)
{
    lastCleaningErrorCode = reason;
    latchCleaningErrorAlarm(reason); // red LEDs + front banner until acknowledged (ALARM=ACK)
    bool safeOutputsApplied = setCleaningSafeOutputs();
    setBioreactorState((uint8_t)eBioreactorState::IDLE);
    Serial.println("EVENT:CLEANING:ERROR;CYCLE=" + String(cleaningCycleName(cycle)) +
                   ";PHASE=" + String(cleaningPhaseName(phase)) + ";CODE=" + String(reason));
    Serial.println("ERR:CLEANING:" + String(reason) + ";CYCLE=" + String(cleaningCycleName(cycle)) +
                   ";PHASE=" + String(cleaningPhaseName(phase)));
    if (!safeOutputsApplied)
        Serial.println("EVENT:CLEANING:ERROR;CYCLE=" + String(cleaningCycleName(cycle)) +
                       ";PHASE=" + String(cleaningPhaseName(phase)) +
                       ";CODE=SAFE_OUTPUT_COMMAND_FAILED");
}

/** @brief A cleaning command was refused before starting: safe outputs and error event, state unchanged. */
void reportCleaningStartFailure(
    const char *reason,
    eCleaningCycle cycle,
    eBioreactorState phase)
{
    lastCleaningErrorCode = reason;
    const bool safeOutputsApplied = setCleaningSafeOutputs();
    Serial.println("EVENT:CLEANING:ERROR;CYCLE=" + String(cleaningCycleName(cycle)) +
                   ";PHASE=" + String(cleaningPhaseName(phase)) + ";CODE=" + String(reason));
    if (!safeOutputsApplied)
    {
        lastCleaningErrorCode = "SAFE_OUTPUT_COMMAND_FAILED";
        Serial.println("EVENT:CLEANING:ERROR;CYCLE=" + String(cleaningCycleName(cycle)) +
                       ";PHASE=" + String(cleaningPhaseName(phase)) +
                       ";CODE=SAFE_OUTPUT_COMMAND_FAILED");
    }
}

/** @brief CLEANING=STOP: safe outputs, IDLE, EVENT:CLEANING:STOPPED. false if no cleaning was running. */
bool stopCleaningSequence()
{
    const bool cleaningActive = canStopCleaningSequence(bioreactorState);
    if (!cleaningActive)
        return false;

    const eCleaningCycle stoppedCycle = cleaningCycle;
    const eBioreactorState stoppedPhase = bioreactorState;
    bool safeOutputsApplied = setCleaningSafeOutputs();
    setBioreactorState((uint8_t)eBioreactorState::IDLE);
    if (safeOutputsApplied)
    {
        Serial.println("EVENT:CLEANING:STOPPED;CYCLE=" + String(cleaningCycleName(stoppedCycle)) +
                       ";PHASE=" + String(cleaningPhaseName(stoppedPhase)));
        Serial.println("EVENT:CLEANING:STOPPED");
    }
    else
    {
        lastCleaningErrorCode = "SAFE_OUTPUT_COMMAND_FAILED";
        Serial.println("EVENT:CLEANING:ERROR;CYCLE=" + String(cleaningCycleName(stoppedCycle)) +
                       ";PHASE=" + String(cleaningPhaseName(stoppedPhase)) +
                       ";CODE=SAFE_OUTPUT_COMMAND_FAILED");
    }
    return safeOutputsApplied;
}

/**
 * @brief Read the saved settings (NVS namespace "bioreactor", keys listed in ARCHITECTURE.md) and
 * apply them: setpoints, RUN pump speeds, culture, state (made safe for a restart), then resume the
 * tests and the pH -> CO2 correction interrupted by a reboot.
 */
void beginBioreactorPreferences()
{
    bioreactorParameter.begin("bioreactor");

    baseTemperatureReference = bioreactorParameter.getFloat("temperature", 37.0f);
    float ph = bioreactorParameter.getFloat("ph", 7.0);
    float oxyDissous = bioreactorParameter.getFloat("do", 100.0);
    float co2 = bioreactorParameter.getFloat("CO2", 50000.0);
    float dioxyg = bioreactorParameter.getFloat("O2", 85.0);
    int16_t storedState = bioreactorParameter.getShort("state", (int16_t)eBioreactorState::IDLE);
    eBioreactorState state = eBioreactorState::IDLE;
    if (storedState >= 0 && isBioreactorStateSupported((eBioreactorState)storedState))
    {
        state = (eBioreactorState)storedState;
    }

    state = getSafeStartupState(state);

    temperatureController.setReferenceTemperature(baseTemperatureReference);
    pressureChamber.setReferenceLevel(CO2, co2);
    pressureChamber.setReferenceLevel(O2, dioxyg);
    // Enclosure CO2 setpoint (AIR_CO2=), 4.5 % until the user changes it. A TEST_COND sequence
    // resumed below replaces it by the setpoint of its condition.
    airCO2BaseReference = bioreactorParameter.getFloat("airCo2Sp", AIR_CO2_DEFAULT_PCT);
    if (!isfinite(airCO2BaseReference) || airCO2BaseReference < 0.0f ||
        airCO2BaseReference > CO2Controller::MAX_SETPOINT_PCT)
        airCO2BaseReference = AIR_CO2_DEFAULT_PCT;
    co2Controller.setReferenceLevel(airCO2BaseReference);

    // Vitesses des pompes en RUN : dernière valeur reçue du front.
    runPumpSpeeds = RUN_PUMP_SPEEDS_DEFAULT;
    bool runPumpsLoaded = false;
    if (bioreactorParameter.isKey("runPumps") && bioreactorParameter.getBytesLength("runPumps") == sizeof(RunPumpSpeeds))
    {
        RunPumpSpeeds stored;
        if (bioreactorParameter.getBytes("runPumps", &stored, sizeof(stored)) == sizeof(stored) && isValidRunPumpSpeeds(stored))
        {
            runPumpSpeeds = stored;
            runPumpsLoaded = true;
        }
    }

    cultureSetpointsAvailable = false;
    if (bioreactorParameter.isKey("cultureCfg"))
    {
        const size_t configSize = bioreactorParameter.getBytesLength("cultureCfg");
        CultureSetpoints storedSetpoints;
        if (configSize == sizeof(storedSetpoints) &&
            bioreactorParameter.getBytes("cultureCfg", &storedSetpoints, sizeof(storedSetpoints)) == sizeof(storedSetpoints) &&
            isValidCultureSetpoints(storedSetpoints))
        {
            activeCultureSetpoints = storedSetpoints;
            cultureSetpointsAvailable = true;
            // Ancien firmware : les vitesses n'étaient gardées que dans la culture enregistrée.
            if (!runPumpsLoaded)
                storeRunPumpSpeeds({storedSetpoints.circulationPumpSpeed,
                                    storedSetpoints.culturePump1Speed,
                                    storedSetpoints.culturePump2Speed});
        }
        else
        {
            Serial.println("ERR:CULTURE:STORED_CONFIG_INVALID");
        }
    }

    // ph and do are read above but not used (no pH / DO regulation uses these setpoints)
    bioreactorState = state;
    cleaningCycle = eCleaningCycle::NONE;
    applyCultureTemperatureForCurrentState();
    if (storedState != (int16_t)state)
    {
        bioreactorParameter.putShort("state", (int16_t)state);
    }

    // Resume a condition test interrupted by a reboot (only if we restart in TEST)
    restoreConditionTestAfterBoot();
    restoreHeatTestAfterBoot();
    beginPhCO2Regulation();
}

/**
 * @brief CULTURE=: save the setpoints of the next culture (only in IDLE). Its pump speeds become the
 * RUN speeds; its temperature range is used in APPROV / PREPARE / RUN.
 */
eCultureSetpointResult stageCultureSetpoints(const CultureSetpoints &setpoints)
{
    if (bioreactorState != eBioreactorState::IDLE)
        return eCultureSetpointResult::INVALID_STATE;
    if (!isValidCultureSetpoints(setpoints))
        return eCultureSetpointResult::INVALID_VALUES;

    if (bioreactorParameter.putBytes("cultureCfg", &setpoints, sizeof(setpoints)) != sizeof(setpoints))
        return eCultureSetpointResult::STORAGE_FAILURE;

    activeCultureSetpoints = setpoints;
    cultureSetpointsAvailable = true;
    // Les vitesses de la culture lancée deviennent les vitesses appliquées en RUN.
    if (!storeRunPumpSpeeds({setpoints.circulationPumpSpeed, setpoints.culturePump1Speed, setpoints.culturePump2Speed}))
        return eCultureSetpointResult::STORAGE_FAILURE;
    applyCultureTemperatureForCurrentState();
    return eCultureSetpointResult::ACCEPTED;
}

/** @brief TEMP=: base water setpoint (outside culture states), saved. */
bool setBaseTemperatureReference(float temperature)
{
    if (!isfinite(temperature) ||
        bioreactorParameter.putFloat("temperature", temperature) != sizeof(float))
        return false;

    baseTemperatureReference = temperature;
    applyCultureTemperatureForCurrentState();
    return true;
}

/**
 * @brief Enclosure CO2 setpoint chosen by the user (AIR_CO2=<pct>), saved in flash.
 * @param pct Setpoint in % (0 = no injection, max CO2Controller::MAX_SETPOINT_PCT).
 * @return false if the value is invalid or cannot be saved.
 *
 * During a TEST_COND sequence the setpoint of the condition is applied instead; the value set
 * here is applied again at the end of the sequence.
 */
bool setAirCO2Reference(float pct)
{
    if (!isfinite(pct) || pct < 0.0f || pct > CO2Controller::MAX_SETPOINT_PCT)
        return false;
    if (bioreactorParameter.putFloat("airCo2Sp", pct) != sizeof(float))
        return false;

    airCO2BaseReference = pct;
    if (!isConditionTestActive())
        co2Controller.setReferenceLevel(pct);
    return true;
}

/** @brief Enclosure CO2 setpoint of the user (%), applied outside TEST_COND sequences. */
float getAirCO2BaseReference()
{
    return airCO2BaseReference;
}

/** @brief States in which the enclosure CO2 is regulated: RUN and TEST_COND sequences. */
static bool isAirCO2RegulatedState()
{
    if (bioreactorState == eBioreactorState::TEST)
        return isConditionTestActive();
    return bioreactorState == eBioreactorState::RUN;
}

String getAirCO2StatusFields()
{
    return co2Controller.getStatusFields() +
           ";BASE_SP_PCT=" + String(airCO2BaseReference, 2) +
           ";REGULATED_STATE=" + String(isAirCO2RegulatedState() ? 1 : 0);
}

bool getRunCulturePumpSpeeds(
    float &circulationSpeed,
    float &culturePump1Speed,
    float &culturePump2Speed)
{
    if (bioreactorState != eBioreactorState::RUN)
        return false;

    circulationSpeed = runPumpSpeeds.circulation;
    culturePump1Speed = runPumpSpeeds.culture1;
    culturePump2Speed = runPumpSpeeds.culture2;
    return true;
}

/**
 * @brief Vitesses des pompes en RUN envoyées par le front (RUN_PUMPS=), autorisées dans tous les états.
 * En RUN, elles s'appliquent au tour de boucle suivant. Sauvegardées : gardées après un redémarrage.
 */
bool setRunPumpSpeeds(float circulationSpeed, float culturePump1Speed, float culturePump2Speed)
{
    return storeRunPumpSpeeds({circulationSpeed, culturePump1Speed, culturePump2Speed});
}

/** @brief "CIRCULATION=..;CULTURE_PUMP_1=..;CULTURE_PUMP_2=.." (RUN_PUMPS=STATUS, STATUS?). */
String getRunPumpSpeedsFields()
{
    return "CIRCULATION=" + String(runPumpSpeeds.circulation, 0) +
           ";CULTURE_PUMP_1=" + String(runPumpSpeeds.culture1, 0) +
           ";CULTURE_PUMP_2=" + String(runPumpSpeeds.culture2, 0);
}

/**
 * @brief Culture pump speeds used in RUN, whatever the current state (used by the condition test).
 * Keeps the given default values if no culture setpoints are staged.
 */
void getConfiguredCulturePumpSpeeds(float &culturePump1Speed, float &culturePump2Speed)
{
    culturePump1Speed = runPumpSpeeds.culture1;
    culturePump2Speed = runPumpSpeeds.culture2;
}

/**
 * @brief Set the state of the fans.
 * @param heaterFanState        State of the heater fan (ON/OFF)
 * @param circulationFanState   State of the interior circulation fan (ON/OFF) that circulates air inside the bioreactor
 * @param rightFanState         State of the right fan (ON/OFF) to cool the right side box containing the stepper pumps
 * @param leftFanState          State of the left fan (ON/OFF) to cool the left side box containing the stepper motors pumps
 * @param pcbFanState           State of the PCB fan (ON/OFF) to cool the PCB board
 * @param lowVoltFanState       State of the 24V fan (ON/OFF) to cool the low voltage power supply side of the electrical panel
 * @param highVoltFanState      State of the 120V fan (ON/OFF) to cool the high voltage power supply side of the electrical panel
 */
bool setFansState(bool heaterFanState, bool circulationFanState, bool rightFanState, bool leftFanState, bool pcbFanState, bool lowVoltFanState, bool highvoltFanState)
{
    bool success = ioExpander.setEfuse(EFUSE_FAN_HEATER_INDEX, heaterFanState);
    success = ioExpander.setEfuse(EFUSE_FAN_CIRCULATION_INDEX, circulationFanState) && success;
    success = ioExpander.setEfuse(EFUSE_FAN_RIGHT_INDEX, rightFanState) && success;
    success = ioExpander.setEfuse(EFUSE_FAN_LEFT_INDEX, leftFanState) && success;
    success = ioExpander.setEfuse(EFUSE_FAN_PCB_INDEX, pcbFanState) && success;
    success = ioExpander.setEfuse(EFUSE_FAN_LOW_VOLT_INDEX, lowVoltFanState) && success;
    success = ioExpander.setEfuse(EFUSE_FAN_HIGH_VOLT_INDEX, highvoltFanState) && success;
    return success;
}

/**
 * @brief Set the state of the valves.
 * @param valveApprovState        State of the supply valve. (OPEN/CLOSE)
 * @param valveCirculationState   State of the circulation valve. (OPEN/CLOSE)
 * @param valveCleaningState      State of the cleaning solution valve. (OPEN/CLOSE)
 */
bool setValvesState(bool valveSupplyState, bool valveCirculationState, bool valveCleaningState)
{
    // ioExpander only uses the I2C bus when an output changes (+ retry / periodic refresh)
    const bool supplyOk = ioExpander.setEfuse(EFUSE_VALVE_SUPPLY_INDEX, valveSupplyState);
    if (!supplyOk)
        reportOutputFailure("SUPPLY_VALVE", EFUSE_VALVE_SUPPLY_INDEX);

    const bool circulationOk = ioExpander.setEfuse(EFUSE_VALVE_CIRCULATION_INDEX, valveCirculationState);
    if (!circulationOk)
        reportOutputFailure("CIRCULATION_VALVE", EFUSE_VALVE_CIRCULATION_INDEX);

    const bool returnOk = ioExpander.setEfuse(EFUSE_VALVE_RETURN_INDEX, valveCleaningState);
    if (!returnOk)
        reportOutputFailure("RETURN_VALVE", EFUSE_VALVE_RETURN_INDEX);

    return supplyOk && circulationOk && returnOk;
}

/**
 * @brief Set the state of the pressure chamber valves.
 * @param o2ValveState      State of the O2 valve. (OPEN/CLOSE)
 * @param co2ValveState     State of the CO2 valve. (OPEN/CLOSE)
 * @param airValveState     State of the air valve. (OPEN/CLOSE)
 */
bool setPressureChamberValvesState(bool o2, bool co2, bool air, bool co2Air)
{
    struct Ch
    {
        const char *name;
        int idx;
        bool state;
    };
    const Ch ch[] = {{"O2_VALVE", EFUSE_VALVE_O2_INDEX, o2},
                     {"CO2_VALVE", EFUSE_VALVE_CO2_INDEX, co2},
                     {"AIR_VALVE", EFUSE_VALVE_AIR_INDEX, air},
                     {"CO2_ATM_VALVE", EFUSE_VALVE_CO2_ATM_INDEX, co2Air}};
    bool success = true;
    for (const Ch &c : ch)
    {
        const bool ok = ioExpander.setEfuse(c.idx, c.state); // includes one retry on failure
        if (!ok)
        {
            reportOutputFailure(c.name, c.idx);
            success = false;
        }
    }
    return success;
}

/**
 * @brief Set the speed of the pumps And the number iof micro-steps for each pump.
 * Speed is in float ml/min and +/- for direction
 * @param approvPumpSpeed           Speed of the approv pump
 * @param circulationPumpSpeed           Speed of the sensor pump
 * @param cultureChamberPump1Speed  Speed of the culture chamber pump 1
 * @param cultureChamberPump2Speed  Speed of the culture chamber pump 2
 */
bool setPumpsSpeed(float approvPumpSpeed, float circulationPumpSpeed, float cultureChamberPump1Speed, float cultureChamberPump2Speed)
{
    const float requestedSpeeds[4] = {
        approvPumpSpeed,
        circulationPumpSpeed,
        cultureChamberPump1Speed,
        cultureChamberPump2Speed};
    bool speedChanged = false;
    for (uint8_t i = 0; i < 4; ++i)
    {
        if (requestedSpeeds[i] != lastRequestedPumpSpeeds[i])
        {
            speedChanged = true;
            break;
        }
    }

    if (speedChanged || millis() - lastMotorSetSpeedTime > MOTOR_SET_SPEED_MSG_INTERVAL)
    {
        eMotorStatus approvStatus = approvPump.setSpeed(approvPumpSpeed, 128);
        eMotorStatus circulationStatus = circulationPump.setSpeed(circulationPumpSpeed, 128);
        eMotorStatus culturePump1Status = cultureChamberPump1.setSpeed(cultureChamberPump1Speed, 128);
        eMotorStatus culturePump2Status = cultureChamberPump2.setSpeed(cultureChamberPump2Speed, 128);
        lastMotorSetSpeedTime = millis();
        bool success = approvStatus == MOTOR_STATUS_OK &&
                       circulationStatus == MOTOR_STATUS_OK &&
                       culturePump1Status == MOTOR_STATUS_OK &&
                       culturePump2Status == MOTOR_STATUS_OK;
        if (success)
        {
            for (uint8_t i = 0; i < 4; ++i)
                lastRequestedPumpSpeeds[i] = requestedSpeeds[i];
        }
        return success;
    }
    return true;
}

/**
 * @brief Set the state of the heaters.
 * @param heaterState       State of the heater. (0-100%)
 *
 */
void setHeatersState(bool heaterState)
{
    const bool temperatureDataSafe = isCleaningTemperatureSafe();
    const float waterTemperature = getWaterTemperature();
    const float reference = temperatureController.getReferenceTemperature();
    const bool belowTemperatureSetpoint =
        temperatureDataSafe &&
        waterTemperature < reference;

    // Safety 1: air limit (with a single water probe, errors cannot be detected by comparison)
    const float airTemperature = sht40.getLastTemperature();
    const bool airTooHot = isfinite(airTemperature) && airTemperature > AIR_TEMP_MAX_C;
    // Safety 2: water clearly above the setpoint
    const bool waterOvertemp = temperatureDataSafe && waterTemperature > reference + WATER_OVERTEMP_MARGIN_C;

    const unsigned long now = millis();
    if (airTooHot && (lastAirLimitPrintMs == 0 || now - lastAirLimitPrintMs >= SAFETY_PRINT_INTERVAL_MS))
    {
        Serial.println("ERR:TEMP:AIR_LIMIT;AIR_T_C=" + String(airTemperature, 2) + ";MAX_C=" + String(AIR_TEMP_MAX_C, 1));
        lastAirLimitPrintMs = (now == 0) ? 1 : now;
    }
    if (waterOvertemp && (lastOvertempPrintMs == 0 || now - lastOvertempPrintMs >= SAFETY_PRINT_INTERVAL_MS))
    {
        Serial.println("ERR:TEMP:OVERTEMP;WATER_T_C=" + String(waterTemperature, 2) + ";SP_C=" + String(reference, 2) +
                       ";SRC=" + String(getWaterTemperatureSourceName()));
        lastOvertempPrintMs = (now == 0) ? 1 : now;
    }

    if (heaterState &&
        isHeaterPermitted(bioreactorState, cleaningCycle, temperatureDataSafe, isConditionTestActive() || isHeatTestActive()) &&
        belowTemperatureSetpoint &&
        !airTooHot)
        heater.setLevel(temperatureController.getHeaterPower());
    else
    {
        heater.setLevel(OFF);
        temperatureController.reset();
    }
}

/** @brief Water and air temperatures valid: required to heat the detergent. */
bool isCleaningTemperatureSafe()
{
    // Water temperature from the selected source (Atlas or VisiFerm, see water_temperature.h)
    return isWaterTemperatureValid() &&
           isAirTemperatureValid() &&
           isfinite(sht40.getLastTemperature());
}

// ---------------------------------------------------------------------------- sensor validity
// Same rules as the ENV / SENSORS lines (used by the alarm monitor and the LEDs).

/** @brief SHT40 answered correctly in the last 3 s. */
bool isAirTemperatureValid()
{
    return airTemperatureStatus == SHT40_STATUS_OK &&
           lastValidAirTemperatureTime != 0 &&
           millis() - lastValidAirTemperatureTime <= 3 * TEMPERATURE_CONTROLLER_UPDATE_INTERVAL;
}

/** @brief Atlas pH reading OK and less than 15 s old. */
bool isPhReadingValid()
{
    const unsigned long phAgeMs = pHSensor.getAgeMs();
    return pHSensor.getStatus() == ATLAS_STATUS_OK &&
           phAgeMs != 0xFFFFFFFFUL &&
           phAgeMs <= 15000UL;
}

bool isDoReadingValid()
{
    // WAITING_RESPONSE is a normal transient state between two polls: the age check
    // (5 s max) is what detects a sensor that really stopped answering.
    const uint32_t doLastReadMs = dissolvedOxygenSensor.getLastReadMs();
    const eVisiFermStatus doStatus = dissolvedOxygenSensor.getStatus();
    return (doStatus == VISIFERM_STATUS_OK || doStatus == VISIFERM_STATUS_WAITING_RESPONSE) &&
           doLastReadMs != 0 &&
           millis() - doLastReadMs <= 5000UL;
}

/** @brief DFRobot O2 sensor of the pressure chamber OK. */
bool isChamberO2Valid()
{
    return o2Sensor.getStatus() == O2_SENSOR_STATUS_OK && isfinite(o2Sensor.getO2());
}

/** @brief GMP251 CO2 sensor of the pressure chamber OK. */
bool isChamberCO2Valid()
{
    return co2Sensor.getStatus() == GMP_251_STATUS_OK && isfinite(co2Sensor.getCO2());
}

/**
 * @brief Determine if the pressure chamber needs to be pressurized and regulated.
 * @param state  State of the pressure chamber. (ON/OFF)
 */
void setPressureChamberState(bool state)
{
    pressureChamber.setPressureChamberState(state);
}

/** @brief true if another gas was tested before and the purge has not been confirmed (FLOW_TEST=PURGE_DONE). */
bool isPressureChamberFlowTestPurgeRequired(eValves valve)
{
    return flowCalibrationHasRunGas &&
           valve != flowCalibrationLastValve &&
           !flowCalibrationPurgeConfirmed;
}

/**
 * @brief FLOW_TEST=START_O2 / START_CO2: start the calibration of one gas (TEST state only), manual
 * mode: the operator sends FLOW_TEST=NEXT between two pulses. false if refused.
 */
bool startPressureChamberFlowTest(eValves valve)
{
    if (bioreactorState != eBioreactorState::TEST ||
        flowCalibrationActive ||
        (valve != O2 && valve != CO2) ||
        isPressureChamberFlowTestPurgeRequired(valve))
        return false;

    flowCalibrationMode = true;
    flowCalibrationActive = true;
    flowCalibrationWaitingForNext = false;
    flowCalibrationAuto = false; // manual by default, see startPressureChamberFlowTestAuto()
    flowCalibrationHasRunGas = true;
    flowCalibrationPurgeConfirmed = false;
    flowCalibrationLastValve = valve;
    flowCalibrationValve = valve;
    flowCalibrationTrialIndex = 0;
    flowCalibrationPulsePendingStart = false;
    flowCalibrationRepetition = 0;
    flowCalibrationPhase = FlowCalibrationPhase::BASELINE;
    flowCalibrationBaselineSampleCount = 0;
    flowCalibrationNextSampleMs = 0;
    flowCalibrationPulseStartMs = 0;
    flowCalibrationPhaseStartMs = 0;
    clearFlowCalibrationResponseWindow();
    resetFlowCalibrationFit();
    Serial.println("FLOW_TEST;STATUS=STARTED;GAS=" + String(valve == O2 ? "O2" : "CO2") +
                   ";DURATIONS_MS=175,200,225;REPETITIONS=2");
    Serial.println("FLOW_TEST;CHECK_BEFORE_START=VERIFY_SUPPLY_PRESSURE;P_APPROV_MODEL_PSI=30");
    Serial.println("FLOW_TEST;BASELINE_START;SAMPLES=15;INTERVAL_MS=1000");
    return true;
}

/**
 * @brief Same as startPressureChamberFlowTest(), but the pulses follow each other without
 * FLOW_TEST=NEXT (pause of FLOW_CALIBRATION_AUTO_PAUSE_MS, then the usual 15 s baseline).
 * The purge between two different gases still has to be confirmed (FLOW_TEST=PURGE_DONE).
 */
bool startPressureChamberFlowTestAuto(eValves valve)
{
    if (!startPressureChamberFlowTest(valve))
        return false;
    flowCalibrationAuto = true;
    Serial.println("FLOW_TEST;MODE=AUTO;PAUSE_BETWEEN_PULSES_S=" + String(FLOW_CALIBRATION_AUTO_PAUSE_MS / 1000UL));
    return true;
}

/** @brief FLOW_TEST=STOP: stop the pulses; the bioreactor stays in flow test mode (pumps off) until it leaves TEST. */
void stopPressureChamberFlowTest()
{
    flowCalibrationMode = true;
    flowCalibrationActive = false;
    flowCalibrationWaitingForNext = false;
    flowCalibrationAuto = false;
    flowCalibrationPulsePendingStart = false;
    flowCalibrationBaselineSampleCount = 0;
    clearFlowCalibrationResponseWindow();
    writeFlowCalibrationValveStatus("STOP");
}

/** @brief A flow test was started since the bioreactor entered TEST: pumps / heater off, valves driven by the test. */
bool isPressureChamberFlowTestMode()
{
    return flowCalibrationMode;
}

bool isPressureChamberFlowTestActive()
{
    return flowCalibrationActive;
}

bool isPressureChamberFlowTestWaitingForNext()
{
    return flowCalibrationWaitingForNext;
}

/** @brief FLOW_TEST=NEXT (or AUTO mode after the pause): start the baseline of the next pulse. */
bool advancePressureChamberFlowTest()
{
    if (!flowCalibrationActive || !flowCalibrationWaitingForNext)
        return false;

    flowCalibrationWaitingForNext = false;
    flowCalibrationPhase = FlowCalibrationPhase::BASELINE;
    flowCalibrationBaselineSampleCount = 0;
    flowCalibrationNextSampleMs = 0;
    clearFlowCalibrationResponseWindow();
    Serial.println("FLOW_TEST;ADVANCE_CONFIRMED;BASELINE_START;SAMPLES=15;INTERVAL_MS=1000");
    return true;
}

/** @brief FLOW_TEST=PURGE_DONE: the chamber was purged, the other gas may be tested. */
bool confirmPressureChamberFlowTestPurge()
{
    if (!flowCalibrationMode || flowCalibrationActive || !flowCalibrationHasRunGas)
        return false;

    flowCalibrationPurgeConfirmed = true;
    Serial.println("FLOW_TEST;PURGE_CONFIRMED;NEXT_GAS_MAY_START");
    return true;
}

/** @brief Leave the flow test mode (state change): everything reset, chamber valves closed. */
void resetPressureChamberFlowTest()
{
    const bool wasInFlowTestMode = flowCalibrationMode;
    flowCalibrationMode = false;
    flowCalibrationActive = false;
    flowCalibrationWaitingForNext = false;
    flowCalibrationAuto = false;
    flowCalibrationPulsePendingStart = false;
    flowCalibrationHasRunGas = false;
    flowCalibrationPurgeConfirmed = false;
    flowCalibrationBaselineSampleCount = 0;
    clearFlowCalibrationResponseWindow();
    if (wasInFlowTestMode && !setPressureChamberValvesState(OFF, OFF, OFF, OFF))
        Serial.println("ERR:FLOW_TEST:FAILED_TO_CLOSE_VALVES");
}

/**
 * @brief Update the temperature controller. Must be called in the main loop.
 */
void updateTemperatureController()
{
    if (millis() - lastTemperatureControllerTime > TEMPERATURE_CONTROLLER_UPDATE_INTERVAL)
    {
        lastTemperatureControllerTime = millis();
        float airTemperature = 0;
        airTemperatureStatus = sht40.getData(&airTemperature);
        if (airTemperatureStatus == SHT40_STATUS_OK)
            lastValidAirTemperatureTime = millis();
        updateWaterTemperature(); // selects Atlas or VisiFerm (see water_temperature.h)
        float waterTemperature = getWaterTemperature();

        if (airTemperatureStatus == SHT40_STATUS_OK &&
            isWaterTemperatureValid() &&
            isfinite(airTemperature) &&
            isfinite(waterTemperature))
        {
            temperatureController.update(waterTemperature, airTemperature);
            setHeatersState(ON);
        }
        else
        {
            temperatureController.reset();
            setHeatersState(OFF);
        }
    }

    heater.update();
}

/**
 * @brief Update the pressure chamber controller. Must be called in the main loop.
 *
 * Flow test mode: the valves follow the calibration (see the FLOW_TEST section above).
 * Otherwise: one decision of PressureChamberController every 60 s (GMP251 response time), with a
 * CHAMBER_VALVES line, and at every loop the 4 gas valves are written: O2 / CO2 / air of the
 * chamber (pulses timed by the controller) and CO2 of the enclosure (co2Controller).
 */
void updatePressureChamberController()
{
    if (flowCalibrationMode)
    {
        bool o2ValveOpen = false;
        bool co2ValveOpen = false;
        updatePressureChamberFlowTest(o2ValveOpen, co2ValveOpen);
        const bool outputsWritten = setPressureChamberValvesState(o2ValveOpen, co2ValveOpen, OFF, OFF);

        if (!outputsWritten)
        {
            abortPressureChamberFlowTest("OUTPUT_FAILURE");
        }
        else if (flowCalibrationPulsePendingStart)
        {
            startNextFlowCalibrationPulse();
        }

        co2Sensor.update();
        return;
    }

    bool controllerUpdated = false;
    if (millis() - lastPressureChamberControllerTime > PRESSURE_CHAMBER_CONTROLLER_UPDATE_INTERVAL)
    {
        lastPressureChamberControllerTime = millis();
        float o2Concentration = o2Sensor.getO2();
        float co2Concentration = co2Sensor.getCO2();
        float pressure = 7.5 * 6895; // 7.5 psi to Pa // TODO: get this value from the sensor

        if (o2Sensor.getStatus() == O2_SENSOR_STATUS_OK)
            pressureChamber.update(o2Concentration, co2Concentration, pressure);
        else
            pressureChamber.update(NAN, co2Concentration, pressure);

        controllerUpdated = true;
    }

    const bool o2ValveOpen = pressureChamber.getValveState(O2);
    const bool co2ValveOpen = pressureChamber.getValveState(CO2);
    const bool airValveOpen = pressureChamber.getValveState(AIR);
    const bool outputsWritten = setPressureChamberValvesState(o2ValveOpen,
                                                              co2ValveOpen,
                                                              airValveOpen,
                                                              co2Controller.getValveState());

    if (controllerUpdated)
    {
        Serial.println(
            "CHAMBER_VALVES;O2=" + String(o2ValveOpen ? "OPEN" : "CLOSED") +
            ";O2_MS=" + String(pressureChamber.getValveOpenDurationMs(O2)) +
            ";CO2=" + String(co2ValveOpen ? "OPEN" : "CLOSED") +
            ";CO2_MS=" + String(pressureChamber.getValveOpenDurationMs(CO2)) +
            ";AIR=" + String(airValveOpen ? "OPEN" : "CLOSED") +
            ";AIR_MS=" + String(pressureChamber.getValveOpenDurationMs(AIR)) +
            ";OUTPUTS=" + String(outputsWritten ? "OK" : "ERROR"));
    }

    co2Sensor.update();
}

/**
 * @brief Print all relevant information to the Serial monitor.
 *
 * @note All prints of the code should be done in this function to keep the Serial output organized.
 */
void printBioreactorStateToSerial()
{
    if (millis() - lastPrintTime > PRINT_UPDATE_INTERVAL)
    {
        const float o2Concentration = o2Sensor.getO2();
        const float co2Concentration = co2Sensor.getCO2();
        const unsigned long now = millis();
        const unsigned long phAgeMs = pHSensor.getAgeMs();
        const uint32_t doLastReadMs = dissolvedOxygenSensor.getLastReadMs();
        const unsigned long doAgeMs = doLastReadMs == 0 ? 0xFFFFFFFFUL : now - doLastReadMs;
        const bool phValid = isPhReadingValid();
        const bool doValid = isDoReadingValid();

        Serial.print("SENSORS;PH=");
        Serial.print(pHSensor.getPH(), 2);
        Serial.print(";PH_STATUS=");
        Serial.print(static_cast<int>(pHSensor.getStatus()));
        Serial.print(";PH_VALID=");
        Serial.print(phValid ? "1" : "0");
        Serial.print(";PH_AGE_MS=");
        Serial.print(phAgeMs);
        Serial.print(";DO=");
        Serial.print(dissolvedOxygenSensor.getOxygen(), 2);
        Serial.print(";DO_TEMP_C=");
        Serial.print(dissolvedOxygenSensor.getTemperature(), 2);
        Serial.print(";DO_STATUS=");
        Serial.print(static_cast<int>(dissolvedOxygenSensor.getStatus()));
        Serial.print(";DO_VALID=");
        Serial.print(doValid ? "1" : "0");
        Serial.print(";DO_AGE_MS=");
        Serial.print(doAgeMs);
        Serial.print(";DO_CAL=");
        Serial.print(VisiFermRS485::calStateToText(dissolvedOxygenSensor.getCalState()));
        Serial.print(";DO_FLAGS=");
        Serial.println(dissolvedOxygenSensor.getMeasurementFlags());

        // Environment / chamber line (machine readable, parsed by the front)
        // Water temperature = selected source (Atlas or VisiFerm), Atlas raw value printed separately
        const float waterTemperature = getWaterTemperature();
        const bool waterTempValid = isWaterTemperatureValid();
        const bool airValid = isAirTemperatureValid();
        const bool chamberO2Valid = isChamberO2Valid();
        const bool chamberCO2Valid = isChamberCO2Valid();

        Serial.print("ENV;STATE=");
        Serial.print(static_cast<int>(bioreactorState));
        Serial.print(";WATER_T_C=");
        Serial.print(waterTemperature, 2);
        Serial.print(";WATER_T_VALID=");
        Serial.print(waterTempValid ? "1" : "0");
        Serial.print(";WATER_T_SRC=");
        Serial.print(getWaterTemperatureSourceName());
        Serial.print(";ATLAS_T_C=");
        Serial.print(tempSensor.getTemperatureC(), 2);
        Serial.print(";WATER_T_SP_C=");
        Serial.print(String(temperatureController.getReferenceTemperature()));
        Serial.print(";WATER_T_TOL_C=");
        Serial.print(getWaterTemperatureTolerance(), 2);
        Serial.print(";HEATER_PCT=");
        Serial.print(String(temperatureController.getHeaterPower()));
        Serial.print(";AIR_T_C=");
        Serial.print(sht40.getLastTemperature(), 2);
        Serial.print(";AIR_RH=");
        Serial.print(sht40.getLastHumidity(), 1);
        Serial.print(";AIR_VALID=");
        Serial.print(airValid ? "1" : "0");
        Serial.print(";CH_CO2_PPM=");
        Serial.print(co2Concentration, 0);
        Serial.print(";CH_CO2_SP_PPM=");
        Serial.print(String(pressureChamber.getCO2Reference()));
        Serial.print(";CH_CO2_TOL_PPM=");
        Serial.print(pressureChamber.getCO2Tolerance(), 0);
        Serial.print(";CH_CO2_BASE_SP_PPM=");
        Serial.print(pressureChamber.getCO2BaseReference(), 0);
        Serial.print(";CO2_PH_TRIM_PPM=");
        Serial.print(pressureChamber.getCO2Trim(), 0);
        Serial.print(";CH_CO2_VALID=");
        Serial.print(chamberCO2Valid ? "1" : "0");
        Serial.print(";CH_O2_PCT=");
        Serial.print(o2Concentration, 2);
        Serial.print(";CH_O2_SP_PCT=");
        Serial.print(String(pressureChamber.getO2Reference()));
        Serial.print(";CH_O2_TOL_PCT=");
        Serial.print(pressureChamber.getO2Tolerance(), 1);
        Serial.print(";CH_O2_VALID=");
        Serial.print(chamberO2Valid ? "1" : "0");
        Serial.print(";BIO_AIR_CO2_PCT=");
        Serial.print(CO2_Value, 2);
        Serial.print(";BIO_AIR_CO2_SP_PCT=");
        Serial.print(co2Controller.getReferenceLevel(), 2);
        Serial.print(";BIO_AIR_CO2_VALID=");
        Serial.print(co2Controller.isReadingValid() ? "1" : "0");
        Serial.print(";BIO_AIR_CO2_OPEN_S=");
        Serial.print(co2Controller.getTotalOpenMs() / 1000UL);
        Serial.print(";DOOR_OPEN=");
        Serial.print(limitSwitch.getDoorState() ? "1" : "0");
        Serial.print(";TEST_COND_STEP=");
        Serial.print(getConditionTestStep());
        Serial.print(";HEAT_TEST_STEP=");
        Serial.print(getHeatTestStep());
        Serial.print(";RUN_CIRC_PUMP=");
        Serial.print(runPumpSpeeds.circulation, 0);
        Serial.print(";RUN_CULTURE_PUMP_1=");
        Serial.print(runPumpSpeeds.culture1, 0);
        Serial.print(";RUN_CULTURE_PUMP_2=");
        Serial.print(runPumpSpeeds.culture2, 0);
        Serial.print(";PH_MIN=");
        Serial.print(getPhMin(), 2);
        Serial.print(";PH_MAX=");
        Serial.print(getPhMax(), 2);
        Serial.print(";PH_CO2=");
        Serial.print(isPhCO2RegulationEnabled() ? "1" : "0");
        Serial.print(";");
        Serial.println(getAlarmFields()); // ALARMS=...;WARNINGS=... (NONE if empty)

        Serial.println("> Bioreactor State: " + String(static_cast<int>(bioreactorState)));
        // Serial.println("> Water Temperature (°C): " + String(tempSensor.getTemperatureC()));
        // Serial.println("> Air Temperature (°C): " + String(sht40.getLastTemperature()));
        // Serial.println("> Air Humidity (%RH): " + String(sht40.getLastHumidity()));
        Serial.println("> Heater Power (%): " + String(temperatureController.getHeaterPower()));
        Serial.println("> CO2 Concentration (ppm): " + String(co2Concentration));
        Serial.println("> CO2 Reference (ppm): " + String(pressureChamber.getCO2BaseReference())); // base setpoint (front Settings)
        Serial.println("> CO2 pH trim (ppm): " + String(pressureChamber.getCO2Trim()) +
                       " -> applied " + String(pressureChamber.getCO2Reference()));
        Serial.println("> O2 Concentration (%): " + String(o2Concentration));
        Serial.println("> O2 Reference (%): " + String(pressureChamber.getO2Reference()));
        Serial.println("> O2 status: " + String(o2Sensor.getStatus()));
        // Serial.println("> Temperature culture status: " + String(tempSensor.getStatus()));
        Serial.println("> CO2 status: " + String(co2Sensor.getStatus()));
        Serial.println("> DO status: " + String(dissolvedOxygenSensor.getStatus()));
        // Serial.println(">  Water Temperature setpoint (°C): " + String(temperatureController.getReferenceTemperature()));
        Serial.println("> CO2 concentration (%) Bioreactor air: " + String(CO2_Value));

        /* Add more prints here*/

        Serial.println("");
        lastPrintTime = millis();
    }
}

/**
 * @brief Update needed sensors. Must be called in the main loop.
 */
void updateSensors()
{
    dissolvedOxygenSensor.update();
    pHSensor.update();
    tempSensor.update();
}

// ---------------------------------------------------------------------------- LEDs
// The LEDs are driven by the Arduino (Arduino_LED repo) through I2C, see ledI2C.h.

/** @brief Index of the current cleaning step (0..8): PRE_RINSE, DETERGENT, RINSE x APPROV, CIRCULATION, RETURN. */
static int cleaningStepIndex()
{
    int cycle = -1;
    switch (cleaningCycle)
    {
    case eCleaningCycle::PRE_RINSE:
        cycle = 0;
        break;
    case eCleaningCycle::DETERGENT:
        cycle = 1;
        break;
    case eCleaningCycle::RINSE:
        cycle = 2;
        break;
    default:
        return -1;
    }
    switch (bioreactorState)
    {
    case eBioreactorState::CLEANING_APPROV:
        return cycle * 3;
    case eBioreactorState::CLEANING_CIRCULATION:
        return cycle * 3 + 1;
    case eBioreactorState::CLEANING_RETURN:
        return cycle * 3 + 2;
    default:
        return -1;
    }
}

/** @brief Progress 0..100 shown by the LEDs, or LED_NO_PROGRESS. */
static uint8_t computeLedProgress(eLedMode mode)
{
    const auto percent = [](unsigned int done, unsigned int total) -> uint8_t
    {
        if (total == 0)
            return LED_NO_PROGRESS;
        const unsigned int value = done * 100U / total;
        return static_cast<uint8_t>(value > 100U ? 100U : value);
    };

    if (mode == eLedMode::TEST)
    {
        // Step k of n -> k/n of the strip lit (step 3/9 -> one third).
        if (isConditionTestActive())
            return percent(getConditionTestStep(), TEST_CONDITION_COUNT);
        if (isHeatTestActive())
            return percent(getHeatTestStep(), HEAT_TEST_STEP_COUNT);
        return LED_NO_PROGRESS;
    }
    if (mode == eLedMode::CLEANING)
    {
        const int step = cleaningStepIndex();
        return step < 0 ? LED_NO_PROGRESS : percent(step + 1, 9);
    }
    if (mode == eLedMode::CLEANING_WAIT)
    {
        // Steps already done: 0 before the pre-rinse, 3 before the detergent, 6 before the rinse.
        if (bioreactorState == eBioreactorState::CLEANING_WAITING_DETERGENT)
            return percent(3, 9);
        return percent(cleaningCycle == eCleaningCycle::DETERGENT ? 6 : 0, 9);
    }
    return LED_NO_PROGRESS;
}

/** @brief LED pattern for the current state (see the table of arduino_led/README.md). */
static eLedMode computeLedMode()
{
    switch (bioreactorState)
    {
    case eBioreactorState::RUN:
        return eLedMode::RUN;
    case eBioreactorState::APPROV:
    case eBioreactorState::PREPARE:
    case eBioreactorState::MEDIA_CHANGE_TRASH:
    case eBioreactorState::MEDIA_CHANGE_APPROV:
        return eLedMode::PROCESS;
    case eBioreactorState::TEST:
        return eLedMode::TEST;
    case eBioreactorState::CLEANING_APPROV:
    case eBioreactorState::CLEANING_CIRCULATION:
    case eBioreactorState::CLEANING_RETURN:
        return eLedMode::CLEANING;
    case eBioreactorState::CLEANING_WAITING_WATER:
    case eBioreactorState::CLEANING_WAITING_DETERGENT:
        return eLedMode::CLEANING_WAIT;
    case eBioreactorState::ASSEMBLY:
        return eLedMode::ASSEMBLY;
    case eBioreactorState::CELL_RETURN:
    case eBioreactorState::TRASH:
        return eLedMode::END;
    case eBioreactorState::IDLE:
    default:
        return eLedMode::IDLE;
    }
}

/**
 * @brief Update the LEDs. Must be called in the main loop, after updateAlarmMonitor().
 *
 * Sent at each change (fast response) and at least every LED_UPDATE_INTERVAL (the Arduino shows a
 * "link lost" pattern if it receives nothing for a few seconds).
 */
void updateLEDState()
{
    LedStatus status;
    status.doorOpen = limitSwitch.getDoorState();
    status.mode = computeLedMode();
    status.alarmLevel = static_cast<uint8_t>(getAlarmLevel());
    status.progress = computeLedProgress(status.mode);

    if (status != lastLEDStatus || (millis() - lastLEDUpdateTime) > LED_UPDATE_INTERVAL)
    {
        lastLEDStatus = status;
        ledI2C.sendStatus(status);
        lastLEDUpdateTime = millis();
    }
}

/**
 * @brief Update the CO2 controller. Must be called in the main loop.
 */
void updateCO2Controller()
{
    if (millis() - lastCO2UpdateValueTime > 2000)
    {
        CO2_Value = ledI2C.getCO2Value(); // -1 if the I2C read failed
        lastCO2UpdateValueTime = millis();
        if (CO2_Value >= 0.0f)
            lastValidAirCO2Ms = lastCO2UpdateValueTime;
    }
    const unsigned long readingAgeMs = (lastValidAirCO2Ms == 0) ? ULONG_MAX : millis() - lastValidAirCO2Ms;
    co2Controller.update(CO2_Value, readingAgeMs, isAirCO2RegulatedState());
}