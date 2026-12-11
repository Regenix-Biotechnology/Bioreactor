#ifndef ALARM_MONITOR_H
#define ALARM_MONITOR_H

#include <Arduino.h>

/**
 * Alarm monitor (2026-12-07): turns the sensor readings into alarms and warnings, shown by the
 * front (banner) and by the LEDs (red = alarm, orange = warning).
 *
 * ALARM (something must be done now, culture at risk):
 *   WATER_OVERTEMP       water > setpoint + WATER_OVERTEMP_MARGIN_C for 1 min (heater stuck on, wrong probe...)
 *   AIR_OVERTEMP         enclosure air > AIR_TEMP_MAX_C for 10 s (the heater is already cut)
 *   TEMP_SENSOR_INVALID  water or air temperature invalid for 1 min while heating is needed:
 *                        the heater stays off, the medium cools down
 *   GAS_SENSOR_INVALID   chamber O2 or CO2 reading invalid for 1 min while the chamber is regulated:
 *                        the gas regulation is stopped (valves closed)
 *   CLEANING_ERROR       the cleaning sequence stopped on an error. Latched: stays on until
 *                        ALARM=ACK or the next cleaning command
 *
 * WARNING (in RUN only, something to look at):
 *   WATER_T_RANGE        water outside setpoint ± tolerance for 10 min
 *   PH_RANGE             pH outside PH_MIN..PH_MAX for 10 min
 *   PH_INVALID           pH reading invalid for 2 min
 *   DO_INVALID           DO reading invalid for 2 min
 *   CO2_RANGE            chamber CO2 outside setpoint ± tolerance for 60 min
 *   O2_RANGE             chamber O2 outside setpoint ± tolerance for 60 min
 *   IO_OUTPUT_FAILURE    an output command (I2C expander) failed in the last minute (any state)
 *   AIR_CO2_FAULT        enclosure CO2 injection stopped: no rise of the reading after 30 min of
 *                        pulses (empty bottle, gas not connected, S8 saturated). Cleared by AIR_CO2=
 *                        (any state)
 *
 * A condition is cleared when it has been false for 30 s (no flapping around a limit).
 *
 * Serial:
 *   EVENT:ALARM:ON;CODE=<code>;LEVEL=ALARM|WARNING[;REASON=<reason>]   at each new alarm / warning
 *   EVENT:ALARM:OFF;CODE=<code>;LEVEL=ALARM|WARNING                    when it ends
 *   ENV line: ...;ALARMS=<code,code|NONE>;WARNINGS=<code,code|NONE>
 *   ALARM=STATUS -> STATUS:ALARM;ALARMS=...;WARNINGS=...
 *   ALARM=ACK    -> OK:ALARM=ACK;ALARMS=...;WARNINGS=... (clears the latched alarms)
 */

enum class eAlarmLevel : uint8_t
{
    NONE = 0,
    WARNING = 1,
    ALARM = 2
};

/** @brief Evaluates the alarms (once per second). Must be called in the main loop. */
void updateAlarmMonitor();

/** @brief Highest active level. */
eAlarmLevel getAlarmLevel();

/** @brief "ALARMS=<codes|NONE>;WARNINGS=<codes|NONE>" for the ENV and STATUS lines. */
String getAlarmFields();

/** @brief Latches CLEANING_ERROR (called by failCleaningSequence). */
void latchCleaningErrorAlarm(const char *reason);

/** @brief Clears the latched alarms (ALARM=ACK, new cleaning command). */
void clearLatchedAlarms();

/** @brief Called at each failed output command (raises IO_OUTPUT_FAILURE for 1 min). */
void notifyOutputFailureForAlarms();

#endif // ALARM_MONITOR_H