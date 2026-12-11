#include "co2_controller.h"
#include <math.h>

CO2Controller::CO2Controller()
{
}

/**
 * @brief Set the enclosure CO2 setpoint.
 * @param referencePct Setpoint in % (0 = no injection), clamped to 0..MAX_SETPOINT_PCT.
 *
 * A new setpoint clears a latched fault and restarts the "no rise" supervision.
 */
void CO2Controller::setReferenceLevel(float referencePct)
{
    if (!isfinite(referencePct) || referencePct < 0.0f)
        referencePct = 0.0f;
    if (referencePct > MAX_SETPOINT_PCT)
        referencePct = MAX_SETPOINT_PCT;

    this->co2Ref = referencePct;
    this->faulted = false;
    this->injecting = false;
}

/**
 * @brief Close the valve and add the duration of the pulse to the total open time.
 */
void CO2Controller::closeValve(unsigned long now)
{
    if (this->isCO2ValveOpen)
    {
        this->totalOpenMs += now - this->pulseStartMs;
        this->isCO2ValveOpen = false;
    }
}

/**
 * @brief Restart the supervision window: the reading must rise by NO_RISE_MIN_PCT within
 * NO_RISE_TIMEOUT_MS while the regulation keeps injecting.
 */
void CO2Controller::resetNoRiseWindow(unsigned long now, float co2Pct)
{
    this->noRiseStartMs = now;
    this->noRiseStartPct = co2Pct;
}

/**
 * @brief Regulation of the enclosure CO2 (see the class description). Call at every loop.
 * @param co2Pct       Last enclosure CO2 reading in % (negative if the I2C read failed).
 * @param readingAgeMs Age of this reading in ms.
 * @param enabledNow   true if the current bioreactor state regulates the enclosure CO2.
 */
void CO2Controller::update(float co2Pct, unsigned long readingAgeMs, bool enabledNow)
{
    const unsigned long now = millis();
    this->lastReadingPct = co2Pct;
    this->enabled = enabledNow;
    this->readingValid = isfinite(co2Pct) && co2Pct >= 0.0f && co2Pct <= MAX_VALID_PCT &&
                         readingAgeMs <= MAX_READING_AGE_MS;

    // End of the current pulse
    if (this->isCO2ValveOpen && now - this->pulseStartMs >= this->pulseLengthMs)
        closeValve(now);

    // Nothing to inject: valve closed, supervision reset
    if (!this->enabled || this->co2Ref <= 0.0f || !this->readingValid || this->faulted)
    {
        closeValve(now);
        this->injecting = false;
        return;
    }

    const float error = this->co2Ref - co2Pct; // > 0: CO2 below the setpoint
    if (error <= DEAD_ZONE_PCT)
    {
        // Close to or above the setpoint: no new pulse (the current one, if any, ends normally)
        this->injecting = false;
        return;
    }

    // Pulse proportional to the error: SHORT_PULSE_MS just below the dead zone, LONG_PULSE_MS
    // from FAR_BELOW_PCT under the setpoint.
    unsigned long pulseMs = LONG_PULSE_MS;
    if (error < FAR_BELOW_PCT)
        pulseMs = SHORT_PULSE_MS + (unsigned long)((LONG_PULSE_MS - SHORT_PULSE_MS) * (error / FAR_BELOW_PCT));

    // Supervision, only at full power (far below the setpoint): the reading must rise.
    // Near the setpoint a slow approach is normal.
    if (error < FAR_BELOW_PCT)
    {
        this->injecting = false;
    }
    else if (!this->injecting)
    {
        this->injecting = true;
        resetNoRiseWindow(now, co2Pct);
    }
    else if (co2Pct >= this->noRiseStartPct + NO_RISE_MIN_PCT)
    {
        resetNoRiseWindow(now, co2Pct);
    }
    else if (now - this->noRiseStartMs >= NO_RISE_TIMEOUT_MS)
    {
        this->faulted = true;
        closeValve(now);
        Serial.println("EVENT:AIR_CO2:FAULT;REASON=NO_RISE;AIR_CO2_PCT=" + String(co2Pct, 2) +
                       ";SP_PCT=" + String(this->co2Ref, 2) +
                       ";WINDOW_MIN=" + String(NO_RISE_TIMEOUT_MS / 60000UL));
        return;
    }

    // New pulse, at most one every PULSE_PERIOD_MS
    if (!this->isCO2ValveOpen && (!this->pulseStarted || now - this->pulseStartMs >= PULSE_PERIOD_MS))
    {
        this->isCO2ValveOpen = true;
        this->pulseStarted = true;
        this->pulseStartMs = now;
        this->pulseLengthMs = pulseMs;
    }
}

String CO2Controller::getStatusFields() const
{
    return "AIR_CO2_SP_PCT=" + String(this->co2Ref, 2) +
           ";AIR_CO2_PCT=" + String(this->lastReadingPct, 2) +
           ";VALID=" + String(this->readingValid ? 1 : 0) +
           ";ENABLED=" + String(this->enabled ? 1 : 0) +
           ";VALVE=" + String(this->isCO2ValveOpen ? "OPEN" : "CLOSED") +
           ";FAULT=" + String(this->faulted ? 1 : 0) +
           ";OPEN_MS=" + String(this->totalOpenMs);
}