/**
 * @file main.cpp
 * @brief Entry point of the bioreactor firmware: setup() and the main loop.
 *
 * loop() is a single cooperative loop (no blocking call, watchdog 60 s):
 *   1. the switch below applies the outputs of the current state (eBioreactorState) and handles
 *      the timed transitions (cleaning phases, END return, media change...). The outputs are
 *      requested at every loop; the IO expander and the pump drivers only use their bus when a
 *      value changes (plus a periodic refresh / retry after an error);
 *   2. then every module is updated, in a fixed order (see the end of loop()).
 *
 * Argument order of the output functions (bioreactor_controller.h):
 *   setFansState(heater, circulation, right, left, pcb, lowVolt, highVolt)
 *   setPumpsSpeed(approv, circulation, culture 1, culture 2)   in mL/min, negative = reverse
 *   setValvesState(supply, circulation, return)                OPEN / CLOSE
 *   setPressureChamberValvesState(o2, co2, air, co2 enclosure)
 *   setPressureChamberState(ON/OFF)   O2 / CO2 regulation of the pressure chamber
 *   setHeatersState(ON/OFF)           heater regulated at the water setpoint (with safety limits)
 *
 * States, serial commands and modules: see documentation/ARCHITECTURE.md.
 */

#include "main.h"
#include "serialReader.h"
#include "test_conditions.h"
#include "heat_test.h"
#include "ph_co2_regulation.h"
#include "alarm_monitor.h"

// END (CELL_RETURN): same duration as the RETURN phase of the water rinse
static const unsigned long END_RETURN_DURATION = 12 * MINUTE;

/**
 * @brief Outputs of the three cleaning phases (CLEANING_APPROV / _CIRCULATION / _RETURN).
 *
 * APPROV fills the circuit from the supply bottle, CIRCULATION runs the liquid in the whole
 * circuit, RETURN empties it in both directions to the trash. The heater is only on during the
 * DETERGENT cycle (warm detergent). Pressure chamber and gas valves are off.
 * @return false if one of the outputs could not be written (I2C / SPI error): the caller then
 *         stops the cleaning sequence (failCleaningSequence).
 */
static bool applyCleaningPhaseOutputs()
{
    bool success = true;
    const bool fansOk = setFansState(OFF, OFF, ON, ON, ON, ON, ON);
    if (!fansOk)
        Serial.println("ERR:CLEANING:OUTPUT_FAILURE;OUTPUT=FANS");
    success = fansOk && success;

    bool pumpsOk = false;
    bool valvesOk = false;
    if (bioreactorState == eBioreactorState::CLEANING_APPROV)
    {
        pumpsOk = setPumpsSpeed(100.0, OFF, OFF, OFF);
        valvesOk = setValvesState(OPEN, CLOSE, CLOSE);
    }
    else if (bioreactorState == eBioreactorState::CLEANING_CIRCULATION)
    {
        pumpsOk = setPumpsSpeed(OFF, 100.0, 50.0, 50.0);
        valvesOk = setValvesState(CLOSE, OPEN, CLOSE);
    }
    else
    {
        pumpsOk = setPumpsSpeed(-100.0, -100.0, -50.0, -50.0);
        valvesOk = setValvesState(CLOSE, OPEN, OPEN);
    }

    if (!pumpsOk)
        Serial.println("ERR:CLEANING:OUTPUT_FAILURE;OUTPUT=PUMPS");
    if (!valvesOk)
        Serial.println("ERR:CLEANING:OUTPUT_FAILURE;OUTPUT=PROCESS_VALVES");
    success = valvesOk && success;
    success = pumpsOk && success;

    const bool pressureValvesOk = setPressureChamberValvesState(OFF, OFF, OFF, OFF);
    if (!pressureValvesOk)
        Serial.println("ERR:CLEANING:OUTPUT_FAILURE;OUTPUT=PRESSURE_CHAMBER_VALVES");
    success = pressureValvesOk && success;

    setPressureChamberState(OFF);
    setHeatersState(cleaningCycle == eCleaningCycle::DETERGENT);
    return success;
}

/** @brief Serial (115200 bauds), I2C bus, every sensor / driver / saved parameter, then watchdog. */
void setup()
{
    Serial.begin(SERIAL_BAUDRATE);
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
    Serial.println("Hello, World!");

    beginBioreactorController();
    stateTimer = millis();
    initWatchDog();
}

void loop()
{
    // Warm detergent cycle: stop the cleaning if the water temperature can no longer be measured
    // (the heater would otherwise run blind).
    if (cleaningCycle == eCleaningCycle::DETERGENT &&
        isCleaningPhaseState(bioreactorState) &&
        !isCleaningTemperatureSafe())
    {
        failCleaningSequence("TEMPERATURE_SENSOR_FAILURE");
    }

    switch (bioreactorState)
    {
    case eBioreactorState::IDLE:
        // Everything off, waiting for a command from the front.
        setFansState(OFF, OFF, OFF, OFF, OFF, OFF, OFF);
        setPumpsSpeed(OFF, OFF, OFF, OFF);
        setValvesState(CLOSE, CLOSE, CLOSE);
        setPressureChamberValvesState(OFF, OFF, OFF, OFF);
        setHeatersState(OFF);
        stateTimer = millis();
        // switch when user command received
        break;
    case eBioreactorState::APPROV:
        // Filling with medium: approv pump from the supply bottle, supply valve open,
        // heater on so that the medium warms up while the circuit fills.
        setFansState(OFF, OFF, ON, ON, ON, ON, ON);
        setPumpsSpeed(120.0, OFF, OFF, OFF);
        setValvesState(OPEN, CLOSE, CLOSE);
        setPressureChamberState(OFF);
        setHeatersState(ON);
        // switch after 10 min to PREPARE
        if (millis() - stateTimer > 10 * MINUTE)
        {
            setBioreactorState((uint8_t)eBioreactorState::PREPARE);
            stateTimer = millis();
        }
        break;
    case eBioreactorState::PREPARE:
        // Preparation after the filling: circulation at 150 mL/min (no culture pumps) with the
        // pressure chamber and the heater on, so that gases and temperature reach their setpoints
        // before the cells are added.
        setFansState(ON, ON, ON, ON, ON, ON, ON);
        setPumpsSpeed(OFF, 150.0, OFF, OFF); // APPROV, CIRCULATION, CULTURE 1, CULTURE 2
        setValvesState(CLOSE, CLOSE, CLOSE);
        setPressureChamberState(ON);
        setHeatersState(ON);
        // bool o2ValveState, co2ValveState, airValveState;
        // setPressureChamberValvesState(o2ValveState, co2ValveState, airValveState);
        //  switch when user command received (to RUN)
        break;
    case eBioreactorState::RUN:
    {
        // Culture: circulation + both culture pumps, pressure chamber regulated (O2 / CO2, with
        // the pH -> CO2 correction), heater regulated, enclosure CO2 regulated (co2_controller).
        setFansState(ON, ON, ON, ON, ON, ON, ON);
        // Vitesses envoyées par le front (culture lancée ou paramètres) ; ces valeurs ne servent qu'en secours.
        float circulationSpeed = 50.0f;
        float culturePump1Speed = 10.0f; // channel
        float culturePump2Speed = 20.0f; // bain
        getRunCulturePumpSpeeds(circulationSpeed, culturePump1Speed, culturePump2Speed);
        setPumpsSpeed(OFF, circulationSpeed, culturePump1Speed, culturePump2Speed);
        setValvesState(CLOSE, OPEN, CLOSE);
        setPressureChamberState(ON);
        setHeatersState(ON);
        // switch when user command received (to IDLE)
        break;
    }
    case eBioreactorState::CELL_RETURN:
        // END: same return as the cleaning RETURN phase (cell return + trash in one step).
        // Circuit emptied in both directions, then IDLE.
        setFansState(OFF, OFF, ON, ON, ON, ON, ON);
        setPumpsSpeed(-100.0, -100.0, -50.0, -50.0); // APPROV, CIRCUL, CULTURE 1, CULTURE 2
        setValvesState(CLOSE, OPEN, OPEN);
        setPressureChamberValvesState(OFF, OFF, OFF, OFF);
        setPressureChamberState(OFF);
        setHeatersState(OFF); // the circuit is being emptied

        if (millis() - stateTimer > END_RETURN_DURATION)
        {
            Serial.println("EVENT:END:COMPLETE");
            setBioreactorState((uint8_t)eBioreactorState::IDLE);
            stateTimer = millis();
        }
        break;
    case eBioreactorState::ASSEMBLY:
        // Assembly / disassembly of the bioreactor (autoclave): every process valve open
        // so the tubing can be removed / put back. Pumps, heater, fans and gas valves off.
        setFansState(OFF, OFF, OFF, OFF, OFF, OFF, OFF);
        setPumpsSpeed(OFF, OFF, OFF, OFF);
        setValvesState(OPEN, OPEN, OPEN);
        setPressureChamberValvesState(OFF, OFF, OFF, OFF);
        setPressureChamberState(OFF);
        setHeatersState(OFF);
        // switch when user command received (to IDLE)
        break;
    case eBioreactorState::CLEANING_APPROV:
    {
        if (!applyCleaningPhaseOutputs())
        {
            failCleaningSequence("PHASE_OUTPUT_FAILURE");
            break;
        }

        const unsigned long approvDuration =
            cleaningCycle == eCleaningCycle::DETERGENT ? 7 * MINUTE : 12 * MINUTE;
        if (millis() - stateTimer > approvDuration)
            advanceCleaningPhase(eBioreactorState::CLEANING_CIRCULATION);
        break;
    }
    case eBioreactorState::CLEANING_CIRCULATION:
    {
        if (!applyCleaningPhaseOutputs())
        {
            failCleaningSequence("PHASE_OUTPUT_FAILURE");
            break;
        }

        const unsigned long circulationDuration =
            cleaningCycle == eCleaningCycle::DETERGENT ? 40 * MINUTE : 15 * MINUTE;
        if (millis() - stateTimer > circulationDuration)
            advanceCleaningPhase(eBioreactorState::CLEANING_RETURN);
        break;
    }
    case eBioreactorState::CLEANING_RETURN:
    {
        if (!applyCleaningPhaseOutputs())
        {
            failCleaningSequence("PHASE_OUTPUT_FAILURE");
            break;
        }

        const unsigned long returnDuration =
            cleaningCycle == eCleaningCycle::DETERGENT ? 7 * MINUTE : 12 * MINUTE;
        if (millis() - stateTimer > returnDuration)
            finishCleaningCycle();
        break;
    }
    case eBioreactorState::CLEANING_WAITING_WATER:
        if (!setCleaningSafeOutputs())
            failCleaningSequence("WAITING_STATE_OUTPUT_FAILURE");
        break;
    case eBioreactorState::CLEANING_WAITING_DETERGENT:
        if (!setCleaningSafeOutputs())
            failCleaningSequence("WAITING_STATE_OUTPUT_FAILURE");
        break;
    case eBioreactorState::TEST:
        // TEST covers several tests; the first active one decides the outputs.
        if (isPressureChamberFlowTestMode())
        {
            // Gas flow calibration (FLOW_TEST=...): pumps and heater off, the chamber valves are
            // driven by the flow test of bioreactor_controller.cpp (updatePressureChamberController).
            setFansState(ON, ON, ON, ON, ON, ON, ON);
            setPumpsSpeed(OFF, OFF, OFF, OFF);
            setValvesState(CLOSE, CLOSE, CLOSE);
            setPressureChamberState(OFF);
            setHeatersState(OFF);
        }
        else if (isHeatTestActive())
        {
            // Heating test (HEAT_TEST=START): outputs and setpoint set by heat_test.cpp
            updateHeatTest();
        }
        else if (isConditionTestActive())
        {
            // Condition test (TEST_COND=START): same outputs as RUN, circulation + O2/CO2 from the condition
            updateConditionTest();
            if (bioreactorState != eBioreactorState::TEST)
                break; // sequence finished: switched to RUN

            float culturePump1Speed = 10.0f; // channel (same default as RUN)
            float culturePump2Speed = 20.0f; // bain (same default as RUN)
            getConfiguredCulturePumpSpeeds(culturePump1Speed, culturePump2Speed);

            setFansState(ON, ON, ON, ON, ON, ON, ON);
            setPumpsSpeed(OFF, getCurrentTestCondition().circulationPumpSpeed, culturePump1Speed, culturePump2Speed);
            setValvesState(CLOSE, OPEN, CLOSE);
            setPressureChamberState(ON);
            setHeatersState(ON);
        }
        else
        {
            // Plain TEST (no sequence): fixed pump speeds to check the fluidic circuit.
            setFansState(ON, ON, ON, ON, ON, ON, ON);
            setPumpsSpeed(5.0, 86.0, 30.0, 30.0);
            setValvesState(CLOSE, OPEN, CLOSE);
            setPressureChamberState(OFF);
            setHeatersState(OFF);
        }
        // switch when user command received (to IDLE)
        break;
    case eBioreactorState::TRASH:
        // Draining: approv pump reversed, return valve open, until the user stops it.
        setFansState(OFF, OFF, ON, ON, ON, ON, ON);
        setPumpsSpeed(-100.0, OFF, OFF, OFF);
        setValvesState(CLOSE, CLOSE, OPEN);
        setPressureChamberState(OFF);
        setHeatersState(OFF);
        break;
    case eBioreactorState::MEDIA_CHANGE_TRASH:
        setFansState(OFF, OFF, ON, ON, ON, ON, ON);
        setPumpsSpeed(-100.0, -100.0, OFF, OFF);
        setValvesState(CLOSE, CLOSE, OPEN);
        setPressureChamberState(ON);
        setHeatersState(ON);

        // Media change, step 1: the used medium is pumped to the trash (approv + circulation
        // reversed) while the chamber and the heater keep running. Validated in December 2026.
        // switch after 5 min to MEDIA_CHANGE_APPROV
        if (millis() - stateTimer > 5 * MINUTE)
        {
            setBioreactorState((uint8_t)eBioreactorState::MEDIA_CHANGE_APPROV);
            stateTimer = millis();
        }
        break;
    case eBioreactorState::MEDIA_CHANGE_APPROV:
        // Media change, step 2: fresh medium from the supply bottle, until the user goes back to RUN.
        setFansState(OFF, OFF, ON, ON, ON, ON, ON);
        setPumpsSpeed(100.0, 100.0, OFF, OFF);
        setValvesState(OPEN, CLOSE, CLOSE);
        setPressureChamberState(ON);
        setHeatersState(ON);
        break;
    default:
        // Unknown / removed state: nothing driven (setBioreactorState refuses these values).
        break;
    }

    // Module updates. The order matters:
    //  - sensors first, then the regulations that use them;
    //  - pH -> CO2 correction before the chamber regulation (it moves the CO2 setpoint);
    //  - alarms before the LEDs (the LED message carries the alarm level);
    //  - serial commands after the outputs of this loop, so a new state is applied next loop.

    updateSensors();
    reportDoCalibration();
    printBioreactorStateToSerial();
    updateTemperatureController();
    updatePhCO2Regulation(); // pH -> CO2 setpoint correction (RUN only), before the chamber regulation
    updatePressureChamberController();
    updateAlarmMonitor(); // alarms / warnings (front banner + LEDs), before the LEDs
    updateLEDState();
    receiveSerialCommand();
    updateCO2Controller();
    kickWatchDog();
}