#ifndef SERIAL_PROTOCOL_H
#define SERIAL_PROTOCOL_H

/**
 * Small helpers of the serial protocol, without Arduino dependency (also used by the unit tests).
 */

#include <stddef.h>
#include <stdint.h>

/**
 * @brief Split "COMMAND;ID=<n>" into the command and its numeric identifier.
 *
 * The front adds ";ID=<n>" to the commands whose answer it waits for; the firmware echoes it
 * in OK: / ERR: / STATUS lines so the front can match the answer.
 * @param line          received line (without the end of line)
 * @param length        length of line
 * @param commandLength [out] length of the command part (whole line if there is no ID)
 * @param hasId         [out] true if a valid ";ID=<n>" suffix was found
 * @param id            [out] the identifier
 * @return false if the line has a malformed suffix (several ';', ID not numeric, overflow);
 *         a line without ';' is valid (hasId = false).
 */
inline bool extractCommandId(
    const char *line,
    size_t length,
    size_t &commandLength,
    bool &hasId,
    uint32_t &id)
{
    commandLength = length;
    hasId = false;
    id = 0;

    size_t separator = length;
    for (size_t i = 0; i < length; ++i)
    {
        if (line[i] == ';')
        {
            if (separator != length)
                return false;
            separator = i;
        }
    }

    if (separator == length)
        return true;

    if (length - separator < 5 ||
        line[separator + 1] != 'I' ||
        line[separator + 2] != 'D' ||
        line[separator + 3] != '=' ||
        separator + 4 == length)
        return false;

    uint32_t parsedId = 0;
    for (size_t i = separator + 4; i < length; ++i)
    {
        const char digit = line[i];
        if (digit < '0' || digit > '9')
            return false;

        const uint32_t value = static_cast<uint32_t>(digit - '0');
        if (parsedId > (UINT32_MAX - value) / 10)
            return false;
        parsedId = parsedId * 10 + value;
    }

    commandLength = separator;
    hasId = true;
    id = parsedId;
    return true;
}

/** @brief true if the command is exactly "STATUS?" (full status requested by the front). */
inline bool isStatusQuery(const char *command, size_t length)
{
    static const char query[] = "STATUS?";
    if (length != sizeof(query) - 1)
        return false;
    for (size_t i = 0; i < length; ++i)
    {
        if (command[i] != query[i])
            return false;
    }
    return true;
}

#endif