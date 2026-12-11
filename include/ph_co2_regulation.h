#ifndef PH_CO2_REGULATION_H
#define PH_CO2_REGULATION_H

#include <Arduino.h>

/**
 * Régulation du pH par la consigne de CO2 (boucle externe, lente).
 *
 * La chambre reste régulée sur sa consigne CO2. En RUN, quand le pH moyen sort de sa zone
 * [PH_MIN ; PH_MAX] (7,20 - 7,40 par défaut), la consigne CO2 est corrigée :
 *   - pH trop haut  -> plus de CO2 ;
 *   - pH trop bas   -> moins de CO2.
 * Dans la zone, la correction est conservée telle quelle.
 *
 * Commandes : PH_CO2=ON|OFF|STATUS, PH_BAND=<min>,<max>
 * Événement : EVENT:PH_CO2:ADJUST;...
 */

void beginPhCO2Regulation();  // à appeler après le chargement des consignes (beginBioreactorPreferences)
void updatePhCO2Regulation(); // à appeler dans la boucle principale

bool isPhCO2RegulationEnabled();
void setPhCO2RegulationEnabled(bool enabled);
bool setPhBand(float phMin, float phMax); // false si les valeurs sont invalides
float getPhMin();
float getPhMax();
String getPhCO2StatusFields(); // "PH_CO2=ON;PH_MIN=7.20;..."

#endif // PH_CO2_REGULATION_H