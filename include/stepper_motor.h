#ifndef STEPPER_MOTOR_H
#define STEPPER_MOTOR_H

#include <Arduino.h>
#include "tmc5041.h"

typedef enum
{
    MOTOR_1 = 0,
    MOTOR_2,
    MOTOR_NAME_MAX
} eMotorName;

/**
 * @brief Class to control the individual motors from a TMC5041 drive using a DriveTmc5041 object
 * that needs to be previously created and passed to the StepperMotor controller
 *
 * Link to the datasheet:
 *  https://www.analog.com/media/en/technical-documentation/data-sheets/TMC5041_datasheet_rev1.16.pdf
 */
class StepperMotor
{
public:
    /**
     * @param rpmPerMlMin Calibration de la pompe : tours/min du moteur pour 1 ml/min.
     *        Propre à chaque pompe (tête + tuyau). Mesure : débit réel par pesée, puis
     *        nouveau facteur = facteur actuel × consigne / débit mesuré.
     */
    StepperMotor(DriveTmc5041 *drive_handle, eMotorName motorName, float rpmPerMlMin = DEFAULT_RPM_PER_ML_MIN);

    // Facteur commun utilisé jusqu'au 2026-12-03 pour toutes les pompes (juste pour les têtes 6 rouleaux).
    static constexpr float DEFAULT_RPM_PER_ML_MIN = 2.128f;
    // Calibrations mesurées le 2026-12-03 par pesée sur 5 min, tuyaux d'origine.
    static constexpr float CIRCULATION_RPM_PER_ML_MIN = 1.124f; // tête 4 rouleaux : 50 ml/min demandés -> 82,4 mesurés avec 2.128
    static constexpr float APPROV_RPM_PER_ML_MIN = 1.124f;      // tête 4 rouleaux, non mesurée : même valeur que la circulation (à vérifier)
    static constexpr float CULTURE_1_RPM_PER_ML_MIN = 2.356f;   // tête 6 rouleaux : 10 ml/min demandés -> 9,20 mesurés avec 2.128
    static constexpr float CULTURE_2_RPM_PER_ML_MIN = 2.263f;   // tête 6 rouleaux : 20 ml/min demandés -> 20,53 mesurés avec 2.128

    eMotorStatus begin();
    eMotorStatus setSpeed(float speed, uint16_t microStep);
    eMotorStatus stop();
    void setPumpSpeed(float speed, uint16_t microStep);
    void setAMAX(uint32_t amax);

private:
    static constexpr uint8_t CONFIG_MSG_SIZE = 15;
    static constexpr uint32_t RUNNING_TORQUE = 0x00060F06; // 0x8F82; // Torque of the motor while running (half of the default torque) //1 1F04  0x00060F08

    float targetPumpSpeed;
    uint16_t microstep;

    // Variables membres à ajouter à votre classe / contexte
    uint32_t _rampStartTime = 0;
    bool _isRamping = false;
    const uint32_t RAMP_DURATION_MS = 120000; // 2 minutes = 120 000 ms
    float _startSpeed = 0.0f;                 // Vitesse d'origine au moment où le ramp-up commence
    float _lastTargetSpeed = 0.0f;
    float _currentCalculatedSpeed = 0.0f; // Vitesse courante calculée
    float _lastRequestedTarget = 0.0f;    // Garde en mémoire la consigne demandée

    float speed = 0.0f;

    float _rpmPerMlMin; // calibration propre à la pompe (tête + tuyau)

    static const uint8_t MOTOR_DRV_IHOLD_IRUN_ADDR[MOTOR_NAME_MAX];
    static const uint8_t MOTOR_DRV_AMAX_ADDR[MOTOR_NAME_MAX];
    static const uint8_t MOTOR_DRV_VMAX_ADDR[MOTOR_NAME_MAX];
    static const uint8_t MOTOR_DRV_XTARGET_ADDR[MOTOR_NAME_MAX];
    static const uint8_t MOTOR_DRV_XACTUAL_ADDR[MOTOR_NAME_MAX];
    static const uint8_t MOTOR_DRV_SET_SPEED_ADDR[MOTOR_NAME_MAX];
    static const uint8_t MOTOR_DRV_SET_MODE_ADDR[MOTOR_NAME_MAX];
    static const uint8_t SET_SPEED_CONFIG_MSG_ADDR_LIST[MOTOR_NAME_MAX][CONFIG_MSG_SIZE];
    static const uint32_t SET_SPEED_CONFIG_MSG_DATA_LIST[CONFIG_MSG_SIZE];
    static const uint32_t SET_SPEED_CONFIG_MSG_DATA_LIST_32[CONFIG_MSG_SIZE];

    static constexpr float FREQ_CLOCK = 16000000.0f;     // 13.3 * (10 ^ 6);
    static constexpr float DEGREE_PER_STEP = 1.8;        // datasheet kamoer
    static constexpr uint16_t MICRO_STEP_PER_STEP = 256; // datasheet p.30

    // tr/min -> registre de vitesse du TMC5041 (200 pas/tour, 256 micro-pas)
    static constexpr float RPM_TO_REG = (MICRO_STEP_PER_STEP * 200 / 60.0f) * (16777216 / FREQ_CLOCK);

    DriveTmc5041 *_drive_handle;
    eMotorName _motorName;
    bool _isInit;
};

#endif // STEPPER_MOTOR_H