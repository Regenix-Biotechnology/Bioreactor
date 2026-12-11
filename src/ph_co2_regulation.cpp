// pH -> CO2 regulation: rules in ph_co2_regulation.h and documentation/ARCHITECTURE.md (§ 5).
#include "ph_co2_regulation.h"
#include "main.h"
#include <math.h>

// ---------------------------------------------------------------------------- réglages
// Zone de pH visée (modifiable par PH_BAND=, sauvegardée).
static constexpr float PH_MIN_DEFAULT = 7.20f;
static constexpr float PH_MAX_DEFAULT = 7.40f;

// Le pH répond lentement au CO2 (Phase 2_2 : ~90 % du changement en ~9 h).
// On moyenne le pH et on ne décide qu'une fois par heure, par petits pas.
static constexpr unsigned long PH_SAMPLE_INTERVAL_MS = 10000UL;         // un échantillon de pH toutes les 10 s
static constexpr unsigned long PH_CO2_DECISION_INTERVAL_MS = 3600000UL; // une décision par heure
static constexpr unsigned long PH_MAX_AGE_MS = 15000UL;                 // lecture pH trop vieille = invalide
static constexpr unsigned int PH_MIN_SAMPLES = 30;                      // au moins 5 min de pH valide

// Modèle : pH = a - log10(CO2) (pente mesurée -0,96 à -1,02 par décade de CO2).
// Pour baisser le pH de dPH, il faut multiplier le CO2 par 10^dPH.
// On vise la zone avec une petite marge (0,05) pour ne pas osciller sur sa limite.
static constexpr float PH_TARGET_MARGIN = 0.05f;
static constexpr float CO2_TRIM_MAX_STEP_PPM = 10000.0f; // correction maximale par décision (par heure)
static constexpr float CO2_TRIM_LIMIT_PPM = 60000.0f;    // correction totale maximale autour de la consigne de base
static constexpr float CO2_SP_MIN_PPM = 40000.0f;        // consigne effective jamais en dessous
static constexpr float CO2_SP_MAX_PPM = 220000.0f;       // ni au-dessus
// Si le pH se rapproche déjà de la zone d'au moins cette valeur depuis la dernière décision,
// l'effet de la correction précédente est en cours : on attend (évite d'en rajouter).
static constexpr float PH_PROGRESS_SKIP = 0.03f;

// ---------------------------------------------------------------------------- état
static bool enabled = true;
static float phMin = PH_MIN_DEFAULT;
static float phMax = PH_MAX_DEFAULT;
static float trimPpm = 0.0f;     // correction en cours (sauvegardée)
static bool trimApplied = false; // correction appliquée à la chambre (en RUN)
static unsigned long lastSampleMs = 0;
static unsigned long lastDecisionMs = 0;
static float phSum = 0.0f;
static unsigned int phCount = 0;
static float lastDecisionPh = NAN; // pH moyen à la dernière décision
static float lastMeanPh = NAN;     // dernier pH moyen calculé (pour STATUS)

/** @brief pH reading usable for the mean: status OK, less than 15 s old, between 0 and 14. */
static bool isPhValid()
{
    const unsigned long ageMs = pHSensor.getAgeMs();
    const float ph = pHSensor.getPH();
    return pHSensor.getStatus() == ATLAS_STATUS_OK && ageMs != 0xFFFFFFFFUL && ageMs <= PH_MAX_AGE_MS &&
           isfinite(ph) && ph > 0.0f && ph < 14.0f;
}

/** @brief Save the correction ("co2Trim"): it is applied again after a reboot in RUN. */
static void saveTrim()
{
    bioreactorParameter.putFloat("co2Trim", trimPpm);
}

/** @brief Start a new averaging hour (samples cleared, decision timer restarted). */
static void resetWindow(unsigned long now)
{
    phSum = 0.0f;
    phCount = 0;
    lastDecisionMs = now;
}

/** @brief ";CO2_BASE_PPM=..;CO2_TRIM_PPM=..;CO2_SP_PPM=.." (effective setpoint = base + correction). */
static String co2Fields()
{
    return ";CO2_BASE_PPM=" + String(pressureChamber.getCO2BaseReference(), 0) +
           ";CO2_TRIM_PPM=" + String(trimPpm, 0) +
           ";CO2_SP_PPM=" + String(pressureChamber.getCO2Reference(), 0);
}

/** @brief Apply a new correction to the chamber, save it, print EVENT:PH_CO2:ADJUST. */
static void setTrim(float newTrim, const char *reason, float meanPh)
{
    trimPpm = newTrim;
    pressureChamber.setCO2Trim(trimPpm);
    saveTrim();
    Serial.println("EVENT:PH_CO2:ADJUST;REASON=" + String(reason) +
                   ";PH=" + (isfinite(meanPh) ? String(meanPh, 2) : String("NA")) +
                   ";PH_MIN=" + String(phMin, 2) + ";PH_MAX=" + String(phMax, 2) + co2Fields());
}

// ---------------------------------------------------------------------------- API
void beginPhCO2Regulation()
{
    enabled = bioreactorParameter.getBool("phCo2En", true);
    const float storedMin = bioreactorParameter.getFloat("phMin", PH_MIN_DEFAULT);
    const float storedMax = bioreactorParameter.getFloat("phMax", PH_MAX_DEFAULT);
    if (!setPhBand(storedMin, storedMax))
        setPhBand(PH_MIN_DEFAULT, PH_MAX_DEFAULT);
    trimPpm = bioreactorParameter.getFloat("co2Trim", 0.0f);
    if (!isfinite(trimPpm) || fabsf(trimPpm) > CO2_TRIM_LIMIT_PPM)
        trimPpm = 0.0f;
    trimApplied = false; // appliquée au premier passage en RUN (reprise après redémarrage)
    resetWindow(millis());
}

/**
 * @brief Called at every loop (main.cpp, before the chamber regulation). In RUN with the
 * regulation enabled: pH sample every 10 s, one decision per hour; otherwise the correction is
 * removed (EVENT:PH_CO2:RESET).
 */
void updatePhCO2Regulation()
{
    const unsigned long now = millis();

    // Hors RUN (ou régulation désactivée) : pas de correction, la consigne de base s'applique.
    if (bioreactorState != eBioreactorState::RUN || !enabled)
    {
        if (trimApplied || trimPpm != 0.0f)
        {
            trimPpm = 0.0f;
            trimApplied = false;
            pressureChamber.setCO2Trim(0.0f);
            saveTrim();
            Serial.println("EVENT:PH_CO2:RESET;REASON=" + String(enabled ? "STATE" : "DISABLED") + co2Fields());
        }
        lastDecisionPh = NAN;
        resetWindow(now);
        return;
    }

    if (!trimApplied)
    {
        // Entrée en RUN (ou reprise après redémarrage en RUN) : correction sauvegardée réappliquée.
        pressureChamber.setCO2Trim(trimPpm);
        trimApplied = true;
        lastDecisionPh = NAN;
        resetWindow(now);
        if (trimPpm != 0.0f)
            Serial.println("EVENT:PH_CO2:RESUMED" + co2Fields());
    }
    else if (pressureChamber.getCO2Trim() != trimPpm)
    {
        // La consigne de base a été changée (CO2=, culture) : la correction repart de zéro.
        trimPpm = pressureChamber.getCO2Trim();
        saveTrim();
        lastDecisionPh = NAN;
        resetWindow(now);
    }

    // Moyenne du pH sur l'heure.
    if (now - lastSampleMs >= PH_SAMPLE_INTERVAL_MS)
    {
        lastSampleMs = now;
        if (isPhValid())
        {
            phSum += pHSensor.getPH();
            phCount++;
        }
    }

    if (now - lastDecisionMs < PH_CO2_DECISION_INTERVAL_MS)
        return;

    if (phCount < PH_MIN_SAMPLES)
    {
        Serial.println("EVENT:PH_CO2:SKIPPED;REASON=PH_INVALID;SAMPLES=" + String(phCount) + co2Fields());
        resetWindow(now);
        return;
    }

    const float meanPh = phSum / phCount;
    lastMeanPh = meanPh;
    const float previousPh = lastDecisionPh;
    lastDecisionPh = meanPh;
    resetWindow(now);

    if (meanPh >= phMin && meanPh <= phMax)
        return; // dans la zone : on garde la correction actuelle

    const bool tooHigh = meanPh > phMax;
    // Le pH se rapproche déjà de la zone : la correction précédente agit encore, on attend.
    if (isfinite(previousPh) &&
        ((tooHigh && previousPh - meanPh >= PH_PROGRESS_SKIP) ||
         (!tooHigh && meanPh - previousPh >= PH_PROGRESS_SKIP)))
    {
        Serial.println("EVENT:PH_CO2:WAIT;PH=" + String(meanPh, 2) + ";PREVIOUS_PH=" + String(previousPh, 2) + co2Fields());
        return;
    }

    const float targetPh = tooHigh ? phMax - PH_TARGET_MARGIN : phMin + PH_TARGET_MARGIN;
    const float currentSp = pressureChamber.getCO2Reference();
    float step = currentSp * (powf(10.0f, meanPh - targetPh) - 1.0f);
    if (step > CO2_TRIM_MAX_STEP_PPM)
        step = CO2_TRIM_MAX_STEP_PPM;
    if (step < -CO2_TRIM_MAX_STEP_PPM)
        step = -CO2_TRIM_MAX_STEP_PPM;

    float newTrim = trimPpm + step;
    if (newTrim > CO2_TRIM_LIMIT_PPM)
        newTrim = CO2_TRIM_LIMIT_PPM;
    if (newTrim < -CO2_TRIM_LIMIT_PPM)
        newTrim = -CO2_TRIM_LIMIT_PPM;
    const float base = pressureChamber.getCO2BaseReference();
    if (base + newTrim > CO2_SP_MAX_PPM)
        newTrim = CO2_SP_MAX_PPM - base;
    if (base + newTrim < CO2_SP_MIN_PPM)
        newTrim = CO2_SP_MIN_PPM - base;

    if (fabsf(newTrim - trimPpm) < 1.0f)
    {
        Serial.println("EVENT:PH_CO2:LIMIT;PH=" + String(meanPh, 2) + co2Fields());
        return;
    }
    setTrim(newTrim, tooHigh ? "PH_HIGH" : "PH_LOW", meanPh);
}

bool isPhCO2RegulationEnabled()
{
    return enabled;
}

void setPhCO2RegulationEnabled(bool on)
{
    enabled = on;
    bioreactorParameter.putBool("phCo2En", on);
}

bool setPhBand(float newMin, float newMax)
{
    if (!isfinite(newMin) || !isfinite(newMax) || newMin < 5.0f || newMax > 9.0f || newMax - newMin < 0.05f)
        return false;
    phMin = newMin;
    phMax = newMax;
    bioreactorParameter.putFloat("phMin", phMin);
    bioreactorParameter.putFloat("phMax", phMax);
    return true;
}

float getPhMin()
{
    return phMin;
}

float getPhMax()
{
    return phMax;
}

String getPhCO2StatusFields()
{
    const unsigned long now = millis();
    const unsigned long elapsed = now - lastDecisionMs;
    const unsigned long nextS = bioreactorState == eBioreactorState::RUN && enabled && elapsed < PH_CO2_DECISION_INTERVAL_MS
                                    ? (PH_CO2_DECISION_INTERVAL_MS - elapsed) / 1000UL
                                    : 0;
    return "PH_CO2=" + String(enabled ? "ON" : "OFF") +
           ";ACTIVE=" + String(enabled && bioreactorState == eBioreactorState::RUN ? "1" : "0") +
           ";PH_MIN=" + String(phMin, 2) + ";PH_MAX=" + String(phMax, 2) +
           ";PH_MEAN=" + (phCount ? String(phSum / phCount, 2) : (isfinite(lastMeanPh) ? String(lastMeanPh, 2) : String("NA"))) +
           co2Fields() + ";NEXT_DECISION_S=" + String(nextS);
}