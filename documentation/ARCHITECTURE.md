# Architecture du firmware du bioréacteur (ESP32)

Ce document décrit l'organisation du code du dépôt **bioreactor** : où se trouve quoi, comment
les modules s'enchaînent et ce qu'il faut toucher pour ajouter une fonction. Pour le matériel
(cartes, bus, brochage), voir le document *Architecture physique et électronique* ; pour le
protocole série détaillé, voir les fichiers `*_serial_protocol.md` de ce dossier.

> Branche de référence : `feat/Air-CO2-regulation` (décembre 2026). `main` est en retard et doit
> être mise à jour par un merge de cette branche.

---

## 1. Vue d'ensemble

```
            USB (115200 bauds, lignes texte)
  Front Electron  <──────────────────────────────>  ESP32 (ce dépôt)
  (regenix-ui)                                         │
                                                       ├─ I2C ── IO expander (vannes, ventilateurs, LEDs debug)
                                                       │       ├ SHT40 (air enceinte)
                                                       │       ├ Atlas pH / Atlas RTD (eau)
                                                       │       ├ DFRobot O2 (chambre)
                                                       │       └ Arduino LED (0x10) : LEDs + CO2 enceinte (S8)
                                                       ├─ SPI ── 3 × TMC5041 (pompes péristaltiques)
                                                       ├─ RS485 n°1 ── GMP251 (CO2 chambre)
                                                       ├─ RS485 n°2 ── VisiFerm (O2 dissous + température)
                                                       ├─ GPIO 4  ── SSR chauffage
                                                       └─ GPIO 13 ── fin de course porte
```

Le firmware est une **boucle coopérative unique** (pas de FreeRTOS explicite) : chaque module
expose une fonction `update…()` non bloquante, appelée à chaque tour de `loop()`, qui décide
elle-même si c'est le moment d'agir (`millis()` + intervalle). Aucune fonction ne doit bloquer
plus de quelques centaines de millisecondes : le watchdog matériel est réglé à **60 s**.

---

## 2. Arborescence

| Dossier / fichier | Rôle |
|---|---|
| `src/main.cpp` | `setup()` et `loop()` : machine d'états (sorties de chaque état) puis appel des `update…()` |
| `src/bioreactor_controller.cpp` | Cœur : objets globaux (capteurs, pompes, contrôleurs), init, calibration des débits `FLOW_TEST`, sorties (`setPumpsSpeed`, `setValvesState`, `setFansState`, `setHeatersState`…), lecture des capteurs, impression `ENV`/`SENSORS`, préférences NVS |
| `src/serialReader.cpp` | Lecture et traitement de **toutes** les commandes série (`STATE=`, `CULTURE=`, `TEST_COND=`, `PH_CO2=`…) |
| `include/serial_protocol.h` | Petits outils de parsing (`STATUS?`, suffixe `#ID`) |
| `include/main.h`, `include/pins.h` | Constantes globales (ON/OFF, intervalles, baudrate) et brochage |
| `include/cleaning_sequence.h` | Enum des états `eBioreactorState`, cycles de nettoyage |

### Régulations et séquences

| Fichier | Rôle |
|---|---|
| `temperature_controller.*` | PID chauffage : consigne eau → puissance SSR (avec limite d'air) |
| `water_temperature.*` | Choix de la source de température de l'eau : Atlas RTD, sinon VisiFerm, sinon chauffage coupé |
| `pressure_chamber_controller.*` | Régulation O2 / CO2 de la chambre sous pression par impulsions + temps mort (mise à jour toutes les 60 s, CO2 prioritaire) |
| `ph_co2_regulation.*` | Régulation lente pH → correction (*trim*) de la consigne CO2 de la chambre |
| `co2_controller.*` | CO2 de l'**enceinte** (air du bioréacteur) : vanne `CO2_ATM` selon la mesure du S8 |
| `alarm_monitor.*` | Transforme les mesures en alarmes / avertissements (champs `ALARMS=`/`WARNINGS=` de `ENV`, événements `EVENT:ALARM:ON/OFF`) |
| `test_conditions.*` | Séquence de test `TEST_COND` : plans phase 2 et phase 3 (9 conditions chacun), reprise après reboot |
| `heat_test.*` | Test de chauffe `HEAT_TEST` |
| `TestSequence.*` | **Ancien** test de température (commandes `STATE_TEST=`), plus appelé par `loop()` : remplacé par `HEAT_TEST`, peut être supprimé |
| *(dans `bioreactor_controller.cpp`)* | Calibration des débits de gaz `FLOW_TEST` (O2 / CO2) de la chambre |

### Pilotes

| Fichier | Matériel |
|---|---|
| `tmc5041.*`, `stepper_motor.*` | Drivers moteurs SPI et pompes (facteurs ml/min → vitesse, calibrés) |
| `ioExpander.*` | PI4IOE5V6524 (0x23) : eFuses des vannes, ventilateurs, LEDs debug (avec 1 nouvel essai en cas d'échec) |
| `gmp251.*` | Capteur CO2 Vaisala GMP251 (RS485 n°1) |
| `VisiFermRS485.cpp`, `visiferm_RS485.h` | Sonde Hamilton VisiFerm, Modbus RTU (RS485 n°2), calibration DO |
| `AtlasBase.*`, `AtlasPHSensor.*`, `AtlasTempSensor.*` | Sondes Atlas EZO pH et RTD (I2C) |
| `O2Sensor.*` | DFRobot O2 (I2C 0x70) |
| `SHT40.*` | Température / humidité de l'air de l'enceinte |
| `ledI2C.h` | Échange avec l'Arduino des LEDs : envoi de 4 octets d'état, lecture du CO2 enceinte (float) |
| `ssr_relay.*` | Relais statique du chauffage |
| `limitSwitch.h` | Fin de course de la porte |
| `watchdog.*` | Watchdog matériel 60 s |

`example.*` est un reste du modèle de projet ; `test/cleaning_sequence_test.cpp` contient les
tests unitaires de la séquence de nettoyage (`pio test`).

---

## 3. La boucle principale

`setup()` : `Serial.begin(115200)`, `Wire.begin(21, 22)`, `beginBioreactorController()`
(capteurs, drivers, lecture des préférences NVS, reprise d'un test en cours), puis watchdog.

`loop()` :

1. **Machine d'états** : un `switch (bioreactorState)` applique les sorties de l'état courant
   (pompes, vannes, ventilateurs, chambre, chauffage) et gère les fins d'étape temporisées
   (nettoyage, retour, changement de milieu…).
2. **Mises à jour**, dans cet ordre :

| Ordre | Fonction | Période |
|---|---|---|
| 1 | `updateSensors()` | selon capteur (~1 s) |
| 2 | `reportDoCalibration()` | événements de calibration DO |
| 3 | `printBioreactorStateToSerial()` | 1 s : lignes `ENV;…` et `SENSORS;…` |
| 4 | `updateTemperatureController()` | 1 s |
| 5 | `updatePhCO2Regulation()` | échantillon / 10 s, décision / heure |
| 6 | `updatePressureChamberController()` | 60 s (temps de réponse du GMP251) |
| 7 | `updateAlarmMonitor()` | 1 s |
| 8 | `updateLEDState()` | 1 s (I2C vers l'Arduino) |
| 9 | `receiveSerialCommand()` | chaque tour |
| 10 | `updateCO2Controller()` | lecture 2 s, impulsions à chaque tour (CO2 enceinte) |
| 11 | `kickWatchDog()` | chaque tour |

**Règle** : toutes les impressions série « de fond » passent par
`printBioreactorStateToSerial()` ; les autres modules n'impriment que des réponses (`OK:` /
`ERR:`) ou des événements (`EVENT:…`).

---

## 4. États du bioréacteur

Enum `eBioreactorState` (`include/cleaning_sequence.h`). La valeur numérique est celle envoyée
par `STATE=<n>` et dans `ENV;STATE=<n>`.

| n | État | Résumé |
|---|---|---|
| 0 | `IDLE` | Tout coupé |
| 1 | `APPROV` | Remplissage en milieu (pompe approv) |
| 2 | `PREPARE` | Préparation avant culture |
| 3 | `RUN` | Culture : circulation, pompes de culture, chambre régulée, chauffage |
| 4 | `CELL_RETURN` | Retour du milieu / fin de culture |
| 5–7 | `CLEANING_APPROV / _CIRCULATION / _RETURN` | Étapes d'un cycle de nettoyage |
| 13 | `TEST` | Tests : sorties libres, `FLOW_TEST`, `HEAT_TEST`, `TEST_COND` |
| 17 | `TRASH` | Vidange |
| 18–19 | `MEDIA_CHANGE_TRASH / _APPROV` | Changement de milieu |
| 20–21 | `CLEANING_WAITING_WATER / _DETERGENT` | Attente de l'opérateur (eau / détergent) |
| 22 | `ASSEMBLY` | Montage / démontage (autoclave) : vannes process ouvertes, le reste coupé |

L'état est sauvegardé en NVS ; au démarrage, `getSafeStartupState()` ramène les états
transitoires (nettoyage, vidange…) vers un état sûr. Le cycle de nettoyage complet
(PRE_RINSE → DETERGENT → RINSE) est décrit en tête de `cleaning_sequence.h` et dans
`cleaning_serial_protocol.md`.

---

## 5. Régulations

### Température
`water_temperature` choisit la source (Atlas RTD, sinon VisiFerm, sinon aucune → chauffage
coupé, `EVENT:TEMP:SOURCE=…`). `TemperatureController` (PID) calcule la puissance du SSR.
`setHeatersState()` coupe le chauffage si l'air dépasse `AIR_TEMP_MAX_C` (42 °C). Schéma :
`temperature_control_loop.png`.

### Chambre sous pression (O2 / CO2)
`PressureChamberController::update()` toutes les 60 s : une seule vanne à la fois, impulsion
courte puis temps mort ; CO2 prioritaire, O2 corrigé quand le CO2 est dans sa bande (ou après
un tour de garde). Les consignes sont dans l'unité **brute** des capteurs (ppm du GMP251 sous
pression, % du DFRobot). Seuils d'injection recentrés en décembre 2026 :
`CO2_INJECT_BELOW = 10000 ppm`, `O2_INJECT_BELOW = 3 %` sous la consigne.
Chaque décision est imprimée : `CHAMBER_VALVES;O2=…;CO2=…;AIR=…;OUTPUTS=OK|ERROR`.

### pH → CO2 (`ph_co2_regulation`)
Uniquement en `RUN` et si `PH_CO2=ON`. Un échantillon de pH toutes les 10 s, une décision par
heure (≥ 30 échantillons valides). Si la moyenne sort de la bande `PH_MIN..PH_MAX` (± 0,05),
correction de la consigne CO2 : `pas = consigne × (10^(moyenne − cible) − 1)`, limité à
± 10 000 ppm par décision, *trim* total limité à ± 60 000 ppm, consigne effective bornée
40 000–220 000 ppm. Pas de correction si le pH évolue déjà dans le bon sens (≥ 0,03).
Événements : `EVENT:PH_CO2:ADJUST | WAIT | LIMIT | SKIPPED | RESET`.

### CO2 de l'enceinte (`co2_controller`)
Le CO2 de l'air de l'enceinte est mesuré par le Senseair S8 branché sur l'Arduino et lu en
I2C toutes les 2 s (`ledI2C.getCO2Value()`, en %, -1 si la lecture échoue). La vanne `CO2_ATM`
(sortie 3 de l'IO expander) injecte par impulsions, au plus une toutes les 10 s : 500 ms à plus
de 0,5 % sous la consigne, puis une impulsion proportionnelle à l'écart (150 → 500 ms), vanne
fermée à partir de consigne − 0,05 %.

- Régulé **uniquement en RUN et pendant une séquence `TEST_COND`** ; vanne fermée ailleurs.
- Consigne `AIR_CO2=<pct>` (0 à 8 %, 0 = pas d'injection), sauvegardée (`airCo2Sp`, 4,5 % par
  défaut) ; `AIR_CO2=STATUS` donne l'état. Pendant un `TEST_COND`, la condition impose sa
  propre consigne (plan phase 3), puis la consigne utilisateur est rétablie.
- Mesure invalide (-1, hors 0–10 %, plus vieille que 10 s) → vanne fermée.
- Sécurité : à pleine injection, si la mesure ne monte pas de 0,1 % en 30 min (bouteille vide,
  ligne non branchée, capteur saturé ou figé), l'injection s'arrête :
  `EVENT:AIR_CO2:FAULT;REASON=NO_RISE` et avertissement `AIR_CO2_FAULT`, effacé par une nouvelle
  consigne ou une nouvelle condition de test.
- Ligne `ENV` : `BIO_AIR_CO2_PCT`, `BIO_AIR_CO2_SP_PCT`, `BIO_AIR_CO2_VALID`,
  `BIO_AIR_CO2_OPEN_S` (temps d'ouverture cumulé de la vanne depuis le démarrage).

Le capteur est un S8 5 % (004-0-0017) : depuis décembre 2026 l'Arduino convertit
`raw / 1000` (avant : `raw × 5,5 / 10000`, soit 0,55 × la vraie valeur) et envoie -1 si le S8 ne
répond plus depuis 15 s. Pendant la phase 2, la mesure est restée figée à 1,12 % pendant
plusieurs jours : à vérifier avec le pré-test de la phase 3 (capteur dans un incubateur à 5 %).

---

## 6. Sécurité et alarmes

- **Watchdog** 60 s (`watchdog.cpp`) : redémarrage si la boucle se bloque.
- **Chauffage** : coupé si pas de température d'eau valide, si l'air > 42 °C, hors des états
  qui chauffent ; `ERR:TEMP:OVERTEMP` si l'eau dépasse la consigne + 1 °C.
- **Sorties** : chaque commande de l'IO expander est réessayée une fois ; en cas d'échec,
  `ERR:IO:…` et avertissement `IO_OUTPUT_FAILURE`.
- **Nettoyage** : arrêt sur erreur (`failCleaningSequence`) avec code (`getLastCleaningErrorCode`).
- **Alarm monitor** : liste complète en tête de `alarm_monitor.h`. Une condition doit durer un
  certain temps pour se déclencher et être fausse 30 s pour s'effacer. `ALARM=STATUS` donne
  l'état, `ALARM=ACK` acquitte les alarmes verrouillées (`CLEANING_ERROR`).
- **LEDs** : `updateLEDState()` envoie à l'Arduino porte / mode / niveau d'alarme / progression ;
  l'Arduino passe en rouge lent s'il ne reçoit plus rien pendant 5 s.

---

## 7. Paramètres persistants (NVS)

Espace `Preferences` **`bioreactor`** (objet `bioreactorParameter`) :

| Clé | Contenu |
|---|---|
| `state` | Dernier état du bioréacteur |
| `temperature`, `CO2`, `O2`, `ph`, `do` | Consignes / calibrations de base |
| `cultureCfg` | Consignes de culture (`CULTURE=`) |
| `runPumps` | Vitesses des pompes en RUN (`RUN_PUMPS=`) |
| `co2Trim`, `phCo2En`, `phMin`, `phMax` | Régulation pH → CO2 (trim courant, activation, bande) |
| `airCo2Sp` | Consigne du CO2 de l'enceinte (`AIR_CO2=`) |
| `tcPlan` | Plan de la séquence `TEST_COND` (2 = phase 2, 3 = phase 3) |
| `tcActive`, `tcStep`, `tcStepMs`, `tcSeqMs`, `tcO2Sv`, `tcCO2Sv` | Progression de `TEST_COND` (reprise après reboot) |
| `htActive`, `htStep`, `htSp` | Progression de `HEAT_TEST` |

Pour remettre à zéro : effacer la flash (`pio run -t erase`) puis reflasher.

---

## 8. Protocole série (résumé)

- **Sens front → ESP32** : une commande par ligne, éventuellement suivie de `#<id>` pour
  corréler la réponse. Exemples : `STATE=3`, `CULTURE=…`, `RUN_PUMPS=…`, `PH_CO2=ON`,
  `PH_BAND=7.2,7.4`, `AIR_CO2=5`, `TEST_COND=PLAN,3`, `TEST_COND=START`, `HEAT_TEST=START`, `FLOW_TEST=AUTO_CO2`,
  `CLEANING=…`, `ALARM=ACK`, `STATUS?`.
- **Sens ESP32 → front** :
  - `ENV;…` et `SENSORS;…` chaque seconde (télémétrie, voir `sensor_telemetry_serial_protocol.md`) ;
  - `OK:<commande>` / `ERR:<commande>:<raison>` en réponse ;
  - `EVENT:<module>:<événement>;…` pour ce qui arrive sans commande ;
  - `STATUS;…` en réponse à `STATUS?`.

Le front s'appuie sur ces préfixes : **ne jamais renommer un champ** sans modifier
`SerialService.js` / les pages du front et le simulateur du mode démo.

---

## 9. Ajouter une commande ou un champ : checklist

1. **Firmware** : traiter la commande dans `serialReader.cpp` (réponse `OK:`/`ERR:`), coder la
   fonction dans le module concerné, ajouter le champ éventuel dans
   `printBioreactorStateToSerial()`.
2. Si la valeur doit survivre à un reboot : nouvelle clé NVS (≤ 15 caractères) dans
   `bioreactorParameter`, chargée dans `beginBioreactorController()`.
3. **Front (regenix-ui)** : parsing dans `electron/serial/SerialService.js`, affichage dans la
   page concernée, textes dans `src/i18n/fr.js` (+ `npm run i18n:check`).
4. **Mode démo** : reproduire la commande dans `electron/demo/DemoBioreactor.js` et ajouter un
   test dans `DemoBioreactor.test.js`.
5. **Docs** : mettre à jour le `*_serial_protocol.md` concerné et ce fichier.

---

## 10. Conventions

Voir `coding_practices.md` (nommage, enums en `e…`, commentaires Doxygen, une branche + PR par
fonction). En plus, dans ce code :

- pas de `delay()` dans la boucle : intervalles en `millis()` ;
- une sortie matérielle n'est écrite que via les fonctions `set…State()` / `setPumpsSpeed()`
  de `bioreactor_controller.cpp` (elles gèrent l'échec I2C et l'alarme) ;
- commentaires du code en anglais ;
- messages de commit récents au format `type(portée): description` en français
  (ex. `fix(pompes): facteur final après calibration des pompes`).