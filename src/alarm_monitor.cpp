// Alarms and warnings of the bioreactor: list, levels and delays in alarm_monitor.h.
#include "alarm_monitor.h"
#include "main.h"
#include "water_temperature.h"
#include "ph_co2_regulation.h"
#include "test_conditions.h"
#include "heat_test.h"
#include <math.h>

static constexpr unsigned long ALARM_UPDATE_INTERVAL_MS = 1000UL;
static constexpr unsigned long ALARM_CLEAR_DELAY_MS = 30000UL; // condition false for 30 s -> cleared
static constexpr unsigned long IO_FAILURE_HOLD_MS = 60000UL;   // IO_OUTPUT_FAILURE stays 1 min after the last failure

/** One rule = one code; the condition is evaluated every second by evaluateConditions(). */
struct AlarmRule
{
    const char *code;
    eAlarmLevel level;
    unsigned long delayMs; // condition true for this long -> active
    bool conditionTrue;
    unsigned long trueSinceMs;
    unsigned long falseSinceMs;
    bool active;
};

enum AlarmIndex : uint8_t
{
    WATER_OVERTEMP = 0,
    AIR_OVERTEMP,
    TEMP_SENSOR_INVALID,
    GAS_SENSOR_INVALID,
    WATER_T_RANGE,
    PH_RANGE,
    PH_INVALID,
    DO_INVALID,
    CO2_RANGE,
    O2_RANGE,
    IO_OUTPUT_FAILURE,
    AIR_CO2_FAULT,
    RULE_COUNT
};

// Same order as AlarmIndex. Columns: code, level, delay before activation, then runtime state.
// To add a rule: new AlarmIndex entry, new line here, its condition in evaluateConditions(), and
// its message in the front (AlarmBanner.vue + fr.js) and in the demo simulator.
static AlarmRule rules[RULE_COUNT] = {
    {"WATER_OVERTEMP", eAlarmLevel::ALARM, 60000UL, false, 0, 0, false},
    {"AIR_OVERTEMP", eAlarmLevel::ALARM, 10000UL, false, 0, 0, false},
    {"TEMP_SENSOR_INVALID", eAlarmLevel::ALARM, 60000UL, false, 0, 0, false},
    {"GAS_SENSOR_INVALID", eAlarmLevel::ALARM, 60000UL, false, 0, 0, false},
    {"WATER_T_RANGE", eAlarmLevel::WARNING, 10UL * 60000UL, false, 0, 0, false},
    {"PH_RANGE", eAlarmLevel::WARNING, 10UL * 60000UL, false, 0, 0, false},
    {"PH_INVALID", eAlarmLevel::WARNING, 2UL * 60000UL, false, 0, 0, false},
    {"DO_INVALID", eAlarmLevel::WARNING, 2UL * 60000UL, false, 0, 0, false},
    {"CO2_RANGE", eAlarmLevel::WARNING, 60UL * 60000UL, false, 0, 0, false},
    {"O2_RANGE", eAlarmLevel::WARNING, 60UL * 60000UL, false, 0, 0, false},
    {"IO_OUTPUT_FAILURE", eAlarmLevel::WARNING, 0UL, false, 0, 0, false},
    {"AIR_CO2_FAULT", eAlarmLevel::WARNING, 0UL, false, 0, 0, false},
};

// CLEANING_ERROR is not a rule: it is latched by failCleaningSequence() and only cleared by
// ALARM=ACK or a new cleaning command.
static bool cleaningErrorLatched = false;
static String cleaningErrorReason;
static unsigned long lastOutputFailureMs = 0;
static unsigned long lastUpdateMs = 0;

static const char *levelName(eAlarmLevel level)
{
    return level == eAlarmLevel::ALARM ? "ALARM" : "WARNING";
}

/** @brief States in which the heater may run (overtemperature is meaningful). */
static bool isHeatingState(eBioreactorState state)
{
    switch (state)
    {
    case eBioreactorState::IDLE:
    case eBioreactorState::ASSEMBLY:
    case eBioreactorState::CELL_RETURN:
    case eBioreactorState::TRASH:
        return false;
    default:
        return true;
    }
}

/** @brief States in which the medium must be kept warm (a missing temperature stops the heater). */
static bool isTemperatureRequiredState(eBioreactorState state)
{
    if (state == eBioreactorState::TEST)
        return isConditionTestActive() || isHeatTestActive();
    return state == eBioreactorState::RUN ||
           state == eBioreactorState::PREPARE ||
           state == eBioreactorState::MEDIA_CHANGE_APPROV;
}

/** @brief States in which the chamber gases are regulated. */
static bool isGasRegulatedState(eBioreactorState state)
{
    if (state == eBioreactorState::TEST)
        return isConditionTestActive();
    return state == eBioreactorState::RUN;
}

/** @brief |value - setpoint| > tolerance, false if one of them is not a number (no reading). */
static bool outsideBand(float value, float setpoint, float tolerance)
{
    return isfinite(value) && isfinite(setpoint) && isfinite(tolerance) &&
           fabsf(value - setpoint) > tolerance;
}

/** @brief Instantaneous condition of every rule (before the activation delay / clear delay). */
static void evaluateConditions(bool conditions[RULE_COUNT], unsigned long now)
{
    const eBioreactorState state = bioreactorState;
    const bool run = state == eBioreactorState::RUN;

    const bool waterValid = isWaterTemperatureValid();
    const float water = getWaterTemperature();
    const float waterSetpoint = temperatureController.getReferenceTemperature();
    const bool airValid = isAirTemperatureValid();
    const float air = sht40.getLastTemperature();

    conditions[WATER_OVERTEMP] = isHeatingState(state) && waterValid && isfinite(water) &&
                                 water > waterSetpoint + WATER_OVERTEMP_MARGIN_C;
    conditions[AIR_OVERTEMP] = airValid && isfinite(air) && air > AIR_TEMP_MAX_C;
    conditions[TEMP_SENSOR_INVALID] = isTemperatureRequiredState(state) && !isCleaningTemperatureSafe();
    conditions[GAS_SENSOR_INVALID] = isGasRegulatedState(state) && (!isChamberO2Valid() || !isChamberCO2Valid());

    conditions[WATER_T_RANGE] = run && waterValid &&
                                outsideBand(water, waterSetpoint, getWaterTemperatureTolerance());

    const bool phValid = isPhReadingValid();
    const float ph = pHSensor.getPH();
    conditions[PH_RANGE] = run && phValid && isfinite(ph) && (ph < getPhMin() || ph > getPhMax());
    conditions[PH_INVALID] = run && !phValid;
    conditions[DO_INVALID] = run && !isDoReadingValid();

    conditions[CO2_RANGE] = run && isChamberCO2Valid() &&
                            outsideBand(co2Sensor.getCO2(), pressureChamber.getCO2Reference(),
                                        pressureChamber.getCO2Tolerance());
    conditions[O2_RANGE] = run && isChamberO2Valid() &&
                           outsideBand(o2Sensor.getO2(), pressureChamber.getO2Reference(),
                                       pressureChamber.getO2Tolerance());

    conditions[IO_OUTPUT_FAILURE] = lastOutputFailureMs != 0 && now - lastOutputFailureMs < IO_FAILURE_HOLD_MS;

    // Enclosure CO2: injection stopped because the reading did not rise (see co2_controller.h)
    conditions[AIR_CO2_FAULT] = co2Controller.isFaulted();
}

/**
 * @brief Every second: evaluate the conditions, activate a rule whose condition has been true for
 * its delay (EVENT:ALARM:ON), clear it when the condition has been false for 30 s (EVENT:ALARM:OFF).
 */
void updateAlarmMonitor()
{
    const unsigned long now = millis();
    if (lastUpdateMs != 0 && now - lastUpdateMs < ALARM_UPDATE_INTERVAL_MS)
        return;
    lastUpdateMs = (now == 0) ? 1 : now;

    bool conditions[RULE_COUNT] = {};
    evaluateConditions(conditions, now);

    for (uint8_t i = 0; i < RULE_COUNT; i++)
    {
        AlarmRule &rule = rules[i];
        if (conditions[i])
        {
            if (!rule.conditionTrue)
            {
                rule.conditionTrue = true;
                rule.trueSinceMs = now;
            }
            if (!rule.active && now - rule.trueSinceMs >= rule.delayMs)
            {
                rule.active = true;
                Serial.println("EVENT:ALARM:ON;CODE=" + String(rule.code) + ";LEVEL=" + levelName(rule.level));
            }
        }
        else
        {
            if (rule.conditionTrue)
            {
                rule.conditionTrue = false;
                rule.falseSinceMs = now;
            }
            if (rule.active && now - rule.falseSinceMs >= ALARM_CLEAR_DELAY_MS)
            {
                rule.active = false;
                Serial.println("EVENT:ALARM:OFF;CODE=" + String(rule.code) + ";LEVEL=" + levelName(rule.level));
            }
        }
    }
}

/** @brief Highest active level (sent to the LED Arduino). */
eAlarmLevel getAlarmLevel()
{
    eAlarmLevel level = cleaningErrorLatched ? eAlarmLevel::ALARM : eAlarmLevel::NONE;
    for (uint8_t i = 0; i < RULE_COUNT; i++)
    {
        if (rules[i].active && static_cast<uint8_t>(rules[i].level) > static_cast<uint8_t>(level))
            level = rules[i].level;
    }
    return level;
}

/** @brief Comma-separated active codes of one level, "NONE" if there is none. */
static String codesForLevel(eAlarmLevel level)
{
    String codes;
    if (level == eAlarmLevel::ALARM && cleaningErrorLatched)
        codes = "CLEANING_ERROR";
    for (uint8_t i = 0; i < RULE_COUNT; i++)
    {
        if (!rules[i].active || rules[i].level != level)
            continue;
        if (codes.length() > 0)
            codes += ",";
        codes += rules[i].code;
    }
    return codes.length() > 0 ? codes : String("NONE");
}

/** @brief "ALARMS=..;WARNINGS=.." for the ENV line and ALARM=STATUS. */
String getAlarmFields()
{
    return "ALARMS=" + codesForLevel(eAlarmLevel::ALARM) + ";WARNINGS=" + codesForLevel(eAlarmLevel::WARNING);
}

/** @brief Latch CLEANING_ERROR (called by failCleaningSequence). */
void latchCleaningErrorAlarm(const char *reason)
{
    cleaningErrorReason = reason != nullptr ? reason : "UNKNOWN";
    if (!cleaningErrorLatched)
    {
        cleaningErrorLatched = true;
        Serial.println("EVENT:ALARM:ON;CODE=CLEANING_ERROR;LEVEL=ALARM;REASON=" + cleaningErrorReason);
    }
}

/** @brief ALARM=ACK or new cleaning command: clear CLEANING_ERROR. */
void clearLatchedAlarms()
{
    if (cleaningErrorLatched)
    {
        cleaningErrorLatched = false;
        Serial.println("EVENT:ALARM:OFF;CODE=CLEANING_ERROR;LEVEL=ALARM");
    }
}

/** @brief Called at each output failure: IO_OUTPUT_FAILURE stays active 1 min after the last one. */
void notifyOutputFailureForAlarms()
{
    const unsigned long now = millis();
    lastOutputFailureMs = (now == 0) ? 1 : now;
}