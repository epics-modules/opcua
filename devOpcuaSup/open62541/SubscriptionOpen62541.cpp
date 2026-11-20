/*************************************************************************\
* Copyright (c) 2018-2021 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Dirk Zimoch <dirk.zimoch@psi.ch>
 *
 *  based on the UaSdk implementation by Ralph Lange <ralph.lange@gmx.de>
 */

#define epicsExportSharedSymbols
#include "SubscriptionOpen62541.h"
#include "ItemOpen62541.h"
#include "OpcuaRegistry.h"
#include "RecordConnector.h"
#include "devOpcua.h"

#include <errlog.h>
#include <epicsTime.h>

#include <open62541/client_subscriptions.h>

#include <iostream>
#include <sstream>
#include <string>
#include <map>
#include <algorithm>

// Note: No guard needed for UA_Client_* functions calls because SubscriptionOpen62541 methods
// are either called by UA_Client_run_iterate via SessionOpen62541::connectionStatusChanged
// or via guarded Session methods

namespace DevOpcua {

Registry<SubscriptionOpen62541> SubscriptionOpen62541::subscriptions;

SubscriptionOpen62541::SubscriptionOpen62541 (const std::string &name, SessionOpen62541 &session,
                                              const double publishingInterval)
    : Subscription(name)
    , session(session)
    //TODO: add runtime support for subscription enable/disable
    , requestedSettings(UA_CreateSubscriptionRequest_default())
    , enable(true)
{
    UA_CreateSubscriptionResponse_init(&subscriptionSettings);
    // keep the default timeout
    double deftimeout = requestedSettings.requestedPublishingInterval * requestedSettings.requestedLifetimeCount;
    subscriptionSettings.revisedPublishingInterval = requestedSettings.requestedPublishingInterval = publishingInterval;
    subscriptionSettings.revisedLifetimeCount = requestedSettings.requestedLifetimeCount = static_cast<UA_UInt32>(deftimeout / publishingInterval);

    subscriptions.insert({name, this});
    session.subscriptions[name] = this;
}

void SubscriptionOpen62541::setOption(const std::string &name, const std::string &value)
{
    if (debug || name == "debug")
        std::cerr << "Subscription " << this->name
                  << ": setting option " << name
                  << " to " << value
                  << std::endl;

    if (name == "debug") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        debug = ul;
    } else if (name == "resetstats") {
        stats.reset();
    } else if (name == "priority") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        if (ul > 255ul)
            errlogPrintf("option '%s' value out of range - ignored\n", name.c_str());
        else
            requestedSettings.priority = static_cast<UA_Byte>(ul);
    } else {
        errlogPrintf("unknown option '%s' - ignored\n", name.c_str());
    }
}

void
SubscriptionOpen62541::showOption (const std::string &name) const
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
            std::cout << "subscription=" << this->name << " " << key << "=" << value << std::endl;
        }
    };

    if (all)
        std::cout << "subscription=" << this->name << " options:" << std::endl;

    show("debug", std::to_string(debug));
    show("priority", std::to_string(static_cast<int>(requestedSettings.priority)));

    if (!all && !found)
        errlogPrintf("unknown option '%s'\n", name.c_str());
}

void
SubscriptionOpen62541::show (int level) const
{
    std::cout << "subscription=" << name
              << " session="     << session.getName()
              << " interval="    << subscriptionSettings.revisedPublishingInterval
              << "("             << requestedSettings.requestedPublishingInterval  << ")"
              << " prio="        << static_cast<int>(requestedSettings.priority)
              << " enable="
              << (subscriptionSettings.subscriptionId ? (requestedSettings.publishingEnabled ? "y" : "n") : "?")
              << "(" << (enable ? "Y" : "N") << ")"
              << " debug=" << debug
              << " items=" << items.size();
    stats.show(std::cout);
    std::cout << std::endl;

    if (level >= 1) {
        for (auto &it : items) {
            it->show(level-1);
        }
    }
}

void
SubscriptionOpen62541::showAll (int level)
{
    std::cout << "OPC UA: "
              << subscriptions.size() << " subscription(s) configured"
              << std::endl;
    if (level >= 1) {
        for (auto &it : subscriptions) {
            it.second->show(level-1);
        }
    }
}

Session &
SubscriptionOpen62541::getSession () const
{
    return static_cast<Session &>(session);
}


SessionOpen62541 &
SubscriptionOpen62541::getSessionOpen62541 () const
{
    return session;
}

void
SubscriptionOpen62541::create ()
{
    if (debug) {
        std::cerr << "Subscription " << name
                  << ": creating with interval=" << requestedSettings.requestedPublishingInterval
                  << " lifetime=" << requestedSettings.requestedLifetimeCount
                  << " keepalive=" << requestedSettings.requestedMaxKeepAliveCount
                  << std::endl;
    }
    subscriptionSettings = UA_Client_Subscriptions_create(session.client,
        requestedSettings, this, [] (UA_Client *client, UA_UInt32 subscriptionId,
            void *context, UA_StatusChangeNotification *notification) {
                static_cast<SubscriptionOpen62541*>(context)->
                    subscriptionStatusChanged(notification->status);
            }, NULL);
    if (subscriptionSettings.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        errlogPrintf("OPC UA subscription %s: createSubscription on session %s failed (%s)\n",
                    name.c_str(), session.getName().c_str(),
                    UA_StatusCode_name(subscriptionSettings.responseHeader.serviceResult));
    } else {
        if (debug)
            errlogPrintf("OPC UA subscription %s on session %s created (%s)\n",
                    name.c_str(), session.getName().c_str(),
                    UA_StatusCode_name(subscriptionSettings.responseHeader.serviceResult));
    }
}

void
SubscriptionOpen62541::addMonitoredItems ()
{
    UA_UInt32 i;
    UA_MonitoredItemCreateRequest monitoredItemCreateRequest;
    UA_MonitoredItemCreateResult monitoredItemCreateResult;
    UA_DataChangeFilter dataChangeFilter;

    if (items.size()) {
        monitoredItemCreateResult.statusCode = UA_STATUSCODE_GOOD; // suppress compiler warning
        i = 0;
        for (auto &it : items) {
            if (!it->isResolved())
                continue;
            UA_MonitoredItemCreateRequest_init(&monitoredItemCreateRequest);
            monitoredItemCreateRequest.itemToMonitor.nodeId = it->getNodeId();
            monitoredItemCreateRequest.itemToMonitor.attributeId = UA_ATTRIBUTEID_VALUE;
            monitoredItemCreateRequest.monitoringMode = UA_MONITORINGMODE_REPORTING;
            monitoredItemCreateRequest.requestedParameters.clientHandle = i;
            monitoredItemCreateRequest.requestedParameters.samplingInterval = it->linkinfo.samplingInterval;
            monitoredItemCreateRequest.requestedParameters.queueSize = it->linkinfo.queueSize;
            monitoredItemCreateRequest.requestedParameters.discardOldest = it->linkinfo.discardOldest;
            if (it->linkinfo.deadband > 0.0) {
                UA_DataChangeFilter_init(&dataChangeFilter);
                dataChangeFilter.deadbandType = UA_DEADBANDTYPE_ABSOLUTE;
                dataChangeFilter.deadbandValue = it->linkinfo.deadband;
                dataChangeFilter.trigger = UA_DATACHANGETRIGGER_STATUSVALUE;
                UA_ExtensionObject *filter = &monitoredItemCreateRequest.requestedParameters.filter;
                filter->content.decoded.data = &dataChangeFilter;
                filter->content.decoded.type = &UA_TYPES[UA_TYPES_DATACHANGEFILTER];
                filter->encoding = UA_EXTENSIONOBJECT_DECODED;
            }
            monitoredItemCreateResult = UA_Client_MonitoredItems_createDataChange(
                session.client, subscriptionSettings.subscriptionId, UA_TIMESTAMPSTORETURN_BOTH,
                monitoredItemCreateRequest, it, [] (UA_Client *client, UA_UInt32 subId, void *subContext,
                         UA_UInt32 monId, void *monContext, UA_DataValue *value) {
                            static_cast<SubscriptionOpen62541*>(subContext)->
                                dataChange(monId, *static_cast<ItemOpen62541*>(monContext), value);
                         }, nullptr /* deleteCallback */);
            if (monitoredItemCreateResult.statusCode == UA_STATUSCODE_GOOD) {
                it->setRevisedSamplingInterval(monitoredItemCreateResult.revisedSamplingInterval);
                it->setRevisedQueueSize(monitoredItemCreateResult.revisedQueueSize);
                if (debug >= 5) {
                    std::cout << "** OPC UA record " << it->recConnector->getRecordName()
                              << " monitored item " << monitoredItemCreateRequest.itemToMonitor.nodeId
                              << " succeeded with id " << monitoredItemCreateResult.monitoredItemId
                              << " revised sampling interval " << monitoredItemCreateResult.revisedSamplingInterval
                              << " revised queue size " << monitoredItemCreateResult.revisedQueueSize
                              << std::endl;
                }
            } else {
                std::cerr << "OPC UA record " << it->recConnector->getRecordName()
                          << " monitored item " << monitoredItemCreateRequest.itemToMonitor.nodeId
                          << " failed with error " << UA_StatusCode_name(monitoredItemCreateResult.statusCode)
                          << std::endl;
                it->setIncomingEvent(ProcessReason::connectionLoss);
            }
            i++;
        }
        if (debug)
            std::cout << "Subscription " << name << "@" << session.getName()
                      << ": created " << i << " monitored items ("
                      << UA_StatusCode_name(monitoredItemCreateResult.statusCode) << ")" << std::endl;
    }
}

void
SubscriptionOpen62541::clear ()
{
    if (session.client) {
        UA_StatusCode status = UA_Client_Subscriptions_deleteSingle(
            session.client, subscriptionSettings.subscriptionId);
        if (debug)
            std::cerr << "Subscription " << name
                      << "@" << session.getName()
                      << ": (clear) deleting subscription " << subscriptionSettings.subscriptionId
                      << " (" << UA_StatusCode_name(status) << ")"
                      << std::endl;
    }
    subscriptionSettings.subscriptionId = 0;
}

void
SubscriptionOpen62541::addItemOpen62541 (ItemOpen62541 *item)
{
    items.push_back(item);
}

void
SubscriptionOpen62541::removeItemOpen62541 (ItemOpen62541 *item)
{
    auto it = std::find(items.begin(), items.end(), item);
    if (it != items.end())
        items.erase(it);
}


// callbacks

void
SubscriptionOpen62541::subscriptionStatusChanged (UA_StatusCode status)
{
    errlogPrintf("Subscription %s status changed to %s\n",
        name.c_str(), UA_StatusCode_name(status));
}

void
SubscriptionOpen62541::dataChange (UA_UInt32 monitorId, ItemOpen62541 &item, UA_DataValue *value)
{
    if (debug >= 5) {
        std::cout << "** Subscription " << name
                  << "@" << session.getName()
                  << ": (dataChange) getting data for item " << monitorId
                  << " " << item.getNodeId();
        if (item.hasBrowsePath())
            std::cout << "/" << item.linkinfo.browsePathString;
        else if (item.isRegistered() && ! item.linkinfo.identifierIsNumeric)
            std::cout << "/" << item.linkinfo.identifierString;
        std::cout << " = " << value->value << std::endl;
    }
    const epicsUInt64 start = DataChangeStats::now();

    item.setIncomingData(*value, ProcessReason::incomingData);

    // The client library calls this once per item: sum up (see recordDataChangeStats())
    const epicsUInt64 durationNs = DataChangeStats::elapsed(start, DataChangeStats::now());
    batchNotifications++;
    batchNs += durationNs;
    if (durationNs > batchMaxItemNs) {
        batchMaxItemNs = durationNs;
        batchMaxItem = &item;
    }
}

void
SubscriptionOpen62541::recordDataChangeStats ()
{
    if (!batchNotifications)
        return;
    ItemOpen62541 *maxItem = batchMaxItem;
    stats.record(batchNs, batchNotifications, subscriptionSettings.revisedPublishingInterval, batchMaxItemNs,
                 [maxItem]() {
                     std::ostringstream os;
                     os << maxItem->getNodeId();
                     return os.str();
                 });
    batchNotifications = 0;
    batchNs = 0;
    batchMaxItemNs = 0;
    batchMaxItem = nullptr;
}

} // namespace DevOpcua
