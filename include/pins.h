#ifndef PINS_H
#define PINS_H

#include <Arduino.h>

/*
 * Pin map of the main board (ESP32-WROOM-32E) and outputs of the IO expander.
 * documentation/pin_usage.xlsx is obsolete: this file and the "Architecture physique et
 * électronique" document are the reference. Update the document when you change this file.
 * IO expander outputs still free: 4, 5, 6, 8, 9, 13.
 */

// PUMPS (old direct-drive pins, not used: the pumps are driven by the TMC5041 drivers over SPI)
constexpr int APPROV_PUMP_PIN_1 = 0;
constexpr int APPROV_PUMP_PIN_2 = 0;
constexpr int SENSOR_PUMP_PIN_1 = 0; // not working need extender
constexpr int SENSOR_PUMP_PIN_2 = 0;
constexpr int CULTURE_CHAMBER_PUMP_1_PIN_1 = 0; // not working need extender
constexpr int CULTURE_CHAMBER_PUMP_1_PIN_2 = 0; // not working need extender
constexpr int CULTURE_CHAMBER_PUMP_2_PIN_1 = 0; // not working need extender
constexpr int CULTURE_CHAMBER_PUMP_2_PIN_2 = 0; // not working need extender

// SPI: chip selects of the three TMC5041 pump drivers
constexpr uint8_t SPI_CS_DRV_1_PIN = 25; // culture pumps 1 and 2
constexpr uint8_t SPI_CS_DRV_2_PIN = 26; // not used
constexpr uint8_t SPI_CS_DRV_3_PIN = 27; // circulation and approv pumps

// I2C (buffered by a PCA9517): IO expander 0x23, SHT40 0x44, Atlas pH 0x63, Atlas RTD 0x66,
// DFRobot O2 0x70, LED Arduino 0x10
constexpr int I2C_SDA_PIN = 21;
constexpr int I2C_SCL_PIN = 22;

// RS485 n°1 (UART1): Vaisala GMP251, CO2 of the pressure chamber, 19200 8N1
constexpr int RS485_RX_PIN = 16;
constexpr int RS485_TX_PIN = 17;
constexpr int RS485_DE_PIN = 15;

// RS485 n°2 (UART2): Hamilton VisiFerm, DO + temperature, Modbus RTU 19200 8N2
constexpr uint8_t RS485_2_RX_PIN = 32;
constexpr uint8_t RS485_2_TX_PIN = 33;

// eFuses (via IO Expander)
// Io Expander outputs 0-15 are 24V
constexpr uint8_t EFUSE_VALVE_SUPPLY_INDEX = 11;
constexpr uint8_t EFUSE_VALVE_CIRCULATION_INDEX = 12;
constexpr uint8_t EFUSE_VALVE_RETURN_INDEX = 10;

constexpr uint8_t EFUSE_VALVE_AIR_INDEX = 0;
constexpr uint8_t EFUSE_VALVE_CO2_INDEX = 1;
constexpr uint8_t EFUSE_VALVE_O2_INDEX = 2;
constexpr uint8_t EFUSE_VALVE_CO2_ATM_INDEX = 3; // CO2 of the enclosure (co2_controller)

constexpr uint8_t EFUSE_FAN_PCB_INDEX = 7;
constexpr uint8_t EFUSE_FAN_CIRCULATION_INDEX = 14;
constexpr uint8_t EFUSE_FAN_HEATER_INDEX = 15;

// Io Expander outputs 16-19 are 12V
constexpr uint8_t EFUSE_FAN_LEFT_INDEX = 16;
constexpr uint8_t EFUSE_FAN_RIGHT_INDEX = 17;
constexpr uint8_t EFUSE_FAN_LOW_VOLT_INDEX = 18;
constexpr uint8_t EFUSE_FAN_HIGH_VOLT_INDEX = 19;

// Debug LEDs (via IO Expander)
constexpr uint8_t DEBUG_LED_0_INDEX = 20;
constexpr uint8_t DEBUG_LED_1_INDEX = 21;
constexpr uint8_t DEBUG_LED_2_INDEX = 22;
constexpr uint8_t DEBUG_LED_3_INDEX = 23;

// SSR RELAY
constexpr uint8_t HEATER_PIN = 4;

// LIMIT SWITCH of the door (LOW = closed)
constexpr uint8_t LIMIT_SWITCH_PIN = 13;

#endif // PINS_H