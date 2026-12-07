#ifndef LED_I2C_H
#define LED_I2C_H

#include <Arduino.h>
#include <Wire.h>

/**
 * LEDs of the bioreactor, driven by the Arduino Uno of the Arduino_LED repo (I2C address 0x10).
 *
 * Message (4 bytes, ESP32 -> Arduino):
 *   [0] door open (0/1)   : kept first so an Arduino with the old firmware (1 byte read) still
 *                           shows white when the door is open and its usual pulse otherwise
 *   [1] mode (eLedMode)   : what the bioreactor is doing
 *   [2] alarm level       : 0 none, 1 warning, 2 alarm (see alarm_monitor.h)
 *   [3] progress          : 0..100 % (test sequence, cleaning), LED_NO_PROGRESS if none
 *
 * The Arduino answers requests with the enclosure CO2 (Senseair S8, float, 4 bytes).
 */
enum class eLedMode : uint8_t
{
    IDLE = 0,          // purple, slow breathing
    RUN = 1,           // amber, steady and dim (light-sensitive medium / cells)
    PROCESS = 2,       // amber, dim breathing (APPROV, PREPARE, media change)
    TEST = 3,          // cyan breathing + progress bar
    CLEANING = 4,      // blue, moving light + progress bar
    CLEANING_WAIT = 5, // blue blinking: waiting for the operator (water / detergent)
    ASSEMBLY = 6,      // orange, steady
    END = 7,           // green, steady (end of culture return, trash)
};

static constexpr uint8_t LED_NO_PROGRESS = 255;

struct LedStatus
{
    bool doorOpen = false;
    eLedMode mode = eLedMode::IDLE;
    uint8_t alarmLevel = 0;
    uint8_t progress = LED_NO_PROGRESS;

    bool operator!=(const LedStatus &other) const
    {
        return doorOpen != other.doorOpen || mode != other.mode ||
               alarmLevel != other.alarmLevel || progress != other.progress;
    }
};

/**
 * @brief I2C master communication for sending state to Arduino over I2C
 */
class LedI2C
{
public:
    /**
     * @brief Constructor to initialize the I2C communication with the Arduino used for LED control.
     * @param i2cBus Pointer to the TwoWire instance to use.
     */
    LedI2C(TwoWire *i2cBus)
        : _wire(i2cBus)
    {
    }

    /**
     * @brief Send the LED status to the Arduino over I2C (4 bytes, see the top of this file).
     */
    void sendStatus(const LedStatus &status)
    {
        _wire->beginTransmission(I2C_ADDRESS);
        _wire->write(static_cast<uint8_t>(status.doorOpen ? 1 : 0));
        _wire->write(static_cast<uint8_t>(status.mode));
        _wire->write(status.alarmLevel);
        _wire->write(status.progress);
        _wire->endTransmission();
    }

    float getCO2Value()
    {
        float co2Received = 0.0f;
        uint8_t buffer[sizeof(float)];

        // 1. Demande des octets à l'esclave
        size_t bytesRead = _wire->requestFrom((uint8_t)I2C_ADDRESS, (uint8_t)sizeof(float));

        if (bytesRead == sizeof(float))
        {
            for (size_t i = 0; i < sizeof(float); i++)
            {
                buffer[i] = _wire->read();
            }

            // --- DEBUG: Inscription des octets bruts reçus ---
            /*
            Serial.print("[I2C RAW]: ");
            for (size_t i = 0; i < sizeof(float); i++)
            {
                Serial.print("0x");
                if (buffer[i] < 0x10)
                    Serial.print("0");
                Serial.print(buffer[i], HEX);
                Serial.print(" ");
            }
            Serial.println();
            */
            // Transfert sécurisé dans le float
            memcpy(&co2Received, buffer, sizeof(float));

            // En cas de réécriture si l'endianness est inversé (testez ceci si les octets sont valides)
            /*
            uint8_t reversed[4] = { buffer[3], buffer[2], buffer[1], buffer[0] };
            memcpy(&co2Received, reversed, sizeof(float));
            */

            return co2Received;
        }

        // Vidage du buffer si problème de transmission
        while (_wire->available() > 0)
        {
            _wire->read();
        }

        Serial.println("[I2C Error]: Impossible de lire 4 octets.");
        return -1.0f; // Valeur sentinelle d'erreur
    }

private:
    TwoWire *_wire;
    static constexpr uint8_t I2C_ADDRESS = 0x10;
};
#endif // LED_I2C_H