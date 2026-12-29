/*************************************************************************\
* Copyright (c) 2018-2021 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 *
 *  based on prototype work by Bernhard Kuner <bernhard.kuner@helmholtz-berlin.de>
 *  and example code from the Unified Automation C++ Based OPC UA Client SDK
 */

#include <iostream>
#include <iomanip>
#include <string>
#include <map>
#include <algorithm>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <winsock2.h>
#endif

#include <uaplatformlayer.h>
#include <uaclientsdk.h>
#include <uasession.h>
#include <uadiscovery.h>
#include <uadir.h>
#include <uaenumdefinition.h>
#include <uaqualifiedname.h>

#ifdef HAS_SECURITY
#include <uapkicertificate.h>
#include <uapkirsakeypair.h>
#endif

#include <epicsExit.h>
#include <epicsThread.h>
#include <epicsAtomic.h>
#include <initHooks.h>
#include <errlog.h>

#define epicsExportSharedSymbols
#include "Session.h"
#include "RecordConnector.h"
#include "linkParser.h"
#include "RequestQueueBatcher.h"
#include "SessionUaSdk.h"
#include "SubscriptionUaSdk.h"
#include "ItemUaSdk.h"
#include "MethodUaSdk.h"

namespace DevOpcua {

using namespace UaClientSdk;

static epicsThreadOnceId session_uasdk_ihooks_once = EPICS_THREAD_ONCE_INIT;
static epicsThreadOnceId session_uasdk_atexit_once = EPICS_THREAD_ONCE_INIT;

Registry<SessionUaSdk> SessionUaSdk::sessions;

// Cargo structure and batcher for write requests
struct WriteRequest {
    ItemUaSdk *item;
    OpcUa_WriteValue wvalue;
};

// Cargo structure and batcher for read requests
struct ReadRequest {
    ItemUaSdk *item;
};

// Cargo structure and batcher for method call requests
struct CallRequest {
    MethodUaSdk *method;
    UaVariantArray inputArguments;
};

static
void session_uasdk_ihooks_register (void *junk)
{
    (void)junk;
    (void) initHookRegister(SessionUaSdk::initHook);
}

static
void session_uasdk_atexit_register (void *junk)
{
    (void)junk;
    epicsAtExit(SessionUaSdk::atExit, nullptr);
}

inline const char *
serverStatusString (UaClient::ServerStatus type)
{
    switch (type) {
    case UaClient::Disconnected:                      return "Disconnected";
    case UaClient::Connected:                         return "Connected";
    case UaClient::ConnectionWarningWatchdogTimeout:  return "ConnectionWarningWatchdogTimeout";
    case UaClient::ConnectionErrorApiReconnect:       return "ConnectionErrorApiReconnect";
    case UaClient::ServerShutdown:                    return "ServerShutdown";
    case UaClient::NewSessionCreated:                 return "NewSessionCreated";
    }
    return "";
}

inline const char *
securityModeString (const OpcUa_MessageSecurityMode mode)
{
    switch (mode) {
    case OpcUa_MessageSecurityMode_Invalid:         return "Invalid";
    case OpcUa_MessageSecurityMode_None:            return "None";
    case OpcUa_MessageSecurityMode_Sign:            return "Sign";
    case OpcUa_MessageSecurityMode_SignAndEncrypt:  return "SignAndEncrypt";
    default:                                        return "<unknown>";
    }
}

inline const char *
reqSecurityModeString(const RequestedSecurityMode mode)
{
    switch (mode) {
    case RequestedSecurityMode::Best:            return "best";
    case RequestedSecurityMode::None:            return "None";
    case RequestedSecurityMode::Sign:            return "Sign";
    case RequestedSecurityMode::SignAndEncrypt:  return "SignAndEncrypt";
    default:                                     return "<unknown>";
    }
}

inline OpcUa_MessageSecurityMode
OpcUaSecurityMode(const RequestedSecurityMode mode)
{
    switch (mode) {
    case RequestedSecurityMode::Best:            return OpcUa_MessageSecurityMode_Invalid;
    case RequestedSecurityMode::None:            return OpcUa_MessageSecurityMode_None;
    case RequestedSecurityMode::Sign:            return OpcUa_MessageSecurityMode_Sign;
    case RequestedSecurityMode::SignAndEncrypt:  return OpcUa_MessageSecurityMode_SignAndEncrypt;
    default:                                     return OpcUa_MessageSecurityMode_Invalid;
    }
}

inline const char *
SessionUaSdk::connectResultString (const ConnectResult result)
{
    switch (result) {
    case ConnectResult::fatal:               return "fatal";
    case ConnectResult::ok:                  return "ok";
    case ConnectResult::cantConnect:         return "cantConnect";
    case ConnectResult::noMatchingEndpoint:  return "noMatchingEndpoint";
    }
    return "";
}

SessionUaSdk::SessionUaSdk(const std::string &name,
                           const std::string &serverUrl)
    : Session(name)
    , serverURL(serverUrl.c_str())
    , registeredItemsNo(0)
    , puasession(new UaSession())
    , reqSecurityMode(RequestedSecurityMode::Best)
    , reqSecurityPolicyURI("http://opcfoundation.org/UA/SecurityPolicy#None")
    , serverConnectionStatus(UaClient::Disconnected)
    , transactionId(0)
    , writer("OPCwr-" + name, *this)
    , writeNodesMax(0)
    , writeTimeoutMin(0)
    , writeTimeoutMax(0)
    , reader("OPCrd-" + name, *this)
    , readNodesMax(0)
    , readTimeoutMin(0)
    , readTimeoutMax(0)
    , caller("OPCcl-" + name, *this)
{
    //TODO: allow overriding by env variable
    connectInfo.sApplicationName = "EPICS IOC";
    connectInfo.sApplicationUri  = UaString(applicationUri.c_str());
    connectInfo.sProductUri      = "urn:EPICS:IOC";
    connectInfo.sSessionName     = UaString(name.c_str());

    connectInfo.bAutomaticReconnect = OpcUa_True;
    // bRetryInitialConnect is set in connect()
    // (the autoconnect option may change after construction)
    connectInfo.nMaxOperationsPerServiceCall = 0;

    connectInfo.typeDictionaryMode = UaClientSdk::UaClient::ReadTypeDictionaries_Reconnect;

    sessions.insert({name, this});
    epicsThreadOnce(&DevOpcua::session_uasdk_ihooks_once, &DevOpcua::session_uasdk_ihooks_register, nullptr);
}

const std::string &
SessionUaSdk::getName () const
{
    return name;
}

OpcUa_UInt32
SessionUaSdk::getTransactionId ()
{
    return static_cast<OpcUa_UInt32>(epics::atomic::increment(transactionId));
}

void
SessionUaSdk::setOption (const std::string &name, const std::string &value)
{
    bool updateReadBatcher = false;
    bool updateWriteBatcher = false;

    if (debug || name == "debug")
        std::cerr << "Session " << this->name << ": setting option " << name << " to " << value
                  << std::endl;

    if (name == "sec-mode") {
        if (value == "best") {
            reqSecurityMode = RequestedSecurityMode::Best;
        } else if (value == "None") {
            reqSecurityMode = RequestedSecurityMode::None;
        } else if (value == "SignAndEncrypt") {
            reqSecurityMode = RequestedSecurityMode::SignAndEncrypt;
        } else if (value == "Sign") {
            reqSecurityMode = RequestedSecurityMode::Sign;
        } else {
            errlogPrintf("invalid security mode (valid: best None Sign SignAndEncrypt)\n");
        }
    } else if (name == "sec-policy") {
        bool found = false;
        for (const auto &p : securitySupportedPolicies) {
            if (value == p.second) {
                found = true;
                reqSecurityPolicyURI = UaString(p.first.c_str());
            }
        }
        if (!found) {
            std::string s;
            for (const auto &p : securitySupportedPolicies)
                s += " " + p.second;
            errlogPrintf("invalid security policy (valid:%s)\n", s.c_str());
        }
    } else if (name == "sec-id") {
        securityIdentityFile = value;
    } else if (name == "debug") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        debug = ul;
    } else if (name == "batch-nodes") {
        errlogPrintf("DEPRECATED: option 'batch-nodes'; use 'nodes-max' instead\n");
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        connectInfo.nMaxOperationsPerServiceCall = ul;
        updateReadBatcher = true;
        updateWriteBatcher = true;
    } else if (name == "nodes-max") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        connectInfo.nMaxOperationsPerServiceCall = ul;
        updateReadBatcher = true;
        updateWriteBatcher = true;
    } else if (name == "read-nodes-max") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        readNodesMax = ul;
        updateReadBatcher = true;
    } else if (name == "read-timeout-min") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        readTimeoutMin = ul;
        updateReadBatcher = true;
    } else if (name == "read-timeout-max") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        readTimeoutMax = ul;
        updateReadBatcher = true;
    } else if (name == "write-nodes-max") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        writeNodesMax = ul;
        updateWriteBatcher = true;
    } else if (name == "write-timeout-min") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        writeTimeoutMin = ul;
        updateWriteBatcher = true;
    } else if (name == "write-timeout-max") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        writeTimeoutMax = ul;
        updateWriteBatcher = true;
    } else if (name == "autoconnect") {
        if (value.length() > 0)
            autoConnect = getYesNo(value[0]);
    } else {
        errlogPrintf("unknown option '%s' - ignored\n", name.c_str());
    }

    unsigned int max = 0;
    if (connectInfo.nMaxOperationsPerServiceCall > 0 && readNodesMax > 0) {
        max = std::min<unsigned int>(connectInfo.nMaxOperationsPerServiceCall, readNodesMax);
    } else {
        max = connectInfo.nMaxOperationsPerServiceCall + readNodesMax;
    }
    if (updateReadBatcher) reader.setParams(readItemsMax(max), readTimeoutMin, readTimeoutMax);

    if (connectInfo.nMaxOperationsPerServiceCall > 0 && writeNodesMax > 0) {
        max = std::min<unsigned int>(connectInfo.nMaxOperationsPerServiceCall, writeNodesMax);
    } else {
        max = connectInfo.nMaxOperationsPerServiceCall + writeNodesMax;
    }
    if (updateWriteBatcher) writer.setParams(max, writeTimeoutMin, writeTimeoutMax);
}

void
SessionUaSdk::showOption (const std::string &name) const
{
    const bool all = name.empty();
    bool found = false;
    auto show = [&](const char *key, const std::string &value) {
        if (all) {
            std::string k(key);
            k.resize(19, ' ');
            std::cout << "  " << k << value << std::endl;
        } else if (name == key) {
            found = true;
            std::cout << "session=" << this->name << " " << key << "=" << value << std::endl;
        }
    };

    if (all)
        std::cout << "session=" << this->name << " options:" << std::endl;

    show("debug", std::to_string(debug));
    show("autoconnect", autoConnect ? "y" : "n");
    show("nodes-max", std::to_string(connectInfo.nMaxOperationsPerServiceCall));
    show("read-nodes-max", std::to_string(readNodesMax));
    show("read-timeout-min", std::to_string(readTimeoutMin));
    show("read-timeout-max", std::to_string(readTimeoutMax));
    show("write-nodes-max", std::to_string(writeNodesMax));
    show("write-timeout-min", std::to_string(writeTimeoutMin));
    show("write-timeout-max", std::to_string(writeTimeoutMax));
    show("sec-mode", reqSecurityModeString(reqSecurityMode));
    show("sec-policy", securityPolicyString(reqSecurityPolicyURI.toUtf8()));
    show("sec-id", securityIdentityFile);

    if (!all && !found)
        errlogPrintf("unknown option '%s'\n", name.c_str());
}

long
SessionUaSdk::connect(bool manual)
{
    if (!puasession) {
        std::cerr << "Session " << name.c_str() << ": invalid session, cannot connect" << std::endl;
        return -1;
    }

    // A disconnect (e.g. opcuaDisconnect) waits for a running connection
    // attempt to finish (the SDK reports the resulting status before its
    // connect returns), and a connection attempt started after it
    // sees the suspension of automatic connects
    Guard C(connectLock);

    if (shuttingDown || !connectAllowed(manual))
        return -1;

    if (isConnected()) {
        if (debug || manual)
            std::cerr << "Session " << name.c_str() << ": already connected ("
                      << serverStatusString(serverConnectionStatus) << ")" << std::endl;
        return 0;
    }

    disconnect(); // Do a proper disconnection before attempting to reconnect

    setupClientSecurityInfo(securityInfo, &name, debug);

    ConnectResult secResult = setupSecurity();
    if (secResult) {
        if (manual || debug)
            errlogPrintf("OPC UA session %s: security discovery and setup failed with status %s\n",
                         name.c_str(),
                         connectResultString(secResult));
        reportInitialConnectFailure(serverURL.toUtf8(),
                                    secResult == ConnectResult::cantConnect
                                        ? discoveryStatus.toString().toUtf8()
                                        : connectResultString(secResult));
        if (retryConnect())
            autoConnector.start();
        return -1;
    }

    // Let the SDK retry a failed connect in the background only if autoconnect is enabled
    connectInfo.bRetryInitialConnect = autoConnect;

    UaStatus result = puasession->connect(serverURL,    // URL of the Endpoint
                                          connectInfo,  // General connection settings
                                          securityInfo, // Security settings
                                          this);        // Callback interface

    if (result.statusCode() == OpcUa_GoodCompletesAsynchronously) {
        // Initial connect failed, the SDK keeps retrying in the background
        // (bRetryInitialConnect is set, i.e. autoconnect is enabled)
        if (manual || debug)
            errlogPrintf("OPC UA session %s: connect service failed, retrying in the background\n",
                         name.c_str());
        reportInitialConnectFailure(serverURL.toUtf8(), nullptr);
    } else if (result.isGood()) {
        if (debug)
            std::cerr << "Session " << name.c_str() << ": connect service succeeded" << std::endl;
    } else {
        if (manual || debug)
            errlogPrintf("OPC UA session %s: connect service failed with status %s\n",
                         name.c_str(),
                         result.toString().toUtf8());
        reportInitialConnectFailure(serverURL.toUtf8(), result.toString().toUtf8());
        if (retryConnect())
            autoConnector.start();
    }
    // asynchronous: remaining actions are done on the status-change callback
    return !result.isGood();
}

long
SessionUaSdk::disconnect()
{
    Guard C(connectLock); // wait for a running connection attempt
    if (serverConnectionStatus != UaClient::Disconnected) {
        ServiceSettings serviceSettings;

        UaStatus result = puasession->disconnect(serviceSettings,  // Use default settings
                                                 OpcUa_True);      // Delete subscriptions

        if (result.isGood()) {
            if (debug) std::cerr << "Session " << name.c_str()
                                 << ": disconnect service ok" << std::endl;
        } else {
            std::cerr << "Session " << name.c_str()
                      << ": disconnect service failed with status "
                      << result.toString().toUtf8() << std::endl;
        }
        // Detach all subscriptions of this session from driver
        for (auto &it : subscriptions) {
            it.second->clear();
        }
        return !result.isGood();
    } else {
        if (debug)
            std::cerr << "Session " << name.c_str() << ": (disconnect) already disconnected ("
                      << serverStatusString(serverConnectionStatus) << ")" << std::endl;
        return 0;
    }
}

bool
SessionUaSdk::isConnected() const
{
    return (serverConnectionStatus == UaClient::ConnectionWarningWatchdogTimeout
            || serverConnectionStatus == UaClient::Connected);
}

void
SessionUaSdk::requestRead (ItemUaSdk &item)
{
    if (isShuttingDown())
        return;

    auto cargo = std::make_shared<ReadRequest>();
    cargo->item = &item;
    reader.pushRequest(cargo, item.recConnector->getRecordPriority());
}

// Low level reader function called by the RequestQueueBatcher
void
SessionUaSdk::processRequests(std::vector<std::shared_ptr<ReadRequest>> &batch)
{
    if (!isConnected() || isShuttingDown())
        return;

    UaStatus status;
    UaReadValueIds nodesToRead;
    std::unique_ptr<std::vector<ItemUaSdk *>> itemsToRead(new std::vector<ItemUaSdk *>);
    ServiceSettings serviceSettings;
    OpcUa_UInt32 id = getTransactionId();

    const bool readTypes = readNodesPerItem > 1;
    nodesToRead.create(static_cast<OpcUa_UInt32>(batch.size() * (readTypes ? 2 : 1)));
    OpcUa_UInt32 i = 0;
    for (auto c : batch) {
        if (readTypes) {
            c->item->getNodeId().copyTo(&nodesToRead[i].NodeId);
            nodesToRead[i].AttributeId = OpcUa_Attributes_DataType;
            i++;
        }
        c->item->getNodeId().copyTo(&nodesToRead[i].NodeId);
        nodesToRead[i].AttributeId = OpcUa_Attributes_Value;
        itemsToRead->push_back(c->item);
        i++;
    }

    if (isConnected()) {
        Guard G(opslock);

        status = puasession->beginRead(serviceSettings,                // Use default settings
                                       0,                              // Max age
                                       OpcUa_TimestampsToReturn_Both,  // Time stamps to return
                                       nodesToRead,                    // Array of nodes to read
                                       id);                            // Transaction id

        if (status.isBad()) {
            errlogPrintf(
                "OPC UA session %s: (requestRead) beginRead service failed with status %s\n",
                name.c_str(),
                status.toString().toUtf8());
            //TODO: create writeFailure events for all items of the batch
            //	    item.setIncomingEvent(ProcessReason::readFailure);
        } else {
            if (debug >= 5)
                std::cout << "Session " << name.c_str() << ": (requestRead) beginRead service ok"
                          << " (transaction id " << id << "; retrieving " << nodesToRead.length()
                          << " nodes)" << std::endl;
            outstandingOps.insert(
                std::pair<OpcUa_UInt32,
                          std::unique_ptr<std::vector<ItemUaSdk *>>>(id, std::move(itemsToRead)));
        }
    }
}

void
SessionUaSdk::requestWrite (ItemUaSdk &item)
{
    if (isShuttingDown())
        return;

    auto cargo = std::make_shared<WriteRequest>();
    cargo->item = &item;
    item.copyAndClearOutgoingData(cargo->wvalue);
    writer.pushRequest(cargo, item.recConnector->getRecordPriority());
}

// Low level writer function called by the RequestQueueBatcher
void
SessionUaSdk::processRequests(std::vector<std::shared_ptr<WriteRequest>> &batch)
{
    if (!isConnected() || isShuttingDown())
        return;

    UaStatus status;
    UaWriteValues nodesToWrite;
    std::unique_ptr<std::vector<ItemUaSdk *>> itemsToWrite(new std::vector<ItemUaSdk *>);
    ServiceSettings serviceSettings;
    OpcUa_UInt32 id = getTransactionId();

    nodesToWrite.create(static_cast<OpcUa_UInt32>(batch.size()));
    OpcUa_UInt32 i = 0;
    for (auto c : batch) {
        c->item->getNodeId().copyTo(&nodesToWrite[i].NodeId);
        nodesToWrite[i].AttributeId = OpcUa_Attributes_Value;
        nodesToWrite[i].Value.Value = c->wvalue.Value.Value;
        itemsToWrite->push_back(c->item);
        i++;
    }

    if (isConnected()) {
        Guard G(opslock);
        status = puasession->beginWrite(serviceSettings, // Use default settings
                                        nodesToWrite,    // Array of nodes/data to write
                                        id);             // Transaction id

        if (status.isBad()) {
            errlogPrintf(
                "OPC UA session %s: (requestWrite) beginWrite service failed with status %s\n",
                name.c_str(),
                status.toString().toUtf8());
            //TODO: create writeFailure events for all items of the batch
            //	    item.setIncomingEvent(ProcessReason::writeFailure);
        } else {
            if (debug >= 5)
                std::cout << "Session " << name.c_str() << ": (requestWrite) beginWrite service ok"
                          << " (transaction id " << id << "; writing " << nodesToWrite.length()
                          << " nodes)" << std::endl;
            outstandingOps.insert(
                std::pair<OpcUa_UInt32,
                          std::unique_ptr<std::vector<ItemUaSdk *>>>(id, std::move(itemsToWrite)));
        }
    }
}

void
SessionUaSdk::requestCall (MethodUaSdk &method)
{
    if (isShuttingDown())
        return;

    auto cargo = std::make_shared<CallRequest>();
    cargo->method = &method;
    method.copyAndClearInputArguments(cargo->inputArguments);
    caller.pushRequest(cargo, method.recConnector->getRecordPriority());
}

// Low level method caller function called by the RequestQueueBatcher
// (the UA SDK calls methods one by one)
void
SessionUaSdk::processRequests(std::vector<std::shared_ptr<CallRequest>> &batch)
{
    if (!isConnected() || isShuttingDown())
        return;

    for (auto c : batch) {
        UaStatus status;
        ServiceSettings serviceSettings;
        CallIn callRequest;
        OpcUa_UInt32 id = getTransactionId();

        callRequest.objectId = c->method->getObjectId();
        callRequest.methodId = c->method->getNodeId();
        callRequest.inputArguments = c->inputArguments;

        if (isConnected()) {
            Guard G(opslock);
            status = puasession->beginCall(serviceSettings, callRequest, id);

            if (status.isBad()) {
                errlogPrintf("OPC UA session %s: (requestCall) beginCall service failed with status %s\n",
                             name.c_str(), status.toString().toUtf8());
                c->method->setCallFailure(status.statusCode());
            } else {
                if (debug >= 5)
                    std::cout << "Session " << name.c_str() << ": (requestCall) beginCall service ok"
                              << " (transaction id " << id << "; calling method "
                              << c->method->getNodeId().toXmlString().toUtf8() << ")" << std::endl;
                std::unique_ptr<std::vector<ItemUaSdk *>> methodsToCall(
                    new std::vector<ItemUaSdk *>(1, c->method));
                outstandingOps.insert(
                    std::pair<OpcUa_UInt32,
                              std::unique_ptr<std::vector<ItemUaSdk *>>>(id, std::move(methodsToCall)));
            }
        }
    }
}

void
SessionUaSdk::initializeMethods ()
{
    if (debug && methods.size())
        std::cout << "Session " << name.c_str()
                  << ": setting up " << methods.size() << " methods" << std::endl;
    for (auto it : methods) {
        UaStatus status = it->initialize(puasession);
        if (status.isBad())
            errlogPrintf("OPC UA session %s: method %s cannot be used - %s\n",
                         name.c_str(), it->recConnector->getRecordName(), status.toString().toUtf8());
    }
}

void
SessionUaSdk::createAllSubscriptions ()
{
    for (auto &it : subscriptions) {
        it.second->create();
    }
}

void
SessionUaSdk::addAllMonitoredItems ()
{
    for (auto &it : subscriptions) {
        it.second->addMonitoredItems();
    }
}

void
SessionUaSdk::registerNodes ()
{
    UaStatus          status;
    UaNodeIdArray     nodesToRegister;
    UaNodeIdArray     registeredNodes;
    ServiceSettings   serviceSettings;

    nodesToRegister.create(static_cast<OpcUa_UInt32>(items.size()));
    OpcUa_UInt32 i = 0;
    for (auto &it : items) {
        if (it->linkinfo.registerNode && it->isResolved()) {
            it->getNodeId().copyTo(&nodesToRegister[i]);
            i++;
        }
    }
    nodesToRegister.resize(i);
    registeredItemsNo = i;

    if (registeredItemsNo) {
        status = puasession->registerNodes(serviceSettings,     // Use default settings
                                           nodesToRegister,     // Array of nodeIds to register
                                           registeredNodes);    // Returns an array of registered nodeIds

        if (status.isBad()) {
            errlogPrintf("OPC UA session %s: (registerNodes) registerNodes service failed with status %s\n",
                         name.c_str(), status.toString().toUtf8());
        } else {
            if (debug)
                std::cout << "Session " << name.c_str()
                          << ": (registerNodes) registerNodes service ok"
                          << " (" << registeredNodes.length() << " nodes registered)" << std::endl;
            i = 0;
            for (auto &it : items) {
                if (it->linkinfo.registerNode && it->isResolved()
                        && i < registeredNodes.length()) {
                    it->setRegisteredNodeId(registeredNodes[i]);
                    i++;
                }
            }
            registeredItemsNo = i;
        }
    }
}

void
SessionUaSdk::rebuildNodeIds ()
{
    for (auto &it : items)
        it->rebuildNodeId();
    for (auto &it : methods)
        it->rebuildNodeId();
}

void
SessionUaSdk::resolveBrowsePaths ()
{
    std::vector<ItemUaSdk *> toResolve;
    for (auto &it : items)
        if (it->hasBrowsePath())
            toResolve.push_back(it);
    if (toResolve.empty())
        return;

    // Respect the server's operation limit and the session's nodes-max setting (0 = no limit)
    size_t batchSize = toResolve.size();
    for (OpcUa_UInt32 limit : { puasession->maxNodesPerTranslateBrowsePathsToNodeIds(),
                                connectInfo.nMaxOperationsPerServiceCall })
        if (limit > 0 && limit < batchSize)
            batchSize = limit;

    if (debug)
        std::cout << "Session " << name.c_str()
                  << ": resolving " << toResolve.size() << " browse paths" << std::endl;

    unsigned int failed = 0;
    for (size_t start = 0; start < toResolve.size(); start += batchSize) {
        size_t n = std::min(batchSize, toResolve.size() - start);
        UaStatus status;
        ServiceSettings serviceSettings;
        UaBrowsePaths browsePaths;
        UaBrowsePathResults results;
        UaDiagnosticInfos diagnosticInfos;

        browsePaths.create(static_cast<OpcUa_UInt32>(n));
        for (size_t i = 0; i < n; i++) {
            const ItemUaSdk *item = toResolve[start + i];
            OpcUa_BrowsePath &path = browsePaths[static_cast<OpcUa_UInt32>(i)];
            item->getNodeId().copyTo(&path.StartingNode);
            const auto &elems = item->linkinfo.browsePath;
            UaRelativePathElements rpes;
            rpes.create(static_cast<OpcUa_UInt32>(elems.size()));
            OpcUa_UInt32 j = 0;
            for (const auto &e : elems) {
                OpcUa_RelativePathElement &rpe = rpes[j++];
                UaNodeId(OpcUaId_HierarchicalReferences).copyTo(&rpe.ReferenceTypeId);
                rpe.IsInverse = OpcUa_False;
                rpe.IncludeSubtypes = OpcUa_True;
                UaQualifiedName(UaString(e.name.c_str()),
                                mapNamespaceIndex(e.hasNamespace ? e.namespaceIndex
                                                                 : item->linkinfo.namespaceIndex))
                    .copyTo(&rpe.TargetName);
            }
            path.RelativePath.NoOfElements = static_cast<OpcUa_Int32>(rpes.length());
            path.RelativePath.Elements = rpes.detach();
        }

        status = puasession->translateBrowsePathsToNodeIds(serviceSettings, browsePaths,
                                                           results, diagnosticInfos);
        if (status.isBad() || results.length() != n) {
            errlogPrintf("OPC UA session %s: (resolveBrowsePaths) translateBrowsePathsToNodeIds "
                         "service failed with status %s (%u results for %llu paths)\n",
                         name.c_str(), status.toString().toUtf8(), results.length(),
                         static_cast<unsigned long long>(n));
        }
        for (size_t i = 0; i < n; i++) {
            ItemUaSdk *item = toResolve[start + i];
            const char *recName = item->recConnector->getRecordName();
            if (status.isBad() || i >= results.length()) {
                failed++;
                continue;
            }
            const OpcUa_BrowsePathResult &result = results[static_cast<OpcUa_UInt32>(i)];
            // Only count targets in this server that match the complete path
            const OpcUa_ExpandedNodeId *target = nullptr;
            unsigned int matches = 0;
            for (OpcUa_Int32 t = 0; t < result.NoOfTargets; t++) {
                if (result.Targets[t].RemainingPathIndex == OpcUa_UInt32_Max
                        && result.Targets[t].TargetId.ServerIndex == 0) {
                    if (!target)
                        target = &result.Targets[t].TargetId;
                    matches++;
                }
            }
            if (OpcUa_IsBad(result.StatusCode) || matches == 0) {
                errlogPrintf("OPC UA session %s: record %s: browse path '%s' not found (%s)"
                             " - leaving record unconnected\n",
                             name.c_str(), recName, nodeSpecString(item->linkinfo).c_str(),
                             UaStatus(OpcUa_IsBad(result.StatusCode)
                                      ? result.StatusCode : OpcUa_BadNoMatch).toString().toUtf8());
                failed++;
            } else if (matches > 1) {
                errlogPrintf("OPC UA session %s: record %s: browse path '%s' is not unique"
                             " (%u matching nodes) - leaving record unconnected\n",
                             name.c_str(), recName, nodeSpecString(item->linkinfo).c_str(),
                             matches);
                failed++;
            } else {
                item->setResolvedNodeId(UaNodeId(target->NodeId));
                if (debug >= 5)
                    std::cout << "** Session " << name.c_str()
                              << ": (resolveBrowsePaths) record " << recName
                              << " browse path '" << nodeSpecString(item->linkinfo)
                              << "' resolved to " << item->getNodeId().toXmlString().toUtf8()
                              << std::endl;
            }
        }
    }

    if (failed)
        errlogPrintf("OPC UA session %s: %u of %llu browse paths could not be resolved\n",
                     name.c_str(), failed, static_cast<unsigned long long>(toResolve.size()));
    else if (debug)
        std::cout << "Session " << name.c_str()
                  << ": resolved all " << toResolve.size() << " browse paths" << std::endl;

    // Items that could not be resolved are left unconnected
    for (auto &it : toResolve) {
        if (!it->isResolved()) {
            it->setState(ConnectionStatus::down);
            it->setIncomingEvent(ProcessReason::connectionLoss);
        }
    }
}

/* Add a mapping to the session's map, replacing any existing mappings with the same
 * index or URI */
void
SessionUaSdk::addNamespaceMapping (const OpcUa_UInt16 nsIndex, const std::string &uri)
{
    for (auto &it : namespaceMap) {
        if (it.second == nsIndex) {
            namespaceMap.erase(it.first);
            break;
        }
    }
    auto it = namespaceMap.find(uri);
    if (it != namespaceMap.end())
        namespaceMap.erase(uri);
    namespaceMap.insert({uri, nsIndex});
}

/* If a local namespaceMap exists, create a local->remote numerical index mapping
 * for every URI that is found both there and in the server's array */
void
SessionUaSdk::updateNamespaceMap(const UaStringArray &nsArray)
{
    if (debug)
        std::cout << "Session " << name.c_str()
                  << ": (updateNamespaceMap) namespace array with " << nsArray.length()
                  << " elements read; updating index map with " << namespaceMap.size()
                  << " entries" << std::endl;
    if (namespaceMap.size()) {
        nsIndexMap.clear();
        for (OpcUa_UInt16 i = 0; i < nsArray.length(); i++) {
            auto it = namespaceMap.find(UaString(nsArray[i]).toUtf8());
            if (it != namespaceMap.end())
                nsIndexMap.insert({it->second, i});
        }
        // Report all local mappings that were not found on server
        for (auto it : namespaceMap) {
            if (nsIndexMap.find(it.second) == nsIndexMap.end()) {
                errlogPrintf("OPC UA session %s: locally mapped namespace '%s' not found on server\n",
                             name.c_str(), it.first.c_str());
            }
        }
    }
}

void
SessionUaSdk::showSecurity ()
{
    UaStatus status;
    ServiceSettings serviceSettings;
    UaApplicationDescriptions applicationDescriptions;
    UaDiscovery discovery;

    status = discovery.findServers(serviceSettings, serverURL, securityInfo, applicationDescriptions);
    if (status.isBad()) {
        std::cerr << "Session " << name << ": (showSecurity) UaDiscovery::findServers failed"
                  << " with status " << status.toString().toUtf8()
                  << std::endl;
        return;
    }

#ifndef HAS_SECURITY
    std::cout << "Client library does not support security features." << std::endl;
#endif

    setupClientSecurityInfo(securityInfo, &name, debug);
    setupIdentity();

    for (OpcUa_UInt32 i = 0; i < applicationDescriptions.length(); i++) {
        for (OpcUa_Int32 j = 0; j < applicationDescriptions[i].NoOfDiscoveryUrls; j++) {
            std::cout << "Session " << name << "    (discovery at " << serverURL.toUtf8() << ")"
                      << "\n  Server name: " << UaString(applicationDescriptions[i].ApplicationName.Text).toUtf8()
                      << "\n  Server URI:  " << UaString(applicationDescriptions[i].ApplicationUri).toUtf8()
                      << "\n  Server URL:  " << UaString(applicationDescriptions[i].DiscoveryUrls[j]).toUtf8();
            if (serverURL != applicationDescriptions[i].DiscoveryUrls[j])
                std::cout << "    (using " << serverURL.toUtf8() << ")";
            std::cout << "\n  Requested security mode: " << reqSecurityModeString(reqSecurityMode)
                      << "    policy: " << securityPolicyString(reqSecurityPolicyURI.toUtf8())
                      << "\n  Identity: ";
            if (securityInfo.pUserIdentityToken()->getTokenType() == OpcUa_UserTokenType_UserName)
                std::cout << "Username token '" << securityUserName << "'"
                          << " (credentials from " << securityIdentityFile << ")";
            else if (securityInfo.pUserIdentityToken()->getTokenType() == OpcUa_UserTokenType_Certificate)
                std::cout << "Certificate token '" << securityUserName << "'"
                          << " (credentials from " << securityIdentityFile << ")";
            else
                std::cout << "Anonymous";

            if (std::string(serverURL.toUtf8()).compare(0, 7, "opc.tcp") == 0) {
                UaEndpointDescriptions endpointDescriptions;
                status = discovery.getEndpoints(serviceSettings, serverURL, securityInfo, endpointDescriptions);
                if (status.isBad()) {
                    std::cerr << "Session " << name << ": (showSecurity) UaDiscovery::getEndpoints failed"
                              << " with status" << status.toString().toUtf8()
                              << std::endl;
                    return;
                }

                for (OpcUa_UInt32 k = 0; k < endpointDescriptions.length(); k++) {
                    if (std::string(UaString(endpointDescriptions[k].EndpointUrl).toUtf8()).compare(0, 7, "opc.tcp") == 0) {
                        char dash = '-';
                        std::string marker;
                        if (isConnected()
                            && endpointDescriptions[k].SecurityMode
                                   == securityInfo.messageSecurityMode
                            && UaString(endpointDescriptions[k].SecurityPolicyUri)
                                   == securityInfo.sSecurityPolicy) {
                            dash = '=';
                            marker = " connected =====";
                        }
                        std::cout << "\n  " << std::setfill(dash) << std::setw(5) << dash
                                  << " Endpoint " << k << " " << std::setw(5) << dash
                                  << std::setfill(' ') << " Level: " << std::setw(3)
                                  << +endpointDescriptions[k].SecurityLevel << " "
                                  << std::setfill(dash) << std::setw(50) << dash
                                  << std::setfill(' ')  << marker
                                  << "\n    Security Mode: " << std::setw(14) << std::left
                                  << securityModeString(endpointDescriptions[k].SecurityMode)
                                  << std::right << "    Policy: "
                                  << securityPolicyString(
                                         UaString(endpointDescriptions[k].SecurityPolicyUri).toUtf8())
                                  << "\n    URL: "
                                  << UaString(&endpointDescriptions[k].EndpointUrl).toUtf8();
                        if (UaString(endpointDescriptions[k].EndpointUrl)
                                == UaString(applicationDescriptions[i].DiscoveryUrls[j])
                            && UaString(endpointDescriptions[k].EndpointUrl) != serverURL)
                            std::cout << "    (using " << serverURL.toUtf8() << ")";

                        securityInfo.serverCertificate = endpointDescriptions[k].ServerCertificate;
#ifdef HAS_SECURITY
                        UaPkiCertificate cert = UaPkiCertificate::fromDER(securityInfo.serverCertificate);
                        UaPkiIdentity id = cert.subject();
                        std::cout << "\n    Server Certificate: " << id.commonName.toUtf8()
                                  << " (" << id.organization.toUtf8() << ")"
                                  << " serial " << cert.serialNumber().toUtf8()
                                  << " (thumb " << cert.thumbPrint().toHex(false).toUtf8() << ")"
                                  << (cert.isSelfSigned() ? " self-signed" : "")
                                  << (securityInfo.verifyServerCertificate().isBad() ? " - not" : " -")
                                  << " trusted";
#endif
                    }
                }
                std::cout << std::endl;
            }
        }
    }
}

SessionUaSdk::ConnectResult
SessionUaSdk::setupSecurity ()
{
#ifdef HAS_SECURITY
    if (reqSecurityMode == RequestedSecurityMode::None) {
#endif
        securityInfo.messageSecurityMode = OpcUa_MessageSecurityMode_None;
        securityInfo.sSecurityPolicy = OpcUa_SecurityPolicy_None;
        securityLevel = 0;
        securityInfo.serverCertificate.clear();
        setupIdentity();

        if (debug)
            std::cout << "Session " << name.c_str()
                      << ": (setupSecurity) no security configured "
                      << std::endl;
        return ConnectResult::ok;
#ifdef HAS_SECURITY
    } else {
        setupIdentity();
        if (std::string(serverURL.toUtf8()).compare(0, 7, "opc.tcp") == 0) {
            UaStatus status;
            ServiceSettings serviceSettings;
            UaDiscovery discovery;
            UaEndpointDescriptions endpointDescriptions;
            if (debug)
                std::cout << "Session " << name.c_str()
                          << ": (setupSecurity) reading endpoints from " << serverURL.toUtf8()
                          << std::endl;

            status = discovery.getEndpoints(serviceSettings, serverURL, securityInfo, endpointDescriptions);
            discoveryStatus = status;
            if (status.isBad()) {
                if (debug)
                    std::cout << "Session " << name.c_str()
                              << ": (setupSecurity) UaDiscovery::getEndpoints from " << serverURL.toUtf8()
                              << " failed with status " << status.toString().toUtf8()
                              << std::endl;
                return ConnectResult::cantConnect;
            }

            int selectedSecurityLevel = -1;
            int selectedEndpoint = -1;
            for (OpcUa_UInt32 k = 0; k < endpointDescriptions.length(); k++) {
                if (std::string(UaString(endpointDescriptions[k].EndpointUrl).toUtf8()).compare(0, 7, "opc.tcp") == 0) {
                    if (reqSecurityMode == RequestedSecurityMode::Best ||
                        OpcUaSecurityMode(reqSecurityMode) == endpointDescriptions[k].SecurityMode)
                        if (reqSecurityPolicyURI == OpcUa_SecurityPolicy_None ||
                                reqSecurityPolicyURI == endpointDescriptions[k].SecurityPolicyUri)
                            if (endpointDescriptions[k].SecurityLevel > selectedSecurityLevel
                                && securitySupportedPolicies.count(
                                    UaString(endpointDescriptions[k].SecurityPolicyUri).toUtf8())) {
                                selectedEndpoint = static_cast<int>(k);
                                selectedSecurityLevel = endpointDescriptions[k].SecurityLevel;
                            }
                }
            }
            if (selectedEndpoint >= 0) {
                securityInfo.messageSecurityMode = endpointDescriptions[selectedEndpoint].SecurityMode;
                securityInfo.sSecurityPolicy.attach(&endpointDescriptions[selectedEndpoint].SecurityPolicyUri);
                OpcUa_String_Initialize(&endpointDescriptions[selectedEndpoint].SecurityPolicyUri);
                securityInfo.serverCertificate.attach(&endpointDescriptions[selectedEndpoint].ServerCertificate);
                OpcUa_ByteString_Initialize(&endpointDescriptions[selectedEndpoint].ServerCertificate);
                securityLevel = endpointDescriptions[selectedEndpoint].SecurityLevel;

                // Verify server certificate (and save if rejected and securitySaveRejected is set)
                UaPkiCertificate cert = UaPkiCertificate::fromDER(securityInfo.serverCertificate);
                UaPkiIdentity id = cert.subject();
                if (securityInfo.verifyServerCertificate().isBad()) {
                    if (securitySaveRejected) {
                        UaDir dirHelper("");
                        UaUniString rejectedDir(UaDir::fromNativeSeparators(securitySaveRejectedDir.c_str()));
                        bool save = true;
                        if (!dirHelper.exists(rejectedDir)) {
                            if (!dirHelper.mkpath(rejectedDir)) {
                                std::cout << "Session " << name
                                          << ": (setupSecurity) cannot create directory for "
                                             "rejected certificates ("
                                          << UaString(rejectedDir.toUtf16()).toUtf8() << ")" << std::endl;
                                save = false;
                            }
                        }
                        if (save) {
                            std::string cleanCN(
                                replaceInvalidFilenameChars(id.commonName.toUtf8()).c_str());
                            UaString fileName = UaString("%1/%2 [%3].der")
                                                    .arg(securitySaveRejectedDir.c_str())
                                                    .arg(cleanCN.c_str())
                                                    .arg(cert.thumbPrint().toHex().toUtf8());
                            UaUniString uniFileName(UaDir::fromNativeSeparators(fileName.toUtf16()));
                            if (!dirHelper.exists(uniFileName)) {
                                int status = cert.toDERFile(
                                    UaDir::toNativeSeparators(uniFileName).toLocal8Bit());
                                if (status)
                                    std::cout << "Session " << name
                                              << ": (setupSecurity) ERROR - cannot save rejected "
                                                 "certificate as "
                                              << fileName.toUtf8() << std::endl;
                                else
                                    std::cout << "Session " << name
                                              << ": (setupSecurity) saved rejected certificate as "
                                              << UaString(uniFileName.toUtf16()).toUtf8() << std::endl;
                            }
                        }
                    }
                } else {
                    if (debug)
                        std::cout << "Session " << name.c_str()
                                  << ": (setupSecurity) found matching endpoint, using"
                                  << " mode="
                                  << securityModeString(securityInfo.messageSecurityMode)
                                  << " policy="
                                  << securityPolicyString(securityInfo.sSecurityPolicy.toUtf8())
                                  << " (level " << +securityLevel << ")" << std::endl;
                }
            } else {
                if (debug)
                    std::cout << "Session " << name.c_str()
                              << ": (setupSecurity) found no endpoint that matches"
                              << " the security requirements" << std::endl;
                return ConnectResult::noMatchingEndpoint;
            }
            return ConnectResult::ok;
        } else {
            errlogPrintf("OPC UA session %s: fatal - only URLs of type 'opc.tcp' supported\n",
                         name.c_str());
            return SessionUaSdk::fatal;
        }
    }
    return ConnectResult::ok;
#endif // #ifdef HAS_SECURITY
}

void
SessionUaSdk::setupClientSecurityInfo(ClientSecurityInfo &securityInfo,
                                      const std::string *sessionName,
                                      const int debug)
{
#ifdef HAS_SECURITY
    if (debug) {
        if (sessionName)
            std::cout << "Session " << *sessionName;
        std::cout << ": (setupClientSecurityInfo) setting up PKI provider" << std::endl;
    }
    UaStatus status
        = securityInfo.initializePkiProviderOpenSSL(securityCertificateRevocationListDir.c_str(),
                                                    securityCertificateTrustListDir.c_str(),
                                                    securityIssuersRevocationListDir.c_str(),
                                                    securityIssuersCertificatesDir.c_str());
    if (status.isBad())
        errlogPrintf("%s%s: setting up PKI context failed with status %s\n",
                     sessionName ? "OPC UA Session " : "OPC UA",
                     sessionName ? sessionName->c_str() : "",
                     status.toString().toUtf8());

    if (securityClientCertificateFile.length() && securityClientPrivateKeyFile.length()) {
        if (debug) {
            if (sessionName)
                std::cout << "Session " << *sessionName;
            std::cout << ": (setupClientSecurityInfo) loading client certificate "
                      << securityClientCertificateFile << std::endl;
        }

        UaPkiCertificate cert;
        if (isPEM(securityClientCertificateFile)) {
            cert = UaPkiCertificate::fromPEMFile(UaString(securityClientCertificateFile.c_str()));
        } else {
            cert = UaPkiCertificate::fromDERFile(UaString(securityClientCertificateFile.c_str()));
        }

        if (!cert.isValid()) {
            errlogPrintf("%s%s: configured client certificate is not valid (expired?)\n",
                         sessionName ? "OPC UA Session " : "OPC UA",
                         sessionName ? sessionName->c_str() : "");
            return;
        }

        if (debug) {
            if (sessionName)
                std::cout << "Session " << *sessionName;
            std::cout << ": (setupClientSecurityInfo) loading client private key "
                      << securityClientPrivateKeyFile << std::endl;
        }

        // atm hard-coded: no password for client certificate key
        auto key = UaPkiRsaKeyPair::fromPEMFile(securityClientPrivateKeyFile.c_str(), "");

        if (!UaPkiRsaKeyPair::checkKeyPair(cert.publicKey(), key.privateKey())) {
            errlogPrintf("%s%s: client certificate and client key don't match\n",
                         sessionName ? "OPC UA Session " : "OPC UA",
                         sessionName ? sessionName->c_str() : "");
            return;
        }

// API change in UA SDK 1.6
#if (PROD_MAJOR == 1 && PROD_MINOR < 6)
        securityInfo.clientPrivateKey = key.toDER();
#else
        securityInfo.setClientPrivateKeyDer(key.toDER());
#endif
        securityInfo.clientCertificate = cert.toDER();
    } else {
        if (debug) {
            if (sessionName)
                std::cout << "Session " << *sessionName;
            std::cout << ": (setupClientSecurityInfo) no client certificate configured"
                      << std::endl;
        }
    }
#endif // #ifdef HAS_SECURITY
}

void
SessionUaSdk::show (const int level) const
{
    std::cout << "session="      << name
              << " url="         << serverURL.toUtf8()
              << " status="      << serverStatusString(serverConnectionStatus)
              << " sec-mode="    << securityModeString(securityInfo.messageSecurityMode)
              << "(" << reqSecurityModeString(reqSecurityMode) << ")"
              << " sec-policy="  << securityPolicyString(securityInfo.sSecurityPolicy.toUtf8())
              << "(" << securityPolicyString(reqSecurityPolicyURI.toUtf8()) << ")"
              << " debug="       << debug
              << " batch=";
    if (isConnected())
        std::cout << puasession->maxOperationsPerServiceCall();
    else
        std::cout << "?";
    std::cout << "(" << connectInfo.nMaxOperationsPerServiceCall << ")"
              << " autoconnect=" << (autoConnect ? "y" : "n")
              << " items=" << items.size()
              << " methods=" << methods.size()
              << " registered=" << registeredItemsNo
              << " subscriptions=" << subscriptions.size()
              << " reader=" << reader.maxRequests() << "/"
              << reader.minHoldOff() << "-" << reader.maxHoldOff() << "ms"
              << " writer=" << writer.maxRequests() << "/"
              << writer.minHoldOff() << "-" << writer.maxHoldOff() << "ms"
              << std::endl;

    if (level >= 1) {
        if (namespaceMap.size()) {
            std::cout << "Configured Namespace Mapping "
                      << "(local -> Namespace URI -> server)" << std::endl;
            for (auto p : namespaceMap) {
                std::cout << " " << p.second << " -> " << p.first << " -> "
                          << mapNamespaceIndex(p.second) << std::endl;
            }
        }
        for (auto &it : subscriptions) {
            it.second->show(level-1);
        }
    }

    if (level >= 2) {
        // items that are not monitored, shown like the items of a subscription
        bool header = false;
        for (auto &it : items) {
            if (!it->isMonitored()) {
                if (!header) {
                    std::cout << "subscription=[none]" << std::endl;
                    header = true;
                }
                it->show(level-2);
            }
        }
        if (methods.size()) {
            std::cout << "methods=" << methods.size() << std::endl;
            for (auto &it : methods)
                it->show(level-2);
        }
    }
}

void
SessionUaSdk::showTypes (const int) const
{
    std::cout << "session=" << name
              << " listing custom data types is not supported by the UA SDK back end"
              << std::endl;
}

void
SessionUaSdk::addItemUaSdk (ItemUaSdk *item)
{
    items.push_back(item);
}

void
SessionUaSdk::removeItemUaSdk (ItemUaSdk *item)
{
    auto it = std::find(items.begin(), items.end(), item);
    if (it != items.end())
        items.erase(it);
}

void
SessionUaSdk::addMethodUaSdk (MethodUaSdk *method)
{
    methods.push_back(method);
}

void
SessionUaSdk::removeMethodUaSdk (MethodUaSdk *method)
{
    auto it = std::find(methods.begin(), methods.end(), method);
    if (it != methods.end())
        methods.erase(it);
}

OpcUa_UInt16
SessionUaSdk::mapNamespaceIndex (const OpcUa_UInt16 nsIndex) const
{
    OpcUa_UInt16 serverIndex = nsIndex;
    if (nsIndexMap.size()) {
        auto it = nsIndexMap.find(nsIndex);
        if (it != nsIndexMap.end())
            serverIndex = it->second;
    }
    return serverIndex;
}

inline void
SessionUaSdk::markConnectionLoss()
{
    reader.clear();
    writer.clear();
    // No point in telling the records about the connection loss while the IOC
    // is shutting down - they will not be processed anymore.
    const bool notifyRecords = !isShuttingDown();
    for (auto it : items) {
        it->setState(ConnectionStatus::down);
        if (notifyRecords)
            it->setIncomingEvent(ProcessReason::connectionLoss);
    }
    caller.clear();
    for (auto it : methods) {
        it->setState(ConnectionStatus::down);
        if (notifyRecords)
            it->setIncomingEvent(ProcessReason::connectionLoss);
    }
}

void
SessionUaSdk::setupIdentity()
{
    securityInfo.setAnonymousUserIdentity();

#ifdef HAS_SECURITY
    if (securityIdentityFile.length()) {
        std::ifstream inFile;
        std::string line;
        std::string user;
        std::string certfile;
        std::string keyfile;
        std::string pass;

        inFile.open(securityIdentityFile);
        if (inFile.fail()) {
            errlogPrintf("OPC UA session %s: cannot open credentials file %s\n",
                         name.c_str(),
                         securityIdentityFile.c_str());
        }

        while (std::getline(inFile, line)) {
            size_t hash = line.find_first_of('#');
            size_t equ = line.find_first_of('=');
            if (hash < equ) continue;
            if (equ != std::string::npos) {
                if (line.substr(0, equ) == "user")
                    user = line.substr(equ + 1, std::string::npos);
                else if (line.substr(0, equ) == "pass")
                    pass = line.substr(equ + 1, std::string::npos);
                else if (line.substr(0, equ) == "cert")
                    certfile = line.substr(equ + 1, std::string::npos);
                else if (line.substr(0, equ) == "key")
                    keyfile = line.substr(equ + 1, std::string::npos);
            }
        }

        if (user.length() && pass.length()) {
            if (debug)
                std::cout << "Session " << name.c_str()
                          << ": (setupIdentity) setting Username token (" << user
                          << "/*****)" << std::endl;
            securityUserName = user;
            securityInfo.setUserPasswordUserIdentity(user.c_str(), pass.c_str());

        } else if (certfile.length() && keyfile.length()) {
            if (debug)
                std::cout << "Session " << name << ": (setupIdentity) loading identity certificate "
                          << certfile << std::endl;

            UaPkiCertificate cert;
            if (isPEM(certfile)) {
                cert = UaPkiCertificate::fromPEMFile(certfile.c_str());
            } else {
                cert = UaPkiCertificate::fromDERFile(certfile.c_str());
            }
            if (!cert.isValid())
                errlogPrintf("OPC UA session %s: identity certificate is not valid (expired?)\n",
                             name.c_str());
            UaPkiRsaKeyPair key = UaPkiRsaKeyPair::fromPEMFile(keyfile.c_str(), pass.c_str());
            if (debug)
                std::cout << "Session " << name.c_str()
                          << ": (setupIdentity) setting Certificate token (CN="
                          << cert.commonName().toUtf8() << "; thumb "
                          << cert.thumbPrint().toHex(false).toUtf8() << ")" << std::endl;
            securityUserName = cert.commonName().toUtf8();
            securityInfo.setCertificateUserIdentity(cert.toByteStringDER(), key.toDER());

        } else {
            errlogPrintf(
                "OPC UA session %s: credentials file %s does not contain settings for "
                "Username token (user + pass) or Certificate token (cert + key [+ pass])\n",
                name.c_str(),
                securityIdentityFile.c_str());
        }
    } else
#endif // #ifdef HAS_SECURITY
    {
        if (debug)
            std::cout << "Session " << name.c_str() << ": (setupIdentity) setting Anonymous token"
                      << std::endl;
    }
}

// UaSessionCallback interface

void SessionUaSdk::connectionStatusChanged (
    OpcUa_UInt32             clientConnectionId,
    UaClient::ServerStatus   serverStatus)
{
    OpcUa_ReferenceParameter(clientConnectionId);
    // Don't print Disconnected <-> ConnectionErrorApiReconnect unless in debug mode
    if (debug)
        std::cerr << "Session " << name.c_str() << ": connection status changed from "
                  << serverStatusString(serverConnectionStatus) << " to "
                  << serverStatusString(serverStatus) << std::endl;

    switch (serverStatus) {

        // "The monitoring of the connection to the server detected an error
        // and is trying to reconnect to the server."
    case UaClient::ConnectionErrorApiReconnect:
        // "The server sent a shut-down event and the client API tries a reconnect."
    case UaClient::ServerShutdown:
        if (serverConnectionStatus == UaClient::Connected
            || serverConnectionStatus == UaClient::ConnectionWarningWatchdogTimeout) {
            markConnectionLoss();
            // Reconnect after losing an established session (independent
            // of autoconnect, which governs failed connection attempts):
            // the SDK reconnects in the background, but a manual connect
            // stops that, and its failures must be retried.
            // Not after a manual disconnect (opcuaDisconnect).
            if (!autoConnectSuspended)
                reconnectAfterLoss = true;
        }
        if (serverStatus == UaClient::ServerShutdown)
            registeredItemsNo = 0;
        if (serverConnectionStatus != UaClient::Disconnected)
            errlogPrintf("OPC UA session %s: disconnected\n", name.c_str());
        if (autoConnect)
            autoConnector.start();
        break;

        // "The connection to the server is deactivated by the user of the client API."
    case UaClient::Disconnected:
        if (serverConnectionStatus == UaClient::Connected) {
            errlogPrintf("OPC UA session %s: disconnected\n", name.c_str());
            markConnectionLoss();
            registeredItemsNo = 0;
        }

        break;

        // "The monitoring of the connection to the server indicated
        // a potential connection problem."
    case UaClient::ConnectionWarningWatchdogTimeout:
        break;

        // "The connection to the server is established and is working in normal mode."
    case UaClient::Connected: {
        // Setting up the session may take a while - atExit() must wait for it to finish
        Guard G(connectHandlerLock);
        // Manually disconnected while this (automatic) attempt was running:
        // don't set up the session, the waiting disconnect closes it
        if (shuttingDown || autoConnectSuspended)
            break;
        reconnectAfterLoss = false;
        if (serverConnectionStatus == UaClient::Disconnected
            || serverConnectionStatus == UaClient::ConnectionErrorApiReconnect
            || serverConnectionStatus == UaClient::NewSessionCreated) {
            std::string token;
            auto type = securityInfo.pUserIdentityToken()->getTokenType();
            if (type == OpcUa_UserTokenType_UserName)
                token = " (username token)";
            else if (type == OpcUa_UserTokenType_Certificate)
                token = " (certificate token)";
            errlogPrintf(
                "OPC UA session %s: connected as '%s'%s (sec-mode: %s; sec-policy: %s)\n",
                name.c_str(),
                (securityUserName.length() ? securityUserName.c_str() : "Anonymous"),
                token.c_str(),
                securityModeString(securityInfo.messageSecurityMode),
                securityPolicyString(securityInfo.sSecurityPolicy.toUtf8()).c_str());
            if (securityInfo.messageSecurityMode == OpcUa_MessageSecurityMode_None) {
                errlogPrintf("OPC UA session %s: WARNING - this session uses *** NO SECURITY ***\n",
                             name.c_str());
            }
        }
        if (serverConnectionStatus == UaClient::Disconnected) {
            updateNamespaceMap(puasession->getNamespaceTable());
            rebuildNodeIds();
            resolveBrowsePaths();
            registerNodes();
            createAllSubscriptions();
        } else {
            // Reconnected with the existing session: create the subscriptions
            // that could not be created before (e.g., connection lost in between)
            for (auto &it : subscriptions)
                if (!it.second->isCreated())
                    it.second->create();
        }
        if (serverConnectionStatus != UaClient::ConnectionWarningWatchdogTimeout) {
            initializeMethods();
            auto cargo = std::vector<std::shared_ptr<ReadRequest>>();
            cargo.reserve(items.size());
            for (auto it : items) {
                if (!it->isResolved())
                    continue;
                it->setState(ConnectionStatus::initialRead);
                cargo.push_back(std::make_shared<ReadRequest>());
                cargo.back()->item = it;
            }
            if (debug) {
                std::cout << "Session " << name.c_str()
                          << ": triggering initial read for "
                          << cargo.size() << " of " << items.size() << " items" << std::endl;
            }
            // status needs to be updated before requests are being issued
            serverConnectionStatus = serverStatus;
            reader.pushRequest(cargo, menuPriorityHIGH);
            // Wait for initial read to finish
            while (!reader.empty(menuPriorityHIGH) && !shuttingDown) {
                epicsThreadSleep(.1);
            }
            epicsThreadSleep(.1);
            if (!shuttingDown)
                addAllMonitoredItems();
        }
        break;
    }

        // "The client was not able to reuse the old session
        // and created a new session during reconnect.
        // This requires to redo register nodes for the new session
        // or to read the namespace array."
    case UaClient::NewSessionCreated: {
        Guard G(connectHandlerLock);
        if (shuttingDown)
            break;
        updateNamespaceMap(puasession->getNamespaceTable());
        rebuildNodeIds();
        resolveBrowsePaths();
        registerNodes();
        initializeMethods();
        createAllSubscriptions();
        addAllMonitoredItems();
        break;
    }
    }
    serverConnectionStatus = serverStatus;
}

const EnumChoices*
SessionUaSdk::getEnumChoices(const UaEnumDefinition& enumDefinition) const
{
    if (!enumDefinition.childrenCount())
        return nullptr;
    auto enumChoices = new EnumChoices;
    for (int i = 0; i < enumDefinition.childrenCount(); i++) {
        const UaEnumValue& choice = enumDefinition.child(i);
        enumChoices->emplace(choice.value(), choice.name().toUtf8());
    }
    return enumChoices;
}

void
SessionUaSdk::readComplete (OpcUa_UInt32 transactionId,
                            const UaStatus &result,
                            const UaDataValues &values,
                            const UaDiagnosticInfos &diagnosticInfos)
{
    Guard G(opslock);
    auto it = outstandingOps.find(transactionId);
    if (it == outstandingOps.end()) {
        errlogPrintf("OPC UA session %s: (readComplete) received a callback "
                     "with unknown transaction id %u - ignored\n",
                     name.c_str(), transactionId);
    } else if (result.isGood()) {
        if (debug >= 2)
            std::cout << "Session " << name.c_str()
                      << ": (readComplete) getting data for read service"
                      << " (transaction id " << transactionId
                      << "; data for " << values.length() << " items)" << std::endl;
        // The request contains one (value) or two (type and value) nodes per item
        const size_t noOfItems = (*it->second).size();
        const bool hasTypes = values.length() >= 2 * noOfItems;
        if (values.length() != (hasTypes ? 2 : 1) * noOfItems)
            errlogPrintf("OPC UA session %s: (readComplete) received a callback "
                         "with %u values for a request containing %lu items\n",
                         name.c_str(), values.length(), (*it->second).size());
        OpcUa_UInt32 i = 0;
        for (auto item : (*it->second)) {
            if (i >= values.length()) {
                item->setIncomingEvent(ProcessReason::readFailure);
            } else {
                UaNodeId typeId;
                if (hasTypes) {
                    if (OpcUa_IsGood(values[i].StatusCode)) {
                        UaVariant(values[i].Value).toNodeId(typeId);
                    }
                    i++;
                }
                if (debug >= 5) {
                    std::cout << "** Session " << name.c_str()
                              << ": (readComplete) getting data for item "
                              << item->getNodeId().toXmlString().toUtf8() << std::endl;
                }
                ProcessReason reason = ProcessReason::readComplete;
                if (OpcUa_IsNotGood(values[i].StatusCode))
                    reason = ProcessReason::readFailure;
                item->setIncomingData(values[i], reason, &typeId);
                i++;
            }
        }
        outstandingOps.erase(it);
    } else {
        if (debug)
            std::cout << "Session " << name.c_str()
                      << ": (readComplete) for read service"
                      << " (transaction id " << transactionId
                      << ") failed with status " << result.toString().toUtf8() << std::endl;
        for (auto item : (*it->second)) {
            if (debug >= 5) {
                std::cout << "** Session " << name.c_str()
                          << ": (readComplete) filing read error (no data) for item "
                          << item->getNodeId().toXmlString().toUtf8() << std::endl;
            }
            item->setIncomingEvent(ProcessReason::readFailure);
            // Not doing initial write if the read has failed
            item->setState(ConnectionStatus::up);
        }
        outstandingOps.erase(it);
    }
}

void
SessionUaSdk::writeComplete (OpcUa_UInt32 transactionId,
                             const UaStatus&          result,
                             const UaStatusCodeArray& results,
                             const UaDiagnosticInfos& diagnosticInfos)
{
    Guard G(opslock);
    auto it = outstandingOps.find(transactionId);
    if (it == outstandingOps.end()) {
        errlogPrintf("OPC UA session %s: (writeComplete) received a callback "
                     "with unknown transaction id %u - ignored\n",
                     name.c_str(), transactionId);
    } else if (result.isGood()) {
        if (debug >= 2)
            std::cout << "Session " << name.c_str()
                      << ": (writeComplete) getting results for write service"
                      << " (transaction id " << transactionId
                      << "; results for " << results.length() << " items)" << std::endl;
        OpcUa_UInt32 i = 0;
        for (auto item : (*it->second)) {
            if (debug >= 5) {
                std::cout << "** Session " << name.c_str()
                          << ": (writeComplete) getting results for item "
                          << item->getNodeId().toXmlString().toUtf8() << std::endl;
            }
            ProcessReason reason = ProcessReason::writeComplete;
            if (OpcUa_IsBad(results[i]))
                reason = ProcessReason::writeFailure;
            item->setIncomingEvent(reason);
            item->setState(ConnectionStatus::up);
            i++;
        }
        outstandingOps.erase(it);
    } else {
        if (debug)
            std::cout << "Session " << name.c_str()
                      << ": (writeComplete) for write service"
                      << " (transaction id " << transactionId
                      << ") failed with status " << result.toString().toUtf8() << std::endl;
        for (auto item : (*it->second)) {
            if (debug >= 5) {
                std::cout << "** Session " << name.c_str()
                          << ": (writeComplete) filing write error for item "
                          << item->getNodeId().toXmlString().toUtf8() << std::endl;
            }
            item->setIncomingEvent(ProcessReason::writeFailure);
            item->setState(ConnectionStatus::up);
        }
        outstandingOps.erase(it);
    }
}

void
SessionUaSdk::callComplete (OpcUa_UInt32 transactionId,
                            const UaStatus &result,
                            const CallOut &callResponse)
{
    Guard G(opslock);
    auto it = outstandingOps.find(transactionId);
    if (it == outstandingOps.end()) {
        errlogPrintf("OPC UA session %s: (callComplete) received a callback "
                     "with unknown transaction id %u - ignored\n",
                     name.c_str(), transactionId);
    } else {
        if (debug >= 2)
            std::cout << "Session " << name.c_str()
                      << ": (callComplete) getting results for call service"
                      << " (transaction id " << transactionId
                      << "; status " << result.toString().toUtf8() << ")" << std::endl;
        for (auto item : (*it->second))
            static_cast<MethodUaSdk *>(item)->setCallResult(result, callResponse);
        outstandingOps.erase(it);
    }
}

void
SessionUaSdk::showAll (const int level)
{
    unsigned int connected = 0;
    unsigned int subscriptions = 0;
    unsigned long int items = 0;

    for (auto &it : sessions) {
        if (it.second->isConnected()) connected++;
        subscriptions += it.second->noOfSubscriptions();
        items += it.second->noOfItems();
    }
    std::cout << "OPC UA: total of "
              << sessions.size() << " session(s) ("
              << connected << " connected) with "
              << subscriptions << " subscription(s) and "
              << items << " items" << std::endl;
    if (level >= 1) {
        for (auto &it : sessions) {
            it.second->show(level-1);
        }
    }
}

SessionUaSdk::~SessionUaSdk ()
{
    if (puasession) {
        if (isConnected()) {
            ServiceSettings serviceSettings;
            puasession->disconnect(serviceSettings, OpcUa_True);
        }
        delete puasession;
    }
}

void
SessionUaSdk::initHook (initHookState state)
{
    switch (state) {
    case initHookAfterIocRunning:
    {
        errlogPrintf("OPC UA: Autoconnecting sessions\n");
        for (auto &it : sessions) {
            it.second->markConnectionLoss();
            it.second->initialConnect();
        }
        epicsThreadOnce(&DevOpcua::session_uasdk_atexit_once, &DevOpcua::session_uasdk_atexit_register, nullptr);
        break;
    }
    default:
        break;
    }
}

void
SessionUaSdk::atExit (void *junk)
{
    (void)junk;
    // The EPICS database is still running at this point (Base registers the
    // handler that stops the scan and callback threads during iocInit, i.e.
    // before this one, and atExit handlers run in reverse order).
    // Announce the shutdown first, so that everything the closing sessions and
    // the still processing records produce from now on is discarded quietly.
    announceShutdown();
    errlogPrintf("OPC UA: Disconnecting sessions\n");
    // Stop all reconnects first (waits for running connect attempts)
    for (auto &it : sessions)
        it.second->beginShutdown();
    for (auto &it : sessions) {
        SessionUaSdk *session = it.second;
        // Wait for a running connection handler to finish
        // (it bails out early as shuttingDown is set)
        { Guard G(session->connectHandlerLock); }
        // See #130 and reverted commit ab7184ef
        // Make sure low-level session is valid before running disconnect()
        if (session->puasession && session->isConnected())
            session->disconnect();
    }
    // Matches the UaPlatformLayer::init() call in Session::initOnce();
    // needed to avoid the SDK's static destructors segfault on process exit
    UaPlatformLayer::cleanup();
}

} // namespace DevOpcua
