#ifndef CO2_CONTROLLER_H
#define CO2_CONTROLLER_H

#include <Arduino.h>

/**
 * @class CO2Controller
 * @brief CO2 of the bioreactor ENCLOSURE (air around the culture, outside the pressure chamber).
 *
 * The CO2 is measured by the Senseair S8 wired to the LED Arduino and read over I2C (value in %,
 * see ledI2C.h). The CO2_ATM valve (IO expander output 3) injects CO2 in the enclosure by short
 * pulses, one every PULSE_PERIOD_MS at most:
 *
 *   reading < setpoint - FAR_BELOW_PCT          long pulse (LONG_PULSE_MS)
 *   reading < setpoint - DEAD_ZONE_PCT          pulse proportional to the error, from
 *                                               SHORT_PULSE_MS (near the setpoint) to LONG_PULSE_MS
 *   reading >= setpoint - DEAD_ZONE_PCT         valve closed (the CO2 decreases by itself)
 *
 * The valve stays closed when:
 *   - the regulation is not enabled (only in RUN and during a TEST_COND sequence, see
 *     updateCO2Controller() in bioreactor_controller.cpp);
 *   - the setpoint is 0 % (no injection, e.g. Phase 3 conditions at 0 %);
 *   - the reading is invalid (I2C error -> -1, out of 0..MAX_VALID_PCT, or older than
 *     MAX_READING_AGE_MS);
 *   - a fault is latched: the valve has been pulsing at full power (more than FAR_BELOW_PCT under
 *     the setpoint) for NO_RISE_TIMEOUT_MS without the reading rising by NO_RISE_MIN_PCT (empty
 *     bottle, gas not connected, sensor saturated or stuck).
 *     The fault is cleared by a new setpoint (AIR_CO2=...) or a reboot.
 */
class CO2Controller
{
public:
    CO2Controller();

    /** @brief Enclosure CO2 setpoint in % (0 = no injection). Clamped to 0..MAX_SETPOINT_PCT. Clears a fault. */
    void setReferenceLevel(float referencePct);
    float getReferenceLevel() const { return this->co2Ref; }

    /**
     * @brief Run the regulation. Call at every loop.
     * @param co2Pct      last enclosure CO2 reading (%), negative if the I2C read failed
     * @param readingAgeMs age of that reading
     * @param enabled     true if the current state regulates the enclosure CO2
     */
    void update(float co2Pct, unsigned long readingAgeMs, bool enabled);

    bool getValveState() const { return this->isCO2ValveOpen; }
    bool isReadingValid() const { return this->readingValid; }
    bool isFaulted() const { return this->faulted; }
    /** @brief Total time the valve has been open since boot (ms), to follow the gas used. */
    unsigned long getTotalOpenMs() const { return this->totalOpenMs; }
    /** @brief "AIR_CO2_SP_PCT=..;AIR_CO2_PCT=..;VALID=..;ENABLED=..;VALVE=..;FAULT=..;OPEN_MS=.." */
    String getStatusFields() const;

    static constexpr float MAX_SETPOINT_PCT = 8.0f;
    static constexpr float MAX_VALID_PCT = 10.0f;

private:
    void closeValve(unsigned long now);
    void resetNoRiseWindow(unsigned long now, float co2Pct);

    static constexpr float DEAD_ZONE_PCT = 0.05f; // valve closed from setpoint - 0.05 %
    static constexpr float FAR_BELOW_PCT = 0.5f;  // long pulses below setpoint - 0.5 %
    static constexpr unsigned long LONG_PULSE_MS = 500;
    static constexpr unsigned long SHORT_PULSE_MS = 150;
    static constexpr unsigned long PULSE_PERIOD_MS = 10000; // S8 refreshed every ~3 s, 2 min response time
    static constexpr unsigned long MAX_READING_AGE_MS = 10000;
    static constexpr unsigned long NO_RISE_TIMEOUT_MS = 30UL * 60000UL; // 30 min
    static constexpr float NO_RISE_MIN_PCT = 0.1f;

    float co2Ref = 0.0f;
    float lastReadingPct = -1.0f;
    bool enabled = false;
    bool readingValid = false;
    bool isCO2ValveOpen = false;
    bool faulted = false;

    unsigned long pulseStartMs = 0;
    unsigned long pulseLengthMs = 0;
    bool pulseStarted = false;
    unsigned long totalOpenMs = 0;

    bool injecting = false; // last decision asked for CO2
    unsigned long noRiseStartMs = 0;
    float noRiseStartPct = 0.0f;
};

#endif