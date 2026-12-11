#ifndef MAIN_H
#define MAIN_H

/**
 * Common header of the firmware: includes every driver / module and declares the global objects
 * (defined in bioreactor_controller.cpp) and constants shared by main.cpp, bioreactor_controller.cpp,
 * serialReader.cpp and the regulation modules.
 */

#include <Arduino.h>
#include <Preferences.h>
#include "SHT40.h"
#include "stepper_motor.h"
#include "ssr_relay.h"
#include "ioExpander.h"
#include "pins.h"
#include "temperature_controller.h"
#include "watchdog.h"
#include "pressure_chamber_controller.h"
#include "O2Sensor.h"
#include "gmp251.h"
#include "visiferm_RS485.h"
#include "AtlasPHSensor.h"
#include "AtlasTempSensor.h"
#include "limitSwitch.h"
#include "ledI2C.h"
#include "co2_controller.h"
#include "cleaning_sequence.h"

#include "bioreactor_controller.h"

// Objects declaration (extern to be used both in main.cpp and bioreactor_controller.cpp)
extern SHT40 sht40;                // air temperature / humidity of the enclosure
extern DriveTmc5041 driveStepper1; // SPI CS 25: culture pumps 1 and 2
extern DriveTmc5041 driveStepper3; // SPI CS 27: circulation and approv pumps (driver 2 not used)
extern StepperMotor approvPump;
extern StepperMotor circulationPump;
extern StepperMotor cultureChamberPump1;
extern StepperMotor cultureChamberPump2;
extern SSR_Relay heater;      // solid-state relay of the heater (GPIO 4)
extern IOExpander ioExpander; // 24 outputs: valves, fans, debug LEDs (I2C 0x23)
extern TemperatureController temperatureController;
extern VisiFermRS485 dissolvedOxygenSensor; // DO + temperature of the medium (RS485 n°2, Modbus)
extern AtlasPHSensor pHSensor;              // pH of the medium (I2C 0x63)
extern AtlasTempSensor tempSensor;          // water temperature, main source (I2C 0x66)
extern GMP251 co2Sensor;                    // CO2 of the pressure chamber (RS485 n°1)
extern O2Sensor o2Sensor;                   // O2 of the pressure chamber (I2C 0x70)
extern LimitSwitch limitSwitch;             // door switch (GPIO 13, LOW = closed)
extern LedI2C ledI2C;                       // LED Arduino (I2C 0x10), also gives the enclosure CO2
extern Preferences bioreactorParameter;     // NVS namespace "bioreactor" (saved settings, see ARCHITECTURE.md)
extern PressureChamberController pressureChamber;
extern CO2Controller co2Controller;

// Global variables
extern eBioreactorState bioreactorState; // current state (only changed through setBioreactorState)
extern eCleaningCycle cleaningCycle;
extern unsigned long lastTemperatureControllerTime;
extern unsigned long lastPrintTime;
extern uint8_t testState;
extern unsigned long stateTimer; // millis() when the current state / step started
// Global constants
static constexpr bool OPEN = HIGH;
static constexpr bool CLOSE = LOW;
static constexpr bool ON = HIGH;
static constexpr bool OFF = LOW;
static constexpr uint8_t PUMP_MAX_SPEED = 255; // max pump speed accepted in the culture / RUN_PUMPS commands (mL/min)
static constexpr unsigned long TEMPERATURE_CONTROLLER_UPDATE_INTERVAL = 1000;
static constexpr unsigned long MINUTE = 60000;
static constexpr unsigned long PRINT_UPDATE_INTERVAL = 1000;
static constexpr unsigned long PRESSURE_CHAMBER_CONTROLLER_UPDATE_INTERVAL = 60000; // Based on the GMP251 response time
static constexpr unsigned long MOTOR_SET_SPEED_MSG_INTERVAL = 1250;                 // ms: speeds re-sent to the drivers even if unchanged
static constexpr unsigned long LED_UPDATE_INTERVAL = 1000;
static constexpr unsigned long SERIAL_BAUDRATE = 115200;

#endif