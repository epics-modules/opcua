/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#ifndef DEVOPCUA_METHODOPEN62541_H
#define DEVOPCUA_METHODOPEN62541_H

#include "ItemOpen62541.h"

#include <open62541/client.h>

#include <string>
#include <vector>

namespace DevOpcua {

/**
 * @brief The MethodOpen62541 implementation of an OPC UA method item.
 *
 * A method item is an item that represents an OPC UA method (opcuaMethod record).
 * It keeps two data element trees:
 * - the inherited data tree holds the input arguments,
 *   records with output links (setting the arguments) are added there,
 * - the output tree holds the output arguments,
 *   records with input links (receiving the results) are added there.
 *
 * The root nodes of both trees hold an argument list (array of variants),
 * the top level element names are the argument names.
 *
 * After (re)connecting, the session calls initialize(), which discovers
 * the object node (if not configured), reads the InputArguments and
 * OutputArguments properties of the method and sets up the argument lists.
 */
class MethodOpen62541 : public ItemOpen62541
{
public:
    /**
     * @brief Constructor for MethodOpen62541.
     *
     * @param info  method configuration as parsed from EPICS database
     */
    MethodOpen62541(const linkInfo &info);
    ~MethodOpen62541() override;

    /**
     * @brief Rebuild the node ids of method and object (after namespace map changes).
     */
    void rebuildNodeId();

    /**
     * @brief Get the node id of the object (that the method is called on).
     */
    const UA_NodeId &getObjectId() const { return objectId; }

    virtual void requestCall() override;

    // Reading and writing does not apply to methods
    virtual void requestRead() override {}
    virtual void requestWrite() override {}

    virtual void show(int level) const override;

    virtual bool isMonitored() const override { return false; }

    virtual void setState(const ConnectionStatus state) override;

    virtual void setIncomingEvent(ProcessReason reason) override;

    virtual DataTree &elementTree(const RecordConnector *pconnector) override;

    /**
     * @brief Set up the method after the session has been (re)connected.
     *
     * Discovers the object node (if not configured), reads the definitions
     * of the method arguments and sets up the argument lists.
     * Must be called with the session's client lock held.
     *
     * @param client  open62541 client
     * @return status (good if the method can be called)
     */
    UA_StatusCode initialize(UA_Client *client);

    /**
     * @brief Get the input arguments for a call and clear the dirty state.
     *
     * @param[out] arguments  array of input arguments (caller takes ownership)
     * @param[out] noOfArguments  number of input arguments
     * @param[out] types  custom types the arguments refer to (keep alive while they exist)
     */
    void copyAndClearInputArguments(UA_Variant *&arguments, size_t &noOfArguments,
                                    std::shared_ptr<const void> &types);

    /**
     * @brief Push the result of a method call to the output arguments and the record.
     *
     * Takes ownership of the output arguments in the result.
     *
     * @param result  result of the method call
     * @param serverTime  server time stamp of the response
     */
    void setCallResult(UA_CallMethodResult &result, const UA_DateTime serverTime);

    /**
     * @brief Push a failed method call (service error) to the output arguments and the record.
     *
     * @param status  status code of the failure
     */
    void setCallFailure(const UA_StatusCode status);

private:
    UA_StatusCode discoverObject(UA_Client *client);
    UA_StatusCode readArgumentDefinitions(UA_Client *client);
    void setupArguments(UA_Client *client,
                        const UA_Variant &definitions,
                        std::vector<std::string> &names,
                        std::vector<std::string> &typeNames,
                        UA_Variant &templ);
    void showArguments(const char *kind,
                       const std::vector<std::string> &names,
                       const std::vector<std::string> &typeNames) const;

    UA_NodeId objectId;                    /**< node id of the object to call the method on */
    DataTree outputTree;                   /**< data element tree of the output arguments */
    std::vector<std::string> inputNames;   /**< input argument names */
    std::vector<std::string> inputTypes;   /**< input argument types (for show) */
    std::vector<std::string> outputNames;  /**< output argument names */
    std::vector<std::string> outputTypes;  /**< output argument types (for show) */
    UA_Variant inputDefaults;              /**< default input arguments (if no input records exist) */
    std::shared_ptr<const void> inputDefaultsTypes; /**< custom types inputDefaults refers to */
    // Serializes setting incomingTypes and pushing data into the argument trees
    // (from the worker and the record threads). Lock order: before dataTreeWriteLock.
    epicsMutex argumentTypesLock;
};

} // namespace DevOpcua

#endif // DEVOPCUA_METHODOPEN62541_H
