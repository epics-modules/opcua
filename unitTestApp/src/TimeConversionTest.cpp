/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#include <limits>
#include <gtest/gtest.h>

#include <epicsTypes.h>
#include <epicsTime.h>

#include "timeConversion.h"

namespace {

using namespace DevOpcua;

const epicsInt64 ticksPerSec = 10000000LL;
// OPC UA DateTime of the POSIX epoch (1970-01-01) and the EPICS epoch (1990-01-01)
const epicsInt64 posixEpoch = 11644473600LL * ticksPerSec;
const epicsInt64 epicsEpoch = posixEpoch + epicsInt64(POSIX_TIME_AT_EPICS_EPOCH) * ticksPerSec;
// 2020-01-01 12:00:00 UTC
const epicsUInt32 posix2020 = 1577880000u;
const epicsInt64 ua2020 = posixEpoch + epicsInt64(posix2020) * ticksPerSec;
// Largest EPICS time stamp: 0xffffffff s past the EPICS epoch (in 2126)
const epicsInt64 epicsMax = epicsEpoch + 0xffffffffLL * ticksPerSec;

void expectTimeStamp(const epicsTimeStamp &ts, epicsUInt32 secPastEpoch, epicsUInt32 nsec)
{
    EXPECT_EQ(ts.secPastEpoch, secPastEpoch);
    EXPECT_EQ(ts.nsec, nsec);
    // must be accepted by epicsTime (throws std::logic_error if nsec >= 1e9)
    EXPECT_NO_THROW(epicsTime t(ts));
}

TEST(TimeConversionTest, ValidTime_Converted) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(ua2020), posix2020 - POSIX_TIME_AT_EPICS_EPOCH, 0);
}

TEST(TimeConversionTest, ValidTimeWithFraction_NsecCorrect) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(ua2020 + 1234567), posix2020 - POSIX_TIME_AT_EPICS_EPOCH,
                    123456700);
}

TEST(TimeConversionTest, ValidTimeWithPicoseconds_NsecCorrect) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(ua2020 + 1234567, 4200), posix2020 - POSIX_TIME_AT_EPICS_EPOCH,
                    123456742);
}

TEST(TimeConversionTest, LastTickOfSecondWithMaxPicoseconds_NsecBelowOneSecond) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(ua2020 + ticksPerSec - 1, 9999),
                    posix2020 - POSIX_TIME_AT_EPICS_EPOCH, 999999999);
}

TEST(TimeConversionTest, InvalidPicoseconds_Limited) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(ua2020 + ticksPerSec - 1, 65535),
                    posix2020 - POSIX_TIME_AT_EPICS_EPOCH, 999999999);
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(ua2020, 10000), posix2020 - POSIX_TIME_AT_EPICS_EPOCH, 99);
}

TEST(TimeConversionTest, EpicsEpoch_Zero) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(epicsEpoch), 0, 0);
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(epicsEpoch + 1, 1), 0, 100);
}

TEST(TimeConversionTest, BeforeEpicsEpoch_SaturatedToEpicsEpoch) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(epicsEpoch - 1, 9999), 0, 0);
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(posixEpoch + 1234567), 0, 0);
}

TEST(TimeConversionTest, NullTime_SaturatedToEpicsEpoch) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(0), 0, 0);
}

TEST(TimeConversionTest, NegativeTime_SaturatedToEpicsEpoch) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(-1), 0, 0);
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(-1234567), 0, 0);
    // 0001-01-01 00:00:00.1234567
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(-504911232000000000LL + 1234567, 4200), 0, 0);
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(std::numeric_limits<epicsInt64>::min(), 9999), 0, 0);
}

TEST(TimeConversionTest, LargestEpicsTime_Converted) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(epicsMax + ticksPerSec - 1, 9999), 0xffffffffu, 999999999);
}

TEST(TimeConversionTest, AfterLargestEpicsTime_Saturated) {
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(epicsMax + ticksPerSec), 0xffffffffu, 999999999);
    // OPC UA "end of time" (MaxDateTime)
    expectTimeStamp(uaDateTimeToEpicsTimeStamp(std::numeric_limits<epicsInt64>::max(), 9999),
                    0xffffffffu, 999999999);
}

} // namespace
