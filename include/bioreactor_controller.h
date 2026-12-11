#ifndef BIOREACTOR_CONTROLLER_H
#define BIOREACTOR_CONTROLLER_H

#include "main.h"

struct CultureSetpoints
{
    float temperatureMin;
    float temperatureMax;
    float circulationPumpSpeed;
    float culturePump1Speed;
    float culturePump2Speed;
};

enum class eCultureSetpointResult : unsigned char
{
    ACCEPTED = 0,
    INVALID_STATE,
    INVALID_VALUES,
    STORAGE_FAILURE
};

/**
 * This file contains the functions that are called in the main loop to control the bioreactor.
 */

void beginBioreactorController();
bool setFansState(bool heaterFanState, bool circulationFanState, bool rightFanState, bool leftFanState, bool pcbFanState, bool lowVoltFanState, bool highvoltFanState);
bool setValvesState(bool valveSupplyState, bool valveCirculationState, bool valveReturnState);
bool setPressureChamberValvesState(bool o2ValveState, bool co2ValveState, bool airValveState, bool co2AirValveState);
void setPressureChamberState(bool state);
bool startPressureChamberFlowTest(eValves valve);
bool startPressureChamberFlowTestAuto(eValves valve);
void stopPressureChamberFlowTest();
bool isPressureChamberFlowTestMode();
bool isPressureChamberFlowTestActive();
bool isPressureChamberFlowTestWaitingForNext();
bool advancePressureChamberFlowTest();
bool isPressureChamberFlowTestPurgeRequired(eValves valve);
bool confirmPressureChamberFlowTestPurge();
void resetPressureChamberFlowTest();
bool setPumpsSpeed(float approvPumpSpeed, float circulationPumpSpeed, float cultureChamberPump1Speed, float cultureChamberPump2Speed);
void setHeatersState(bool heaterState);
bool setCleaningSafeOutputs();
bool isCleaningTemperatureSafe();
void failCleaningSequence(const char *reason);
void failCleaningSequence(const char *reason, eCleaningCycle cycle, eBioreactorState phase);
void reportCleaningStartFailure(const char *reason, eCleaningCycle cycle, eBioreactorState phase);
bool stopCleaningSequence();
const char *getLastCleaningErrorCode();
void updateTemperatureController();
void updatePressureChamberController();
void updateSensors();
void printBioreactorStateToSerial();
void updateLEDState();
void setBioreactorState(uint8_t state);
bool isBioreactorStateSupported(eBioreactorState state);
eCleaningCommandResult setCleaningCyclePhase(eCleaningCycle cycle, eBioreactorState phase);
void advanceCleaningPhase(eBioreactorState phase);
void finishCleaningCycle();
void receiveSerialCommand();
void beginBioreactorPreferences();
void updateCO2Controller();
eCultureSetpointResult stageCultureSetpoints(const CultureSetpoints &setpoints);
bool setBaseTemperatureReference(float temperature);
bool getRunCulturePumpSpeeds(float &circulationSpeed, float &culturePump1Speed, float &culturePump2Speed);
// Vitesses des pompes en RUN : toujours les dernières envoyées par le front
// (lancement d'une culture ou RUN_PUMPS= depuis les paramètres), sauvegardées en mémoire.
bool setRunPumpSpeeds(float circulationSpeed, float culturePump1Speed, float culturePump2Speed);
String getRunPumpSpeedsFields();
void applyCultureTemperatureForCurrentState();

// Enclosure CO2 (CO2Controller): user setpoint AIR_CO2=<pct>, saved in flash ("airCo2Sp").
bool setAirCO2Reference(float pct);
float getAirCO2BaseReference();
/** @brief "AIR_CO2_SP_PCT=..;AIR_CO2_PCT=..;...;BASE_SP_PCT=..;REGULATED_STATE=.." for AIR_CO2=STATUS. */
String getAirCO2StatusFields();

// Heater safety limits (setHeatersState) and alarms (alarm_monitor)
static constexpr float AIR_TEMP_MAX_C = 42.0f;         // heater cut if the air is hotter (protects the culture)
static constexpr float WATER_OVERTEMP_MARGIN_C = 1.0f; // ERR:TEMP:OVERTEMP if water > setpoint + margin

// Water temperature tolerance (± around the setpoint): culture range if it applies, else 0.5 °C.
float getWaterTemperatureTolerance();

// Sensor validity, same rules as the ENV / SENSORS lines.
bool isAirTemperatureValid();
bool isPhReadingValid();
bool isDoReadingValid();
bool isChamberO2Valid();
bool isChamberCO2Valid();

#endif