/*************************************************************************\
* Copyright (c) 2018-2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Dirk Zimoch <dirk.zimoch@psi.ch>
 *
 *  based on the UaSdk implementation by Ralph Lange <ralph.lange@gmx.de>
 */

#ifndef DEVOPCUA_ITEMOPEN62541_H
#define DEVOPCUA_ITEMOPEN62541_H

#include "Item.h"
#include "ElementTree.h"
#include "SessionOpen62541.h"

#include <open62541/client.h>

namespace DevOpcua {

class SubscriptionOpen62541;
class DataElementOpen62541;
class DataElementOpen62541Node;

/**
 * @brief The ItemOpen62541 inplementation of an OPC UA item.
 *
 * See DevOpcua::Item
 */
class ItemOpen62541 : public Item
{
    friend class DataElementOpen62541;
    friend class DataElementOpen62541Node;
    friend class DataElementOpen62541Leaf;

public:
    /**
     * @brief Constructor for an OPC UA item (implementation).
     * @param info  configuration as parsed from the EPICS database
     */
    ItemOpen62541(const linkInfo &info);
    ~ItemOpen62541() override;

    /**
     * @brief Rebuild the node id from link info structure.
     * @param info  configuration as parsed from the EPICS database
     */
    void rebuildNodeId();

    /**
     * @brief Request beginRead service. See DevOpcua::Item::requestRead
     */
    virtual void requestRead() override { session->requestRead(*this); }

    /**
     * @brief Request beginWrite service. See DevOpcua::Item::requestWrite
     */
    virtual void requestWrite() override { session->requestWrite(*this); }

    /**
     * @brief Schedule a write request if item data is "dirty".
     * See DevOpcua::Item::requestWriteIfDirty
     */
    virtual void requestWriteIfDirty() override;

    /**
     * @brief Print configuration and status. See DevOpcua::Item::show
     */
    virtual void show(int level) const override;

    /**
     * @brief Return monitored status. See DevOpcua::Item::isMonitored
     */
    virtual bool isMonitored() const override { return !!subscription; }

    /**
     * @brief Return OPC UA status code and text.
     * See DevOpcua::Item::getStatus
     */
    virtual void getStatus(epicsUInt32 *code,
                           char *text = nullptr,
                           const epicsUInt32 len = 0,
                           epicsTimeStamp *ts = nullptr) override;

    /**
     * @brief Set the EPICS-related state of the item.
     * See DevOpcua::Item::setState
     */
    virtual void setState(const ConnectionStatus state) override;

    /**
     * @brief Return registered status.
     */
    bool isRegistered() const { return registered; }

    /**
     * @brief Return true if the item is configured through a browse path.
     */
    bool hasBrowsePath() const { return !linkinfo.browsePath.empty(); }

    /**
     * @brief Return true if the item's node id is known (always true for items
     * configured through a node id, true after successful resolution for items
     * configured through a browse path).
     */
    bool isResolved() const { return resolved; }

    /**
     * @brief Set the node id that the browse path has been resolved to.
     * @param id  resolved node id
     */
    void setResolvedNodeId(const UA_NodeId &id)
    { UA_NodeId_clear(&nodeId); UA_NodeId_copy(&id, &nodeId); resolved = true; }

    /**
     * @brief Setter for the node id of this item.
     * @return node id
     */
    void setRegisteredNodeId(const UA_NodeId &id)
    { UA_NodeId_clear(&nodeId); UA_NodeId_copy(&id, &nodeId); registered = true; }

    /**
     * @brief Getter that returns the node id of this item.
     * @return node id
     */
    const UA_NodeId &getNodeId() const { return nodeId; }

    /**
     * @brief Setter for the status of a read operation.
     * @param status  status code received by the client library
     */
    void setLastStatus(const UA_StatusCode &status) { lastStatus = status; }

    /**
     * @brief Getter for the status of the last read operation.
     * @return read status
     */
    UA_StatusCode getLastStatus() { return lastStatus; }

    /**
     * @brief Setter for the reason of an operation.
     * @param reason  new reason to be cached
     */
    void setReason(const ProcessReason reason) { lastReason = reason; }

    /**
     * @brief Getter for the reason of the most recent operation.
     * @return process reason
     */
    ProcessReason getReason() { return lastReason; }

    /**
     * @brief Get a structure definition from the session dictionary.
     * @param dataTypeId data type of the extension object
     * @return structure definition
     */
// TODO: implement structured data
//    UaStructureDefinition structureDefinition(const UA_NodeId &dataTypeId)
//    { return session->structureDefinition(dataTypeId); }

    /**
     * @brief Copy out then discard the outgoing data value.
     *
     * Called from the OPC UA client worker thread when data is being
     * assembled in OPC UA session for sending.
     *
     * @param[out] wvalue reference to WriteValue (target of copy)
     * @param[out] types  custom types the copied data refers to
     */
    void copyAndClearOutgoingData(UA_WriteValue &wvalue, std::shared_ptr<const void> &types);

    /**
     * @brief Push an incoming data value down the root element.
     *
     * Called from the OPC UA client worker thread when new data is
     * received from the OPC UA session.
     *
     * @param value  new value for this data element
     * @param reason  reason for this value update
     */
    void setIncomingData(UA_DataValue &value, ProcessReason reason);

    /**
     * @brief Push an incoming event down the root element.
     *
     * Called from the OPC UA client worker thread when an out-of-band
     * event was received (connection loss).
     *
     * @param reason  reason for this value update
     */
    virtual void setIncomingEvent(ProcessReason reason);

     /**
     * @brief Mark the item as dirty and set up itemRecord processing.
     */
    void markAsDirty();

   /**
     * @brief Setter for the revised sampling interval.
     * @param status  status code received by the client library
     */
    void setRevisedSamplingInterval(const UA_Double &interval)
    { revisedSamplingInterval = interval; }

    /**
     * @brief Setter for the revised sampling interval.
     * @param status  status code received by the client library
     */
    void setRevisedQueueSize(const UA_UInt32 &qsize)
    { revisedQueueSize = qsize; }

    /**
     * @brief Convert OPC UA time stamp to EPICS time stamp.
     *
     * Values outside the range of EPICS time stamps are saturated,
     * see uaDateTimeToEpicsTimeStamp().
     *
     * @param dt time stamp in UA_DateTime format
     * @param pico10 10 picosecond resolution counter
     * @return EPICS time stamp
     */
    static epicsTime uaToEpicsTime(const UA_DateTime &dt, const UA_UInt16 pico10);

    /**
     * @brief Get debug level (from itemRecord or via TOP DataElement)
     * @return debug level
     */
    int debug() const;

    typedef ElementTree<DataElementOpen62541Node, DataElementOpen62541, ItemOpen62541> DataTree;

    /**
     * @brief Get the data element tree that a record's data element is added to.
     *
     * @param pconnector  record connector of the record to add
     * @return reference to the element tree
     */
    virtual DataTree &elementTree(const RecordConnector *) { return dataTree; }

protected:
    /**
     * @brief Check if the item belongs to an opcuaItem or opcuaMethod record.
     */
    bool hasItemRecord() const { return linkinfo.isItemRecord || linkinfo.isMethodRecord; }

    SubscriptionOpen62541 *subscription;   /**< raw pointer to subscription (if monitored) */
    SessionOpen62541 *session;             /**< raw pointer to session */
    UA_NodeId nodeId;                      /**< node id of this item */
    bool registered;                       /**< flag for registration status */
    bool resolved;                         /**< node id is known (browse path resolved) */
    UA_Double revisedSamplingInterval;     /**< server-revised sampling interval */
    UA_UInt32 revisedQueueSize;            /**< server-revised queue size */
    DataTree dataTree;                     /**< data element tree */
    epicsMutex dataTreeWriteLock;          /**< lock for dirty flag */
    std::shared_ptr<const void> incomingTypes; /**< custom types of the data being pushed into the tree */
    bool dataTreeDirty;                    /**< true if any element has been modified */
    unsigned int dataTreeNoOfNodes;        /**< number of nodes */
    unsigned int dataTreeNoOfLeafs;        /**< number of leafs */
    UA_StatusCode lastStatus;              /**< status code of most recent service */
    ProcessReason lastReason;              /**< most recent processing reason */
    epicsTime tsClient;                    /**< client (local) time stamp */
    epicsTime tsServer;                    /**< server time stamp */
    epicsTime tsSource;                    /**< source time stamp */
    epicsTime tsData;                      /**< data time stamp */
};

inline std::ostream& operator << (std::ostream& os, const ItemOpen62541& item)
{
    return os << item.getNodeId();
}

inline std::ostream& operator << (std::ostream& os, const ItemOpen62541* pitem)
{
    return os << pitem->getNodeId();
}

} // namespace DevOpcua

#endif // DEVOPCUA_ITEMOPEN62541_H
