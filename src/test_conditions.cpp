#include "test_conditions.h"
#include "main.h"
#include <math.h>

// Condition test sequence TEST_COND: commands and behaviour in test_conditions.h.
//
// circulation (ml/min), O2 (%), chamber CO2 (ppm), enclosure CO2 (%), duration (min)
// Enclosure CO2 = NAN: the enclosure keeps the setpoint chosen by the user (AIR_CO2=).
static constexpr unsigned long MIN_PER_H = 60UL; // minutes per hour
static constexpr float AIR_CO2_USER = NAN;

// PHASE 2 (November 2026): O2 40/60/80 % x CO2 140 000/160 000/180 000 ppm, circulation 50 ml/min.
// Random order, chosen so that O2 AND CO2 both change at every step (rises and falls of both gases);
// the last condition is 80 % / 180 000 ppm. 8 x 11 h + 27 h = 115 h.
static const TestCondition PHASE2_CONDITIONS[TEST_CONDITION_COUNT] = {
    {50.0f, 80.0f, 160000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 1
    {50.0f, 60.0f, 180000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 2
    {50.0f, 80.0f, 140000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 3
    {50.0f, 40.0f, 160000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 4
    {50.0f, 60.0f, 140000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 5
    {50.0f, 40.0f, 180000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 6
    {50.0f, 60.0f, 160000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 7
    {50.0f, 40.0f, 140000.0f, AIR_CO2_USER, 11UL * MIN_PER_H}, // 8
    {50.0f, 80.0f, 180000.0f, AIR_CO2_USER, 27UL * MIN_PER_H}, // 9 (last)
};

// PHASE 3 (December 2026): Phase 2 with CO2 also injected in the ENCLOSURE.
// O2 fixed at 80 %, chamber CO2 140 000/160 000/180 000 ppm x enclosure CO2 0/2.5/5 %,
// circulation 50 ml/min. Random order, chamber CO2 AND enclosure CO2 both change at every step;
// the last condition is 180 000 ppm / 5 %. 8 x 11 h + 27 h = 115 h.
// Enclosure 0 %: no injection (the CO2 goes down to the room level by itself, slowly).
static const TestCondition PHASE3_CONDITIONS[TEST_CONDITION_COUNT] = {
    {50.0f, 80.0f, 160000.0f, 0.0f, 11UL * MIN_PER_H}, // 1
    {50.0f, 80.0f, 140000.0f, 2.5f, 11UL * MIN_PER_H}, // 2
    {50.0f, 80.0f, 180000.0f, 0.0f, 11UL * MIN_PER_H}, // 3
    {50.0f, 80.0f, 160000.0f, 2.5f, 11UL * MIN_PER_H}, // 4
    {50.0f, 80.0f, 140000.0f, 5.0f, 11UL * MIN_PER_H}, // 5
    {50.0f, 80.0f, 180000.0f, 2.5f, 11UL * MIN_PER_H}, // 6
    {50.0f, 80.0f, 160000.0f, 5.0f, 11UL * MIN_PER_H}, // 7
    {50.0f, 80.0f, 140000.0f, 0.0f, 11UL * MIN_PER_H}, // 8
    {50.0f, 80.0f, 180000.0f, 5.0f, 27UL * MIN_PER_H}, // 9 (last)
};

static constexpr uint8_t DEFAULT_PLAN = 3;
static uint8_t activePlan = DEFAULT_PLAN; // 2 or 3, saved in flash ("tcPlan")

/** @brief Table of the plan in use (Phase 2 or Phase 3). */
static const TestCondition *conditions()
{
    return activePlan == 2 ? PHASE2_CONDITIONS : PHASE3_CONDITIONS;
}

unsigned long getTestConditionDurationMs(uint8_t index)
{
    if (index >= TEST_CONDITION_COUNT)
        return 0;
    return conditions()[index].durationMin * 60UL * 1000UL;
}

unsigned long getTestSequenceDurationMs()
{
    unsigned long total = 0;
    for (uint8_t i = 0; i < TEST_CONDITION_COUNT; i++)
        total += getTestConditionDurationMs(i);
    return total; // 115 h = 414 000 000 ms, below the 49.7-day limit of millis()
}

static bool conditionTestActive = false;
static uint8_t conditionIndex = 0; // 0..8
static unsigned long conditionStartMs = 0;
static unsigned long sequenceStartMs = 0;
static float savedO2Reference = 0.0f;
static float savedCO2Reference = 0.0f;

// ---------------------------------------------------------------------------- persistence
// The progress is stored in flash (Preferences, namespace of bioreactorParameter) so that the
// sequence resumes after a reboot of the ESP32. Written at start, at each step change and every
// PROGRESS_SAVE_INTERVAL_MS (~270 writes for a 22 h test).
static constexpr unsigned long PROGRESS_SAVE_INTERVAL_MS = 5UL * 60UL * 1000UL; // 5 min
static unsigned long lastProgressSaveMs = 0;

/** @brief Save step, elapsed times and the setpoints to restore at the end. */
static void saveProgress(unsigned long now)
{
    bioreactorParameter.putBool("tcActive", true);
    bioreactorParameter.putUChar("tcStep", conditionIndex);
    bioreactorParameter.putULong("tcStepMs", now - conditionStartMs);
    bioreactorParameter.putULong("tcSeqMs", now - sequenceStartMs);
    bioreactorParameter.putFloat("tcO2Sv", savedO2Reference);
    bioreactorParameter.putFloat("tcCO2Sv", savedCO2Reference);
    lastProgressSaveMs = now;
}

/** @brief No sequence to resume after a reboot. */
static void clearProgress()
{
    bioreactorParameter.putBool("tcActive", false);
}

// ---------------------------------------------------------------------------- helpers

/** @brief Fields of a condition for the EVENT / STATUS lines (AIR_CO2 only if the plan sets it). */
static String conditionFields(uint8_t index)
{
    const TestCondition &c = conditions()[index];
    String fields = ";STEP=" + String(index + 1) +
                    ";TOTAL=" + String(TEST_CONDITION_COUNT) +
                    ";PLAN=" + String(activePlan) +
                    ";CIRCULATION=" + String(c.circulationPumpSpeed, 1) +
                    ";O2=" + String(c.o2Reference, 1) +
                    ";CO2=" + String(c.co2Reference, 0);
    if (isfinite(c.airCo2Reference))
        fields += ";AIR_CO2=" + String(c.airCo2Reference, 1);
    return fields;
}

/** @brief Enclosure CO2 setpoint of a condition, or the user setpoint if the plan does not set it. */
static float airCO2ReferenceFor(const TestCondition &c)
{
    return isfinite(c.airCo2Reference) ? c.airCo2Reference : getAirCO2BaseReference();
}

/** @brief Setpoints of a condition: chamber O2 / CO2 and enclosure CO2. */
static void applyConditionReferences(const TestCondition &c)
{
    pressureChamber.setReferenceLevel(O2, c.o2Reference);
    pressureChamber.setReferenceLevel(CO2, c.co2Reference);
    co2Controller.setReferenceLevel(airCO2ReferenceFor(c));
}

/** @brief Readable description of a condition, for the "> ..." lines of the serial console. */
static String conditionText(uint8_t index)
{
    const TestCondition &c = conditions()[index];
    return "condition " + String(index + 1) + "/" + String(TEST_CONDITION_COUNT) +
           " (circulation " + String(c.circulationPumpSpeed, 0) +
           ", O2 " + String(c.o2Reference, 0) + " %" +
           ", CO2 " + String(c.co2Reference, 0) + " ppm" +
           (isfinite(c.airCo2Reference) ? ", CO2 enceinte " + String(c.airCo2Reference, 1) + " %" : String("")) + ")";
}

static void printStepEnd(uint8_t index, unsigned long now)
{
    Serial.println("EVENT:TEST_COND:STEP_END" + conditionFields(index) +
                   ";ELAPSED_S=" + String((now - conditionStartMs) / 1000UL));
}

/** @brief Start a condition: setpoints, EVENT:TEST_COND:STEP_START, progress saved. */
static void startStep(uint8_t index, unsigned long now)
{
    conditionIndex = index;
    conditionStartMs = now;
    applyConditionReferences(conditions()[index]);
    Serial.println("EVENT:TEST_COND:STEP_START" + conditionFields(index) +
                   ";DURATION_S=" + String(getTestConditionDurationMs(index) / 1000UL));
    saveProgress(now);
}

/** @brief End / stop of the sequence: setpoints used before the test, and the user enclosure setpoint. */
static void restoreReferences()
{
    pressureChamber.setReferenceLevel(O2, savedO2Reference);
    pressureChamber.setReferenceLevel(CO2, savedCO2Reference);
    co2Controller.setReferenceLevel(getAirCO2BaseReference()); // user setpoint (AIR_CO2=)
}

/**
 * @brief End the current condition and start the next one, or finish the sequence (-> RUN).
 */
static void goToNextCondition(unsigned long now)
{
    const uint8_t endedIndex = conditionIndex;
    printStepEnd(endedIndex, now);

    if (endedIndex + 1 < TEST_CONDITION_COUNT)
    {
        Serial.println("> Fin de la " + conditionText(endedIndex) +
                       " -> debut de la " + conditionText(endedIndex + 1));
        startStep(endedIndex + 1, now);
        return;
    }

    // last condition finished
    conditionTestActive = false; // before setBioreactorState(), which stops the sequence on state change
    clearProgress();
    restoreReferences();
    Serial.println("EVENT:TEST_COND:SEQUENCE_COMPLETE;TOTAL=" + String(TEST_CONDITION_COUNT) +
                   ";ELAPSED_S=" + String((now - sequenceStartMs) / 1000UL) + ";NEXT_STATE=RUN");
    Serial.println("> Fin de la " + conditionText(endedIndex) + " -> fin de la sequence, passage en RUN");
    setBioreactorState((uint8_t)eBioreactorState::RUN);
}

// ---------------------------------------------------------------------------- API

eTestConditionStartResult startConditionTest(uint8_t firstStep)
{
    if (conditionTestActive)
        return TEST_COND_START_ALREADY_RUNNING;
    if (bioreactorState != eBioreactorState::TEST)
        return TEST_COND_START_WRONG_STATE;
    if (isPressureChamberFlowTestMode())
        return TEST_COND_START_FLOW_TEST_MODE;
    if (firstStep < 1 || firstStep > TEST_CONDITION_COUNT)
        return TEST_COND_START_INVALID_STEP;

    savedO2Reference = pressureChamber.getO2Reference();
    savedCO2Reference = pressureChamber.getCO2BaseReference();

    const unsigned long now = millis();
    conditionTestActive = true;
    sequenceStartMs = now;
    conditionStartMs = now; // startStep() sets it again; needed for saveProgress()
    Serial.println("EVENT:TEST_COND:SEQUENCE_START;FIRST_STEP=" + String(firstStep) +
                   ";TOTAL=" + String(TEST_CONDITION_COUNT) +
                   ";PLAN=" + String(activePlan) +
                   ";STEP_DURATION_S=" + String(getTestConditionDurationMs(firstStep - 1) / 1000UL) +
                   ";TOTAL_DURATION_S=" + String(getTestSequenceDurationMs() / 1000UL));
    Serial.println("> Debut de la sequence de test -> debut de la " + conditionText(firstStep - 1));
    startStep(firstStep - 1, now);
    return TEST_COND_START_OK;
}

bool stopConditionTest(const char *reason)
{
    if (!conditionTestActive)
        return false;

    const unsigned long now = millis();
    conditionTestActive = false;
    clearProgress();
    restoreReferences();
    Serial.println("EVENT:TEST_COND:STOPPED" + conditionFields(conditionIndex) +
                   ";ELAPSED_S=" + String((now - conditionStartMs) / 1000UL) +
                   ";REASON=" + String(reason));
    Serial.println("> Sequence de test arretee pendant la " + conditionText(conditionIndex) +
                   " (" + String(reason) + ")");
    return true;
}

bool advanceConditionTest()
{
    if (!conditionTestActive)
        return false;
    goToNextCondition(millis());
    return true;
}

bool isConditionTestActive()
{
    return conditionTestActive;
}

/** @brief Called by main.cpp in TEST while the sequence runs: end of condition, progress saved every 5 min. */
void updateConditionTest()
{
    if (!conditionTestActive)
        return;

    const unsigned long now = millis();
    if (now - conditionStartMs >= getTestConditionDurationMs(conditionIndex))
    {
        goToNextCondition(now);
        return;
    }
    if (now - lastProgressSaveMs >= PROGRESS_SAVE_INTERVAL_MS)
        saveProgress(now);
}

void restoreConditionTestAfterBoot()
{
    const uint8_t storedPlan = bioreactorParameter.getUChar("tcPlan", DEFAULT_PLAN);
    activePlan = (storedPlan == 2 || storedPlan == 3) ? storedPlan : DEFAULT_PLAN;

    if (!bioreactorParameter.getBool("tcActive", false))
        return;

    const uint8_t step = bioreactorParameter.getUChar("tcStep", 0xFF);
    unsigned long stepMs = bioreactorParameter.getULong("tcStepMs", 0);
    const unsigned long seqMs = bioreactorParameter.getULong("tcSeqMs", 0);
    const float o2Saved = bioreactorParameter.getFloat("tcO2Sv", NAN);
    const float co2Saved = bioreactorParameter.getFloat("tcCO2Sv", NAN);

    const char *abortReason = nullptr;
    if (step >= TEST_CONDITION_COUNT || !isfinite(o2Saved) || !isfinite(co2Saved))
        abortReason = "INVALID_DATA"; // e.g. the table of conditions changed with a new firmware
    else if (bioreactorState != eBioreactorState::TEST)
        abortReason = "STATE_NOT_TEST";

    if (abortReason != nullptr)
    {
        clearProgress();
        Serial.println("EVENT:TEST_COND:RESUME_ABORTED;STEP=" + String(step + 1) +
                       ";REASON=" + String(abortReason));
        return;
    }

    const unsigned long stepDurationMs = getTestConditionDurationMs(step);
    if (stepMs > stepDurationMs)
        stepMs = stepDurationMs;

    const unsigned long now = millis();
    savedO2Reference = o2Saved;
    savedCO2Reference = co2Saved;
    conditionTestActive = true;
    conditionIndex = step;
    conditionStartMs = now - stepMs; // unsigned arithmetic: now - conditionStartMs == stepMs
    sequenceStartMs = now - seqMs;

    applyConditionReferences(conditions()[step]);
    lastProgressSaveMs = now;

    Serial.println("EVENT:TEST_COND:RESUMED" + conditionFields(step) +
                   ";ELAPSED_S=" + String(stepMs / 1000UL) +
                   ";REMAINING_S=" + String((stepDurationMs - stepMs) / 1000UL));
    Serial.println("> Sequence de test reprise apres redemarrage : " + conditionText(step));
}

const TestCondition &getCurrentTestCondition()
{
    return conditions()[conditionIndex];
}

uint8_t getConditionTestStep()
{
    return conditionTestActive ? conditionIndex + 1 : 0;
}

String getTestConditionListFields(uint8_t index)
{
    return "TEST_COND_ITEM" + conditionFields(index) +
           ";DURATION_S=" + String(getTestConditionDurationMs(index) / 1000UL);
}

String getConditionTestStatusFields()
{
    if (!conditionTestActive)
        return "TEST_COND=IDLE";

    const unsigned long elapsedMs = millis() - conditionStartMs;
    const unsigned long durationMs = getTestConditionDurationMs(conditionIndex);
    const unsigned long remainingMs = elapsedMs >= durationMs ? 0 : durationMs - elapsedMs;
    return "TEST_COND=RUNNING" + conditionFields(conditionIndex) +
           ";ELAPSED_S=" + String(elapsedMs / 1000UL) +
           ";REMAINING_S=" + String(remainingMs / 1000UL);
}

bool setTestConditionPlan(uint8_t plan)
{
    if (conditionTestActive || (plan != 2 && plan != 3))
        return false;
    if (bioreactorParameter.putUChar("tcPlan", plan) != sizeof(uint8_t))
        return false;
    activePlan = plan;
    return true;
}

uint8_t getTestConditionPlan()
{
    return activePlan;
}