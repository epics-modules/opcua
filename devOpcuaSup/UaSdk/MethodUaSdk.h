/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#ifndef DEVOPCUA_METHODUASDK_H
#define DEVOPCUA_METHODUASDK_H

#include <string>
#include <vector>

#include <uaclientsdk.h>
#include <uaargument.h>

#include "ItemUaSdk.h"

namespace DevOpcua {

using namespace UaClientSdk;

/**
 * @brief The MethodUaSdk implementation of an OPC UA method item.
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
class MethodUaSdk : public ItemUaSdk
{
public:
    /**
     * @brief Constructor for MethodUaSdk.
     *
     * @param info  method configuration as parsed from EPICS database
     */
    MethodUaSdk(const linkInfo &info);
    ~MethodUaSdk() override;

    /**
     * @brief Rebuild the node ids of method and object (after namespace map changes).
     */
    void rebuildNodeId();

    /**
     * @brief Get the node id of the object (that the method is called on).
     */
    const UaNodeId &getObjectId() const { return objectId; }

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
     *
     * @param session  low level session
     * @return status (good if the method can be called)
     */
    UaStatus initialize(UaSession *session);

    /**
     * @brief Get the input arguments for a call and clear the dirty state.
     *
     * @param[out] arguments  input arguments
     */
    void copyAndClearInputArguments(UaVariantArray &arguments);

    /**
     * @brief Push the result of a method call to the output arguments and the record.
     *
     * @param result  service result
     * @param callResult  results of the method call
     */
    void setCallResult(const UaStatus &result, const CallOut &callResult);

    /**
     * @brief Push a failed method call (service error) to the output arguments and the record.
     *
     * @param status  status code of the failure
     */
    void setCallFailure(const UaStatusCode &status);

private:
    UaStatus discoverObject(UaSession *session);
    UaStatus readArgumentDefinitions(UaSession *session);
    void setupArguments(UaSession *session,
                        const UaVariant &definitions,
                        std::vector<std::string> &names,
                        std::vector<UaNodeId> &dataTypes,
                        std::vector<std::string> &typeNames,
                        UaVariant &templ);
    void showArguments(const char *kind,
                       const std::vector<std::string> &names,
                       const std::vector<std::string> &typeNames) const;

    UaNodeId objectId;                     /**< node id of the object to call the method on */
    DataTree outputTree;                   /**< data element tree of the output arguments */
    std::vector<std::string> inputNames;   /**< input argument names */
    std::vector<UaNodeId> inputDataTypes;  /**< input argument data types */
    std::vector<std::string> inputTypes;   /**< input argument types (for show) */
    std::vector<std::string> outputNames;  /**< output argument names */
    std::vector<UaNodeId> outputDataTypes; /**< output argument data types */
    std::vector<std::string> outputTypes;  /**< output argument types (for show) */
    UaVariant inputDefaults;               /**< default input arguments (if no input records exist) */
};

} // namespace DevOpcua

#endif // DEVOPCUA_METHODUASDK_H
