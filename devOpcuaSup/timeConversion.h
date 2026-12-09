/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#ifndef DEVOPCUA_TIMECONVERSION_H
#define DEVOPCUA_TIMECONVERSION_H

#include <epicsTypes.h>
#include <epicsTime.h>

namespace DevOpcua {

/**
 * @brief Convert an OPC UA DateTime to an EPICS time stamp.
 *
 * An OPC UA DateTime is a signed 64-bit count of 100ns intervals since
 * 1601-01-01 00:00 UTC; the picoseconds fields of a DataValue add
 * 10ps intervals (0..9999).
 *
 * Values that cannot be represented as an EPICS time stamp are saturated:
 * times before the EPICS epoch (1990-01-01, including the OPC UA null
 * time 0 and negative values) result in the EPICS epoch,
 * times after the largest EPICS time stamp (in year 2126) in that one.
 * Picoseconds values out of range (> 9999) are limited to 9999.
 * The result is always a valid epicsTimeStamp (nsec < 1e9).
 *
 * @param dt  time stamp in OPC UA DateTime representation
 * @param pico10  additional picoseconds, in 10ps intervals
 *
 * @return EPICS time stamp
 */
inline epicsTimeStamp
uaDateTimeToEpicsTimeStamp (const epicsInt64 dt, const epicsUInt16 pico10 = 0)
{
    const epicsInt64 ticksPerSec = 10000000LL;                   // 100ns intervals
    const epicsInt64 secsFrom1601To1970 = 11644473600LL;
    const epicsInt64 epicsEpoch
        = (secsFrom1601To1970 + static_cast<epicsInt64>(POSIX_TIME_AT_EPICS_EPOCH)) * ticksPerSec;
    const epicsUInt32 maxSecs = 0xffffffffu;

    epicsTimeStamp ts = {0, 0};
    if (dt < epicsEpoch)
        return ts;
    const epicsInt64 sinceEpoch = dt - epicsEpoch;               // >= 0, no overflow
    const epicsInt64 secs = sinceEpoch / ticksPerSec;
    if (secs > static_cast<epicsInt64>(maxSecs)) {
        ts.secPastEpoch = maxSecs;
        ts.nsec = 999999999u;
        return ts;
    }
    ts.secPastEpoch = static_cast<epicsUInt32>(secs);
    ts.nsec = static_cast<epicsUInt32>(sinceEpoch % ticksPerSec) * 100u
              + (pico10 > 9999 ? 9999u : pico10) / 100u;         // <= 999999999
    return ts;
}

} // namespace DevOpcua

#endif // DEVOPCUA_TIMECONVERSION_H
