#ifndef WATCHDOG_H
#define WATCHDOG_H

#include <Arduino.h>
#include <esp_task_wdt.h>

// Hardware (task) watchdog of the ESP32: the board restarts if loop() does not call
// kickWatchDog() for WATCHDOG_TIMER seconds (blocked I2C / RS485 bus, infinite loop...).
// After the restart, the saved state and the running tests resume (see beginBioreactorController).
constexpr uint8_t WATCHDOG_TIMER = 60; // s

/** @brief Start the watchdog on the loop task (end of setup()). */
void initWatchDog();
/** @brief Reset the watchdog timer; called once per loop. */
void kickWatchDog();

#endif // WATCHDOG_H