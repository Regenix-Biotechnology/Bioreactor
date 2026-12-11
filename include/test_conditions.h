#ifndef TEST_CONDITIONS_H
#define TEST_CONDITIONS_H

#include <Arduino.h>

/**
 * @brief Condition test sequence (runs in the TEST state).
 *
 * 9 conditions in a random order, 8 x 11 h then 27 h for the last one, 115 h in total. Two plans
 * (tables in test_conditions.cpp), chosen with TEST_COND=PLAN,<2|3> and saved in flash:
 *   PHASE 2  O2 40/60/80 % x chamber CO2 140 000/160 000/180 000 ppm (enclosure CO2 unchanged)
 *   PHASE 3  O2 80 % x chamber CO2 140 000/160 000/180 000 ppm x enclosure CO2 0/2.5/5 % (default)
 *
 * Each condition sets: circulation pump speed, O2 / CO2 references of the pressure chamber,
 * enclosure CO2 setpoint (CO2Controller) and duration. The other outputs are the same as in RUN
 * (approv pump, culture pumps, valves, fans, pressure chamber ON, heater regulated at the
 * setpoint). At the end of the last condition the bioreactor switches to RUN and the O2 / CO2
 * references in use before the test are restored, as well as the user enclosure setpoint
 * (AIR_CO2=).
 *
 * Serial commands (see serialReader.cpp):
 *   TEST_COND=START      start at condition 1
 *   TEST_COND=START,n    start at condition n (1..9), e.g. to resume after a reboot
 *   TEST_COND=NEXT       end the current condition now and go to the next one
 *   TEST_COND=STOP       stop the sequence (stays in TEST, normal TEST outputs)
 *   TEST_COND=STATUS     print the current step and remaining time
 *   TEST_COND=LIST       print every condition (STATUS:TEST_COND_ITEM;...) then OK:TEST_COND=LIST
 *   TEST_COND=PLAN       print the plan in use (STATUS:TEST_COND_PLAN;PLAN=3)
 *   TEST_COND=PLAN,n     choose the plan (2 or 3), refused while a sequence is running
 *
 * Fields of the events / status: ...;STEP=..;TOTAL=9;PLAN=..;CIRCULATION=..;O2=..;CO2=..[;AIR_CO2=..]
 * (AIR_CO2, enclosure CO2 in %, only for the plans that set it).
 *
 * After a reboot of the ESP32, the sequence resumes at the same step (at most 5 min lost on that
 * step) if the bioreactor restarts in TEST: EVENT:TEST_COND:RESUMED;STEP=..;REMAINING_S=..
 */
struct TestCondition
{
    float circulationPumpSpeed; // ml/min
    float o2Reference;          // % (pressure chamber)
    float co2Reference;         // ppm (pressure chamber)
    float airCo2Reference;      // % (enclosure, CO2Controller), NAN = user setpoint unchanged
    unsigned long durationMin;  // duration of the condition (min)
};

static constexpr uint8_t TEST_CONDITION_COUNT = 9;

/** @brief Duration of condition index (0-based) in ms. */
unsigned long getTestConditionDurationMs(uint8_t index);
/** @brief Total duration of the sequence in ms. */
unsigned long getTestSequenceDurationMs();

typedef enum
{
    TEST_COND_START_OK = 0,
    TEST_COND_START_WRONG_STATE,    // bioreactor must be in TEST
    TEST_COND_START_FLOW_TEST_MODE, // a FLOW_TEST was used since entering TEST
    TEST_COND_START_ALREADY_RUNNING,
    TEST_COND_START_INVALID_STEP
} eTestConditionStartResult;

eTestConditionStartResult startConditionTest(uint8_t firstStep);
bool stopConditionTest(const char *reason); // false if no sequence was running
bool advanceConditionTest();                // false if no sequence was running
bool isConditionTestActive();

/** @brief Timer of the sequence. Must be called in the TEST state of the main loop. */
void updateConditionTest();

/**
 * @brief Resume a sequence interrupted by a reboot (progress stored in flash every 5 min and at
 * each step change). Called once at boot, after the stored state and references are loaded.
 * Resumes only if the bioreactor restarts in TEST; otherwise EVENT:TEST_COND:RESUME_ABORTED.
 */
void restoreConditionTestAfterBoot();

const TestCondition &getCurrentTestCondition();
uint8_t getConditionTestStep(); // 1..9, 0 if not running

/** @brief "TEST_COND=IDLE" or "TEST_COND=RUNNING;STEP=..;...;REMAINING_S=.." (without prefix / ID). */
String getConditionTestStatusFields();

/** @brief Choose the plan (2 = Phase 2, 3 = Phase 3). false if a sequence is running or plan invalid. */
bool setTestConditionPlan(uint8_t plan);
uint8_t getTestConditionPlan();

/**
 * @brief Description of condition index (0-based) for TEST_COND=LIST:
 * "TEST_COND_ITEM;STEP=..;TOTAL=..;CIRCULATION=..;O2=..;CO2=..;DURATION_S=.." (without prefix / ID).
 * Lets the front-end display the plan of the sequence without hard-coding it.
 */
String getTestConditionListFields(uint8_t index);

// Defined in bioreactor_controller.cpp: culture pump speeds used in RUN
// (culture setpoints if staged, otherwise the given default values are kept).
void getConfiguredCulturePumpSpeeds(float &culturePump1Speed, float &culturePump2Speed);

#endif // TEST_CONDITIONS_H