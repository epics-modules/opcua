#include <cstdio>
#include <cstdlib>

#include "dbAccess.h"
#include "dbLock.h"
#include "epicsEvent.h"
#include "epicsExit.h"
#include "epicsThread.h"
#include "iocsh.h"

namespace {

// Test support: block the processing of a record
//   e2eStall <record>   lock the record (its lock set) from a separate thread
//   e2eRelease          unlock it again
// While locked, incoming values stay in the record's queue.

epicsEventId stallRelease = nullptr;

void stallThread(void *arg)
{
    dbCommon *prec = static_cast<dbCommon *>(arg);
    dbScanLock(prec);
    printf("e2eStall: %s blocking\n", prec->name);
    fflush(stdout);
    epicsEventWaitWithTimeout(stallRelease, 60.0);
    // Print before unlocking: the tests look for the record's output after this line
    printf("e2eStall: %s released\n", prec->name);
    fflush(stdout);
    dbScanUnlock(prec);
}

const iocshArg stallArg0 = {"record name", iocshArgString};
const iocshArg *const stallArgs[1] = {&stallArg0};
const iocshFuncDef stallFuncDef = {"e2eStall", 1, stallArgs};

void stallCallFunc(const iocshArgBuf *args)
{
    DBADDR addr;
    if (!args[0].sval || dbNameToAddr(args[0].sval, &addr)) {
        printf("e2eStall: record not found\n");
        return;
    }
    epicsThreadCreate("e2eStall", epicsThreadPriorityMedium,
                      epicsThreadGetStackSize(epicsThreadStackSmall),
                      stallThread, addr.precord);
}

const iocshFuncDef releaseFuncDef = {"e2eRelease", 0, nullptr};

void releaseCallFunc(const iocshArgBuf *)
{
    epicsEventSignal(stallRelease);
}

} // namespace

int main(int argc, char *argv[])
{
    stallRelease = epicsEventCreate(epicsEventEmpty);
    iocshRegister(&stallFuncDef, stallCallFunc);
    iocshRegister(&releaseFuncDef, releaseCallFunc);

    if (argc >= 2) {
        iocsh(argv[1]);
        epicsThreadSleep(0.2);
    }

    iocsh(nullptr);

    epicsExit(0);
    return EXIT_SUCCESS;
}
