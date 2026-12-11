#ifndef HEAT_TEST_H
#define HEAT_TEST_H

#include <Arduino.h>

/**
 * @brief Heating regulation test (runs in the TEST state), 7 steps:
 *
 *   1. RUN      30 °C, circulation  50 ml/min  -> 30 min at 30 °C
 *   2. RETURN   liquid back to the media reservoir (former CELL_RETURN outputs), 15 min
 *   3. PREPARE  37 °C, circulation  50 ml/min  -> 30 min at 37 °C
 *   4. RUN      30 °C, circulation 100 ml/min  -> 30 min at 30 °C
 *   5. RETURN   liquid back to the media reservoir, 15 min
 *   6. PREPARE  37 °C, circulation 100 ml/min  -> 30 min at 37 °C
 *   7. RUN      37 °C, circulation 100 ml/min  -> no end (until HEAT_TEST=STOP or a state change)
 *
 * "30 min at X °C": the water temperature must stay within ±HEAT_TEST_BAND_C of the setpoint for
 * 30 min in a row (the counter restarts if it leaves the band). There is no active cooling: the
 * steps at 30 °C wait for the medium to cool down with the heater off.
 *
 * Outputs of each mode (pressure chamber OFF and gas valves closed during the whole test):
 *   RUN      same as the RUN state (pinch valve open, culture pumps at the RUN speeds 10 / 20 ml/min)
 *   RETURN   former CELL_RETURN: circulation -80, culture pumps -30 / -30, circulation + cleaning valves open
 *   PREPARE  same as the PREPARE state: circulation pump only, all valves closed
 * The heater is regulated at the setpoint of the step (the RETURN steps keep the previous setpoint).
 *
 * Serial commands (see serialReader.cpp), bioreactor in TEST:
 *   HEAT_TEST=START      start at step 1
 *   HEAT_TEST=START,n    start at step n (1..7)
 *   HEAT_TEST=NEXT       end the current step now and go to the next one
 *   HEAT_TEST=STOP       stop the test (stays in TEST, normal TEST outputs, temperature setpoint restored)
 *   HEAT_TEST=STATUS     print the current step
 *
 * Events: EVENT:HEAT_TEST:START / STEP_START / AT_SETPOINT / LEFT_SETPOINT / STEP_END / STOPPED / RESUMED.
 * After a reboot of the ESP32 in TEST, the test restarts at the beginning of the current step.
 */

enum class eHeatTestMode : uint8_t
{
    RUN = 0,
    RETURN,
    PREPARE
};

enum class eHeatTestEnd : uint8_t
{
    HOLD_AT_SETPOINT = 0, // HEAT_TEST_HOLD_MIN within the band
    FIXED_DURATION,       // durationMin
    NONE                  // last step, no end
};

struct HeatTestStep
{
    eHeatTestMode mode;
    float setpointC;            // NAN: keep the previous setpoint
    float circulationPumpSpeed; // ml/min (RUN, PREPARE)
    eHeatTestEnd end;
    unsigned long durationMin; // FIXED_DURATION only
};

static constexpr uint8_t HEAT_TEST_STEP_COUNT = 7;
static constexpr float HEAT_TEST_BAND_C = 1.0f;         // ± around the setpoint
static constexpr unsigned long HEAT_TEST_HOLD_MIN = 30; // time to hold within the band

typedef enum
{
    HEAT_TEST_START_OK = 0,
    HEAT_TEST_START_WRONG_STATE, // bioreactor must be in TEST
    HEAT_TEST_START_OTHER_TEST,  // TEST_COND or FLOW_TEST in use
    HEAT_TEST_START_ALREADY_RUNNING,
    HEAT_TEST_START_INVALID_STEP
} eHeatTestStartResult;

eHeatTestStartResult startHeatTest(uint8_t firstStep);
bool stopHeatTest(const char *reason); // false if no test was running
bool advanceHeatTest();                // false if no test was running
bool isHeatTestActive();
uint8_t getHeatTestStep(); // 1..7, 0 if not running

/** @brief Timer + outputs of the test. Must be called in the TEST state of the main loop. */
void updateHeatTest();

/** @brief Restart the current step after a reboot (if the bioreactor restarts in TEST). */
void restoreHeatTestAfterBoot();

/** @brief "HEAT_TEST=IDLE" or "HEAT_TEST=RUNNING;STEP=..;..." (without prefix / ID). */
String getHeatTestStatusFields();

#endif // HEAT_TEST_H