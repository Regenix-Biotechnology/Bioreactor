#ifndef SERIAL_READER_H
#define SERIAL_READER_H

#include "main.h"
#include "bioreactor_controller.h"

/**
 * @brief Read the USB serial port and run the complete command lines (one command per line,
 * optional ";ID=<n>" suffix echoed in the answer). Every command of the protocol is handled in
 * serialReader.cpp; the answer is OK:<command> or ERR:<module>:<reason>.
 */
void receiveSerialCommand();

/** @brief Print the progress / result of a DO (VisiFerm) calibration started with CALIB-DO=0 / CALIB-DO=100. */
void reportDoCalibration();

#endif