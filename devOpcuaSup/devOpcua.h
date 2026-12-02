/*************************************************************************\
* Copyright (c) 2018-2020 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 *
 *  based on code by Michael Davidsaver <mdavidsaver@ospreydcs.com>
 */

#ifndef DEVOPCUA_H
#define DEVOPCUA_H

#include <iostream>
#include <sstream>
#include <cstring>
#include <list>
#include <memory>

#include <epicsMutex.h>
#include <epicsGuard.h>
#include <dbScan.h>
#include <dbStaticLib.h>
#include <dbAccess.h>

namespace DevOpcua {

class Item;

/**
 * @brief Enum for the choices of the bini link option.
 */
enum LinkOptionBini { read, ignore, write };

inline const char *
linkOptionBiniString (const LinkOptionBini choice)
{
    switch(choice) {
    case read:   return "read";
    case ignore: return "ignore";
    case write:  return "write";
    }
    return "Illegal Value";
}

/**
 * @brief Enum for the choices of the timestamp link option.
 */
enum LinkOptionTimestamp { server, source, data };

inline const char *
linkOptionTimestampString (const LinkOptionTimestamp choice)
{
    switch(choice) {
    case server: return "server";
    case source: return "source";
    case data:   return "data";
    }
    return "Illegal Value";
}

/**
 * @brief Report that PINI is set for a record and clear it.
 *
 * @param prec  pointer to record
 */
inline void
reportPiniAndClear (dbCommon *prec) {
    std::cerr << prec->name << " uses PINI, which does not work with the OPC UA Device support"
              << " - disabling it (check the 'bini' link option instead)"
              << std::endl;
    prec->pini = 0;
}

/**
 * @brief One element of a browse path (target BrowseName of a hierarchical reference).
 */
struct BrowsePathElement {
    bool hasNamespace = false;      /**< true if the element has an explicit namespace index */
    epicsUInt16 namespaceIndex = 0; /**< namespace index of the BrowseName (if hasNamespace) */
    std::string name;               /**< name part of the BrowseName */
};

/** @brief Configuration data for a single record instance.
 *
 * This structure holds all configuration data for a single instance of
 * a supported standard record type, i.e. the result of INP/OUT link parsing.
 *
 * It is kept around, as in the case of a server disconnect/reconnect, the
 * sequence of creating the lower level interface will have to be partially
 * repeated.
 */
typedef struct linkInfo {
    bool linkedToItem = true;
    bool isItemRecord = false;
    bool isMethodRecord = false;
    Item *item;                        /**< pointer to root item (if structure element or method argument) */
    std::string session;
    std::string subscription;

    epicsUInt16 namespaceIndex = 0;
    bool identifierIsNumeric = false;
    epicsUInt32 identifierNumber;
    std::string identifierString;
    bool hasIdentifier = false;        /**< node identifier (s= or i=) has been configured */

    std::string browsePathString;      /**< browse path as configured */
    std::list<BrowsePathElement> browsePath; /**< parsed browse path (empty: use node id) */

    bool registerNode = false;

    // opcuaMethod records: object node (empty: discover the method's parent object)
    bool hasObjectId = false;
    epicsUInt16 objectNamespaceIndex = 0;
    bool objectNamespaceIsSet = false;
    bool objectIdentifierIsNumeric = false;
    epicsUInt32 objectIdentifierNumber = 0;
    std::string objectIdentifierString;

    double samplingInterval;
    epicsUInt32 queueSize;
    epicsUInt32 clientQueueSize;
    bool discardOldest = true;
    double deadband = 0;
    bool updateOnChange = true;        /**< push only changed values (and status) of monitor updates
                                            to the record (element records: default from the item) */

    std::string element;
    std::list<std::string> elementPath;
    LinkOptionTimestamp timestamp = LinkOptionTimestamp::server;
    std::string timestampElement;
    LinkOptionBini bini = LinkOptionBini::read;

    bool isOutput;
    bool monitor = true;
} linkInfo;

/**
 * @brief Enum marking the reason for processing a record
 */
enum ProcessReason { none = 0, incomingData, connectionLoss,
                     readComplete, readFailure,
                     writeComplete, writeFailure,
                     readRequest, writeRequest };

inline const char *
processReasonString (const ProcessReason type)
{
    switch(type) {
    case none:            return "none";
    case incomingData:    return "incomingData";
    case connectionLoss:  return "connectionLoss";
    case readComplete:    return "readComplete";
    case readFailure:     return "readFailure";
    case writeComplete:   return "writeComplete";
    case writeFailure:    return "writeFailure";
    case readRequest:     return "readRequest";
    case writeRequest:    return "writeRequest";
    }
    return "Illegal Value";
}

/**
 * @brief Enum for the per-record connection state
 */
enum ConnectionStatus { down, initialRead, initialWrite, up };

inline const char *
connectionStatusString (const ConnectionStatus status) {
    switch(status) {
    case down:         return "down";
    case initialRead:  return "initialRead";
    case initialWrite: return "initialWrite";
    case up:           return "up";
    }
    return "Illegal Value";
}

template<typename R>
struct dset6 {
    long N;
    long (*report)(R*);
    long (*init)(int);
    long (*init_record)(R*);
    long (*get_io_intr_info)(int, dbCommon* prec, IOSCANPVT*);
    long (*readwrite)(R*);
    long (*linconv)(R*);
};

typedef epicsGuard<epicsMutex> Guard;
typedef epicsGuardRelease<epicsMutex> UnGuard;

struct SB {
    std::ostringstream strm;
    operator std::string() { return strm.str(); }
    template<typename T>
    SB& operator<<(const T& v) {
        strm << v;
        return *this;
    }
};

class DBEntry {
    DBENTRY entry;
public:
    DBENTRY *pentry() const { return const_cast<DBENTRY*>(&entry); }
    explicit DBEntry(dbCommon *prec) {
        dbInitEntry(pdbbase, &entry);
        if (dbFindRecord(&entry, prec->name))
            throw std::logic_error(SB() << "can't find record " << prec->name);
    }
    DBEntry(const DBEntry& ent) {
        dbCopyEntryContents(const_cast<DBENTRY*>(&ent.entry), &entry);
    }
    DBEntry& operator=(const DBEntry& ent) {
        dbFinishEntry(&entry);
        dbCopyEntryContents(const_cast<DBENTRY*>(&ent.entry), &entry);
        return *this;
    }
    ~DBEntry() {
        dbFinishEntry(&entry);
    }
    DBLINK *getDevLink() const {
        if (dbFindField(pentry(), "INP") && dbFindField(pentry(), "OUT"))
            throw std::logic_error(SB() << entry.precnode->recordname << " has no INP/OUT?!");
        if (entry.pflddes->field_type != DBF_INLINK &&
           entry.pflddes->field_type != DBF_OUTLINK)
            throw std::logic_error(SB() << entry.precnode->recordname << " INP/OUT is not a link?!");
        return static_cast<DBLINK*>(entry.pfield);
    }
    bool isOutput() const {
        return !dbFindField(pentry(), "OUT");
    }
    bool isItemRecord() const {
        return !(dbFindField(pentry(), "RTYP") || strcmp(dbGetString(pentry()), "opcuaItem"));
    }
    bool isMethodRecord() const {
        return !(dbFindField(pentry(), "RTYP") || strcmp(dbGetString(pentry()), "opcuaMethod"));
    }
    const char *info(const char *name, const char *def) const
    {
        if (dbFindInfo(pentry(), name))
            return def;
        else
            return entry.pinfonode->string;
    }
};

typedef std::unique_ptr<linkInfo> (*linkParserFunc)(dbCommon*, DBEntry&);

/**
 * @brief Return the name of the low level client library.
 */
const std::string &opcuaGetDriverName();

#if defined(_WIN32)
const char pathsep = '\\';
#else
const char pathsep = '/';
#endif

} // namespace DevOpcua

#endif // DEVOPCUA_H
