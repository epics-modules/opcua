/*************************************************************************\
* Copyright (c) 2018-2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 *
 *  based on prototype work by Bernhard Kuner <bernhard.kuner@helmholtz-berlin.de>
 *  and example code from the Unified Automation C++ Based OPC UA Client SDK
 */

#ifndef DEVOPCUA_DATAELEMENTUASDKNODE_H
#define DEVOPCUA_DATAELEMENTUASDKNODE_H

#include <vector>
#include <unordered_map>
#include <memory>

#include <uabinarydecoder.h>
#include <uaextensionobject.h>
#include <uagenericstructurevalue.h>
#include <uastructurefield.h>
#include <uavariant.h>

#include <epicsMutex.h>

#include "DataElementUaSdk.h"

namespace DevOpcua {

class DataElementUaSdkNode : public DataElementUaSdk
{
public:
    DataElementUaSdkNode(const std::string &name, class ItemUaSdk *pitem);
    virtual ~DataElementUaSdkNode () override;

    /* ElementTree node interface methods */
    virtual bool isLeaf() const override { return false; }
    virtual void addChild(std::weak_ptr<DataElementUaSdk> elem) override;
    virtual std::shared_ptr<DataElementUaSdk> findChild(const std::string &name) const override;

    virtual void show(const int level, const unsigned int indent) const override;

    virtual void setIncomingData(const UaVariant &value,
                                 ProcessReason reason,
                                 const std::string *timefrom = nullptr,
                                 const UaNodeId *typeId = nullptr) override;
    virtual void setIncomingEvent(ProcessReason reason) override;
    virtual void setState(const ConnectionStatus state) override;
    virtual const UaVariant &getOutgoingData() override;
    virtual void clearOutgoingData() override;
    virtual void requestRecordProcessing(const ProcessReason reason) const override;

    virtual void setArguments(const std::vector<std::string> &names,
                              const std::vector<UaNodeId> &dataTypes) override
    {
        argumentNames = names;
        argumentTypes = dataTypes;
        elementMap.clear();
        mapped = false;
    }

private:
    void createArgumentMap();
    void setIncomingArguments(const UaVariant &value, ProcessReason reason);
    bool updateOutgoingArguments();

    virtual bool isDirty() const override { return true; }
    virtual void markAsDirty() override {}

    /**
     * @brief Update for a child element, collected while decoding.
     *
     * Updates are delivered after decoding has finished (and the cache lock has been released):
     * this makes the data timestamp available to all members, delivers nothing for malformed data,
     * and avoids taking the record locks while holding the cache lock.
     */
    struct PendingUpdate
    {
        std::shared_ptr<DataElementUaSdk> pelem;
        UaVariant value;
        ProcessReason reason;        /**< for an absent member: reason of the structure update */
        bool missing;                /**< absent member: value unused, deliver an empty value of the type below */
        OpcUa_BuiltInType missingType;
        bool missingArray;
    };
    using UpdateSink = std::vector<PendingUpdate>;

    /** @brief Map the incoming data to the child elements, collecting their updates (needs the cache lock). */
    void collectIncomingData(const UaVariant &value,
                             ProcessReason reason,
                             const std::string *timefrom,
                             UpdateSink &pending);

    /**
     * @brief Decode the binary encoded body of this node's structure, pushing the members
     * directly into the child elements.
     *
     * Nested structures are decoded recursively into the corresponding child nodes,
     * without creating intermediate UaGenericStructureValue objects (whose construction
     * by the SDK creates default values for the complete subtree on every level).
     *
     * @param decoder  binary decoder, positioned at the start of the structure
     * @param reason  process reason for the child elements
     * @param pending  collects the updates for the child elements
     * @return status of decoding (bad: data malformed)
     */
    OpcUa_StatusCode decodeStructure(UaBinaryDecoder &decoder, ProcessReason reason, UpdateSink &pending);
    /** @brief Decode a nested structure (member of the parent) into this node. */
    OpcUa_StatusCode decodeNestedStructure(UaBinaryDecoder &decoder,
                                           const UaStructureDefinition &memberDefinition,
                                           ProcessReason reason,
                                           UpdateSink &pending);
    /** @brief Decode a structure that has no element in the tree, discarding the data. */
    static OpcUa_StatusCode skipStructure(UaBinaryDecoder &decoder, const UaStructureDefinition &def);

    /** @brief Collect the update for a child element, taking over the value. */
    static void deliver(const std::shared_ptr<DataElementUaSdk> &pelem,
                        UaVariant &value,
                        ProcessReason reason,
                        UpdateSink &pending);
    /** @brief Collect the update for a child element whose member is absent (needs the cache lock). */
    void deliverMissing(const std::shared_ptr<DataElementUaSdk> &pelem,
                        int index,
                        ProcessReason reason,
                        UpdateSink &pending);
    /** @brief Deliver the collected updates (without holding the cache lock). */
    static void deliverPending(UpdateSink &pending);

    /** @brief Fallback dissection of an already decoded structure (non-binary encodings). */
    void dissectStructure(const UaGenericStructureValue &genericStruct, ProcessReason reason, UpdateSink &pending);

    /**
     * @brief Create the outgoing data from the current value and the changes of the child elements.
     *
     * @param current  current value of this node (for nested structures provided by the parent)
     * @param memberDefinition  definition of a nested structure (from the parent's definition),
     *                          nullptr to use the definition of the value's encoding type
     */
    const UaVariant &buildOutgoingData(const UaVariant &current, const UaStructureDefinition *memberDefinition);

    /** @brief Clear the cached definition and everything derived from it (needs the cache lock). */
    void clearCache();
    /**
     * @brief Use the structure definition for a value's encoding type (needs the cache lock).
     *
     * Looks up the definition when there is none cached or the value's encoding type differs
     * from the cached one (values of abstract types may change their concrete type),
     * clearing the caches derived from the previous definition.
     *
     * @return false if no definition was found (error logged)
     */
    bool useDefinition(const UaExtensionObject &extensionObject);
    /** @brief Use the definition of a nested structure member (provided by the parent, needs the cache lock). */
    void useMemberDefinition(const UaStructureDefinition &memberDefinition);

    void createMap();
    /** @brief Find the structure member to take the data timestamp from (needs the definition). */
    void resolveTimeSource(const std::string &timefrom);
    void createMap(const UaLocalizedText&);
    void createMap(const UaQualifiedName&);

    epicsTime epicsTimeFromUaVariant(const UaVariant &data) const;

    std::vector<std::weak_ptr<DataElementUaSdk>> elements;
    std::unordered_map<int, std::weak_ptr<DataElementUaSdk>> elementMap;
    UaStructureDefinition definition; /**< cache of structure definition */
    UaNodeId definitionEncodingId; /**< encoding type the definition was looked up for (null: from the parent) */
    std::vector<UaStructureField> fields;                         /**< cache of the definition's members */
    std::vector<bool> nestedStructure;                             /**< member is a (scalar, non-union) structure */
    std::vector<OpcUa_BuiltInType> simpleType; /**< type of a member that is read directly (or OpcUaType_Null) */
    std::vector<std::weak_ptr<DataElementUaSdk>> memberElements; /**< child element per member (if any) */
    std::vector<std::string> argumentNames;  /**< names of method arguments (if argument list) */
    std::vector<UaNodeId> argumentTypes;     /**< data types of method arguments (if argument list) */
    int timesrc;
    bool timesrcResolved = false;
    bool mapped;
    size_t pendingSizeHint = 0; /**< number of updates collected last time (avoids growing the list) */
    /**
     * Protects the map and the caches above, which are used by the client thread (incoming data),
     * the record threads (outgoing data) and the session thread (state changes).
     * Lock order: parent node before child node; never held while delivering updates to the leaves.
     */
    mutable epicsMutex cacheLock;
};

}

#endif // DEVOPCUA_DATAELEMENTUASDKNODE_H
