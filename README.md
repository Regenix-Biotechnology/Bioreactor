# Regenix Biotechnologies – Firmware du bioréacteur

Code **bas niveau** du bioréacteur REGENIX, exécuté sur l'**ESP32-WROOM-32E** de la carte
principale : machine d'états du procédé (remplissage, culture, retour, nettoyage, changement de
milieu…), régulations (température, O2/CO2 de la chambre sous pression, pH → CO2, CO2 de
l'enceinte), alarmes et protocole série avec le front [regenix-ui].

## Prérequis

- [VS Code](https://code.visualstudio.com/) avec les extensions
  [PlatformIO](https://marketplace.visualstudio.com/items?itemName=platformio.platformio-ide) et
  [C/C++](https://marketplace.visualstudio.com/items?itemName=ms-vscode.cpptools).
- Un câble USB-C vers le port de la carte principale (FT232RL isolé).

## Compiler et flasher

1. Ouvrir le dossier du dépôt dans VS Code (PlatformIO détecte `platformio.ini`,
   environnement `mhetesp32devkit`).
2. **Fermer l'application du bioréacteur (regenix-ui)** (elle occupe le port série).
3. Barre PlatformIO : *Build* (✓) puis *Upload* (→). En ligne de commande :

```bash
pio run                 # compiler
pio run -t upload       # flasher
pio device monitor      # moniteur série (115200 bauds)
pio test                # tests unitaires (dossier test/)
```

Au démarrage, la carte imprime `Hello, World!` puis les lignes `ENV;…` / `SENSORS;…` chaque
seconde. On peut envoyer les commandes à la main dans le moniteur (ex. `STATUS?`, `STATE=0`).

> `pio run -t erase` efface aussi les paramètres sauvegardés (consignes, calibrations, état) :
> à n'utiliser que pour repartir de zéro.

## Branches

| Branche | Contenu |
|---|---|
| `feat/Air-CO2-regulation` | **Branche à jour** (décembre 2026) : alarmes, LEDs, pH → CO2, pompes calibrées, tests |
| `main` | En retard : à mettre à jour par une PR depuis la branche ci-dessus |

Règles de travail : une branche par fonction, PR relue avant merge (voir
`documentation/coding_practices.md`).

## Documentation

| Fichier | Contenu |
|---|---|
| [`documentation/ARCHITECTURE.md`](documentation/ARCHITECTURE.md) | **À lire en premier** : modules, boucle, états, régulations, NVS, checklist pour ajouter une commande |
| `documentation/sensor_telemetry_serial_protocol.md` | Lignes `ENV` / `SENSORS` |
| `documentation/culture_serial_protocol.md` | Lancement de culture, états, pompes |
| `documentation/cleaning_serial_protocol.md` | Séquence de nettoyage |
| `documentation/sensor_calibration_serial_protocol.md` | Calibrations pH / DO |
| `documentation/coding_practices.md` | Règles de code et de git |
| `documentation/temperature_control_loop.png` | Schéma de la boucle de température |

`documentation/pin_usage.xlsx` est **obsolète** : le brochage à jour est dans `include/pins.h`
et dans le document *Architecture physique et électronique*.

## Dépôts liés

- [**regenix-ui**](https://github.com/Regenix-Biotechnology/regenix-ui) : application Electron/Vue du PC du bioréacteur (affichage, commandes,
  base de données, mode démo).
- [**arduino_led**](https://github.com/Regenix-Biotechnology/arduino_led) : Arduino Uno esclave I2C (0x10) qui pilote les bandeaux LED et lit le
  CO2 de l'enceinte (Senseair S8).
- Dépôt Altium du PCB de la carte principale.

[regenix-ui]: https://github.com/Regenix-Biotechnology/regenix-ui