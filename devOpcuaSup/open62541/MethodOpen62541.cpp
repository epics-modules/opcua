/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#define epicsExportSharedSymbols
#include "MethodOpen62541.h"
#include "RecordConnector.h"
#include "SessionOpen62541.h"
#include "DataElementOpen62541.h"

#include <errlog.h>
#include <epicsTime.h>

#include <open62541/client.h>
#include <open62541/client_highlevel.h>

#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace DevOpcua {

/* Specific implementation of Item's factory method for methods */
Item *
Item::newMethod(const linkInfo &info)
{
    return new MethodOpen62541(info);
}

MethodOpen62541::MethodOpen62541 (const linkInfo &info)
    : ItemOpen62541(info)
{
    UA_NodeId_init(&objectId);
    UA_Variant_init(&inputDefaults);
    session->addMethodOpen62541(this);
}

MethodOpen62541::~MethodOpen62541 ()
{
    session->removeMethodOpen62541(this);
    UA_NodeId_clear(&objectId);
    UA_Variant_clear(&inputDefaults);
}

void
MethodOpen62541::rebuildNodeId ()
{
    ItemOpen62541::rebuildNodeId();
    UA_NodeId_clear(&objectId);
    if (linkinfo.hasObjectId) {
        UA_UInt16 ns = session->mapNamespaceIndex(linkinfo.objectNamespaceIndex);
        if (linkinfo.objectIdentifierIsNumeric)
            objectId = UA_NODEID_NUMERIC(ns, linkinfo.objectIdentifierNumber);
        else
            objectId = UA_NODEID_STRING_ALLOC(ns, linkinfo.objectIdentifierString.c_str());
    }
}

void
MethodOpen62541::requestCall ()
{
    session->requestCall(*this);
}

ItemOpen62541::DataTree &
MethodOpen62541::elementTree (const RecordConnector *pconnector)
{
    // Output records set input arguments, input records receive output arguments
    if (pconnector->plinkinfo->isOutput)
        return dataTree;
    else
        return outputTree;
}

void
MethodOpen62541::showArguments (const char *kind,
                                const std::vector<std::string> &names,
                                const std::vector<std::string> &typeNames) const
{
    std::cout << "  " << kind << " arguments (" << names.size() << "):";
    for (size_t i = 0; i < names.size(); i++)
        std::cout << " " << names[i] << "(" << typeNames[i] << ")";
    std::cout << std::endl;
}

void
MethodOpen62541::show (int level) const
{
    std::cout << "method"
              << " ns=";
    if (nodeId.namespaceIndex != linkinfo.namespaceIndex)
        std::cout << nodeId.namespaceIndex << "(" << linkinfo.namespaceIndex << ")";
    else
        std::cout << linkinfo.namespaceIndex;
    if (linkinfo.identifierIsNumeric)
        std::cout << ";i=" << linkinfo.identifierNumber;
    else
        std::cout << ";s=" << linkinfo.identifierString;
    std::cout << " object=";
    if (UA_NodeId_isNull(&objectId))
        std::cout << "-";
    else
        std::cout << objectId;
    std::cout << (linkinfo.hasObjectId ? "(configured)" : "(discovered)")
              << " record=" << recConnector->getRecordName()
              << " state=" << connectionStatusString(recConnector->state())
              << " status=" << UA_StatusCode_name(lastStatus)
              << " dataDirty=" << (dataTreeDirty ? "y" : "n")
              << " context=" << session->getName()
              << " timestamp=" << linkOptionTimestampString(linkinfo.timestamp)
              << " inputs=" << inputNames.size()
              << " outputs=" << outputNames.size()
              << " dataNodes=" << dataTreeNoOfNodes
              << " dataLeafs=" << dataTreeNoOfLeafs
              << std::endl;

    if (level >= 1) {
        showArguments("input", inputNames, inputTypes);
        if (auto re = dataTree.root().lock())
            re->show(level, 2);
        showArguments("output", outputNames, outputTypes);
        if (auto re = outputTree.root().lock())
            re->show(level, 2);
        std::cout.flush();
    }
}

void
MethodOpen62541::setState (const ConnectionStatus state)
{
    ItemOpen62541::setState(state);
    if (auto pd = outputTree.root().lock())
        pd->setState(state);
}

void
MethodOpen62541::setIncomingEvent (ProcessReason reason)
{
    if (auto pd = outputTree.root().lock())
        pd->setIncomingEvent(reason);
    // Input argument records are only informed about connection loss
    // (processing them for other reasons may trigger the method call again)
    if (reason == ProcessReason::connectionLoss) {
        ItemOpen62541::setIncomingEvent(reason);
    } else {
        tsClient = epicsTime::getCurrent();
        setReason(reason);
        recConnector->requestRecordProcessing(reason);
    }
}

namespace {

// Get a reference to the first node found by browsing from a node
UA_StatusCode
browseReferences (UA_Client *client,
                  const UA_NodeId &node,
                  const UA_BrowseDirection direction,
                  const UA_UInt32 referenceType,
                  const UA_UInt32 nodeClassMask,
                  UA_BrowseResponse &response)
{
    UA_BrowseRequest request;
    UA_BrowseRequest_init(&request);
    request.requestedMaxReferencesPerNode = 0;
    request.nodesToBrowse = UA_BrowseDescription_new();
    request.nodesToBrowseSize = 1;
    UA_NodeId_copy(&node, &request.nodesToBrowse[0].nodeId);
    request.nodesToBrowse[0].browseDirection = direction;
    request.nodesToBrowse[0].referenceTypeId = UA_NODEID_NUMERIC(0, referenceType);
    request.nodesToBrowse[0].includeSubtypes = true;
    request.nodesToBrowse[0].nodeClassMask = nodeClassMask;
    request.nodesToBrowse[0].resultMask = UA_BROWSERESULTMASK_ALL;
    response = UA_Client_Service_browse(client, request);
    UA_BrowseRequest_clear(&request);

    UA_StatusCode status = response.responseHeader.serviceResult;
    if (status == UA_STATUSCODE_GOOD) {
        if (response.resultsSize != 1)
            status = UA_STATUSCODE_BADUNEXPECTEDERROR;
        else
            status = response.results[0].statusCode;
    }
    return status;
}

// Find the open62541 data type for a data type node id
// (walking up the type hierarchy for subtypes that open62541 does not know)
const UA_DataType *
findArgumentType (UA_Client *client, const UA_NodeId &dataTypeId)
{
    const UA_NodeId baseDataType = UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATATYPE);
    const UA_NodeId enumeration = UA_NODEID_NUMERIC(0, UA_NS0ID_ENUMERATION);
    const UA_DataType *type = nullptr;
    UA_NodeId current;
    UA_NodeId_copy(&dataTypeId, &current);

    for (int depth = 0; depth < 20; depth++) {
        if (UA_NodeId_equal(&current, &baseDataType))
            break; // abstract: no concrete type
        if (UA_NodeId_equal(&current, &enumeration)) {
            type = &UA_TYPES[UA_TYPES_INT32];
            break;
        }
        type = UA_Client_findDataType(client, &current);
        if (type)
            break;
        UA_BrowseResponse response;
        UA_StatusCode status = browseReferences(client, current, UA_BROWSEDIRECTION_INVERSE,
                                                UA_NS0ID_HASSUBTYPE, UA_NODECLASS_DATATYPE, response);
        bool found = (status == UA_STATUSCODE_GOOD && response.results[0].referencesSize > 0);
        if (found) {
            UA_NodeId_clear(&current);
            UA_NodeId_copy(&response.results[0].references[0].nodeId.nodeId, &current);
        }
        UA_BrowseResponse_clear(&response);
        if (!found)
            break;
    }
    UA_NodeId_clear(&current);
    return type;
}

std::string
toString (const UA_String &s)
{
    return std::string(reinterpret_cast<const char *>(s.data), s.length);
}

// Get the argument definitions from the value of an InputArguments/OutputArguments property
// (an array of Argument structures, possibly wrapped in ExtensionObjects)
UA_StatusCode
getArguments (const UA_Variant &definitions, std::vector<UA_Argument> &args)
{
    const UA_DataType *argumentType = &UA_TYPES[UA_TYPES_ARGUMENT];
    size_t n = UA_Variant_isScalar(&definitions) ? 1 : definitions.arrayLength;
    if (definitions.type == argumentType) {
        const UA_Argument *data = static_cast<const UA_Argument *>(definitions.data);
        for (size_t i = 0; i < n; i++) {
            args.emplace_back();
            UA_Argument_copy(&data[i], &args.back());
        }
    } else if (definitions.type == &UA_TYPES[UA_TYPES_EXTENSIONOBJECT]) {
        const UA_ExtensionObject *data = static_cast<const UA_ExtensionObject *>(definitions.data);
        for (size_t i = 0; i < n; i++) {
            args.emplace_back();
            UA_Argument_init(&args.back());
            const UA_ExtensionObject &eo = data[i];
            if (eo.encoding >= UA_EXTENSIONOBJECT_DECODED && eo.content.decoded.type == argumentType) {
                UA_Argument_copy(static_cast<const UA_Argument *>(eo.content.decoded.data), &args.back());
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR >= 103
            } else if (eo.encoding == UA_EXTENSIONOBJECT_ENCODED_BYTESTRING
                       && UA_NodeId_equal(&eo.content.encoded.typeId, &argumentType->binaryEncodingId)) {
                UA_StatusCode status = UA_decodeBinary(&eo.content.encoded.body, &args.back(),
                                                       argumentType, nullptr);
                if (UA_STATUS_IS_BAD(status))
                    return status;
#endif
            } else {
                return UA_STATUSCODE_BADDATATYPEIDUNKNOWN;
            }
        }
    } else if (!UA_Variant_isEmpty(&definitions)) {
        return UA_STATUSCODE_BADTYPEMISMATCH;
    }
    return UA_STATUSCODE_GOOD;
}

} // namespace

UA_StatusCode
MethodOpen62541::discoverObject (UA_Client *client)
{
    UA_BrowseResponse response;
    UA_StatusCode status = browseReferences(client, nodeId, UA_BROWSEDIRECTION_INVERSE,
                                            UA_NS0ID_HASCOMPONENT,
                                            UA_NODECLASS_OBJECT | UA_NODECLASS_OBJECTTYPE,
                                            response);
    if (status == UA_STATUSCODE_GOOD) {
        const UA_BrowseResult &result = response.results[0];
        const UA_ReferenceDescription *found = nullptr;
        unsigned int noOfObjects = 0;
        for (size_t i = 0; i < result.referencesSize; i++) {
            if (result.references[i].nodeClass == UA_NODECLASS_OBJECT) {
                found = &result.references[i];
                noOfObjects++;
            }
        }
        if (!found && result.referencesSize == 1)
            found = &result.references[0];
        if (noOfObjects > 1) {
            errlogPrintf("%s: method is a component of %u objects - "
                         "use the 'objs' or 'obji' link option to specify the object\n",
                         recConnector->getRecordName(), noOfObjects);
            status = UA_STATUSCODE_BADNOMATCH;
        } else if (!found) {
            errlogPrintf("%s: cannot find the object of the method - "
                         "use the 'objs' or 'obji' link option to specify the object\n",
                         recConnector->getRecordName());
            status = UA_STATUSCODE_BADNOTFOUND;
        } else {
            UA_NodeId_clear(&objectId);
            UA_NodeId_copy(&found->nodeId.nodeId, &objectId);
        }
    } else {
        errlogPrintf("%s: cannot browse the method node - %s\n",
                     recConnector->getRecordName(), UA_StatusCode_name(status));
    }
    UA_BrowseResponse_clear(&response);
    return status;
}

void
MethodOpen62541::setupArguments (UA_Client *client,
                                 const UA_Variant &definitions,
                                 std::vector<std::string> &names,
                                 std::vector<std::string> &typeNames,
                                 UA_Variant &templ)
{
    names.clear();
    typeNames.clear();
    UA_Variant_clear(&templ);

    std::vector<UA_Argument> args;
    UA_StatusCode status = getArguments(definitions, args);
    if (UA_STATUS_IS_BAD(status)) {
        errlogPrintf("%s: cannot use method argument definitions (type %s) - %s\n",
                     recConnector->getRecordName(), variantTypeString(definitions),
                     UA_StatusCode_name(status));
        for (auto &arg : args)
            UA_Argument_clear(&arg);
        args.clear();
    }
    size_t noOfArgs = args.size();

    UA_Variant *values = static_cast<UA_Variant *>(UA_Array_new(noOfArgs, &UA_TYPES[UA_TYPES_VARIANT]));
    for (size_t i = 0; i < noOfArgs; i++) {
        const UA_Argument &arg = args[i];
        names.push_back(toString(arg.name));
        const UA_DataType *type = findArgumentType(client, arg.dataType);
        // Value rank: -3 = scalar or 1-dim, -2 = any, -1 = scalar, 0 = one or more dims, n = n dims
        bool isArray = arg.valueRank >= 0;
        if (type) {
            if (isArray)
                UA_Variant_setArray(&values[i], UA_EMPTY_ARRAY_SENTINEL, 0, type);
            else
                UA_Variant_setScalar(&values[i], UA_new(type), type);
            typeNames.push_back(std::string(variantTypeString(type)) + (isArray ? "[]" : ""));
        } else {
            std::ostringstream os;
            os << arg.dataType;
            errlogPrintf("%s: method argument %s has an abstract or unknown data type (%s)\n",
                         recConnector->getRecordName(), names.back().c_str(), os.str().c_str());
            typeNames.push_back("unknown");
        }
        if (debug() >= 3)
            std::cout << recConnector->getRecordName() << ": argument " << names.back()
                      << " type " << typeNames.back() << " (valueRank " << arg.valueRank << ")" << std::endl;
    }
    UA_Variant_setArray(&templ, values, noOfArgs, &UA_TYPES[UA_TYPES_VARIANT]);
    for (auto &arg : args)
        UA_Argument_clear(&arg);
}

UA_StatusCode
MethodOpen62541::readArgumentDefinitions (UA_Client *client)
{
    UA_BrowseResponse response;
    UA_StatusCode status = browseReferences(client, nodeId, UA_BROWSEDIRECTION_FORWARD,
                                            UA_NS0ID_HASPROPERTY, UA_NODECLASS_VARIABLE, response);
    if (status != UA_STATUSCODE_GOOD) {
        errlogPrintf("%s: cannot browse the method node - %s\n",
                     recConnector->getRecordName(), UA_StatusCode_name(status));
        UA_BrowseResponse_clear(&response);
        return status;
    }

    UA_Variant definitions[2];
    const char *propertyNames[2] = { "InputArguments", "OutputArguments" };
    for (int j = 0; j < 2; j++) {
        UA_Variant_init(&definitions[j]);
        const UA_BrowseResult &result = response.results[0];
        for (size_t i = 0; i < result.referencesSize; i++) {
            const UA_QualifiedName &bn = result.references[i].browseName;
            if (bn.namespaceIndex == 0 && toString(bn.name) == propertyNames[j]) {
                UA_StatusCode s = UA_Client_readValueAttribute(client,
                                                               result.references[i].nodeId.nodeId,
                                                               &definitions[j]);
                if (UA_STATUS_IS_BAD(s)) {
                    errlogPrintf("%s: cannot read method property %s - %s\n",
                                 recConnector->getRecordName(), propertyNames[j], UA_StatusCode_name(s));
                    status = s;
                }
                break;
            }
        }
    }
    UA_BrowseResponse_clear(&response);

    if (status == UA_STATUSCODE_GOOD) {
        UA_Variant inputTemplate, outputTemplate;
        UA_Variant_init(&inputTemplate);
        UA_Variant_init(&outputTemplate);
        setupArguments(client, definitions[0], inputNames, inputTypes, inputTemplate);
        setupArguments(client, definitions[1], outputNames, outputTypes, outputTemplate);

        Guard T(argumentTypesLock);
        Guard G(dataTreeWriteLock);
        // The templates refer to the session's current custom types:
        // the data elements and the defaults keep them alive
        incomingTypes = session->getCustomTypes();
        UA_Variant_clear(&inputDefaults);
        UA_Variant_copy(&inputTemplate, &inputDefaults);
        inputDefaultsTypes = incomingTypes;

        // Set the argument lists (ownership is passed to the root nodes)
        // using ProcessReason::none, so that the records are not processed
        if (auto pd = dataTree.root().lock()) {
            pd->setArgumentNames(inputNames);
            pd->setIncomingData(inputTemplate, ProcessReason::none);
        } else {
            UA_Variant_clear(&inputTemplate);
        }
        if (auto pd = outputTree.root().lock()) {
            pd->setArgumentNames(outputNames);
            pd->setIncomingData(outputTemplate, ProcessReason::none);
        } else {
            UA_Variant_clear(&outputTemplate);
        }
        dataTreeDirty = false;
    }
    UA_Variant_clear(&definitions[0]);
    UA_Variant_clear(&definitions[1]);
    return status;
}

UA_StatusCode
MethodOpen62541::initialize (UA_Client *client)
{
    UA_StatusCode status = UA_STATUSCODE_GOOD;

    // State initialRead allows the data elements to pick up enum definitions
    setState(ConnectionStatus::initialRead);

    if (!linkinfo.hasObjectId)
        status = discoverObject(client);
    if (status == UA_STATUSCODE_GOOD)
        status = readArgumentDefinitions(client);

    setLastStatus(status);
    if (status == UA_STATUSCODE_GOOD) {
        setState(ConnectionStatus::up);
        if (debug())
            std::cout << recConnector->getRecordName() << ": method has "
                      << inputNames.size() << " input and " << outputNames.size()
                      << " output arguments" << std::endl;
    } else {
        setState(ConnectionStatus::down);
    }
    return status;
}

void
MethodOpen62541::copyAndClearInputArguments (UA_Variant *&arguments, size_t &noOfArguments,
                                             std::shared_ptr<const void> &types)
{
    Guard T(argumentTypesLock);
    Guard G(dataTreeWriteLock);
    arguments = nullptr;
    noOfArguments = 0;

    const UA_Variant *args = &inputDefaults;
    types = inputDefaultsTypes;
    auto pd = dataTree.root().lock();
    if (pd) {
        args = &pd->getOutgoingData();
        types = pd->getOutgoingTypes();
    }

    if (isArgumentList(*args)) {
        if (UA_Array_copy(args->data, args->arrayLength,
                          reinterpret_cast<void **>(&arguments), &UA_TYPES[UA_TYPES_VARIANT])
                == UA_STATUSCODE_GOOD)
            noOfArguments = args->arrayLength;
        if (pd) {
            // The values are kept for the next call (ownership is passed to the root node)
            UA_Variant keep;
            UA_Variant_copy(args, &keep);
            pd->clearOutgoingData();
            incomingTypes = types;
            pd->setIncomingData(keep, ProcessReason::none);
        }
    } else if (pd) {
        pd->clearOutgoingData();
    }
    dataTreeDirty = false;

    if (debug() >= 5) {
        std::cout << recConnector->getRecordName() << ": calling with " << noOfArguments << " arguments";
        for (size_t i = 0; i < noOfArguments; i++)
            std::cout << " " << arguments[i];
        std::cout << std::endl;
    }
}

void
MethodOpen62541::setCallResult (UA_CallMethodResult &result, const UA_DateTime serverTime)
{
    tsClient = epicsTime::getCurrent();
    tsServer = serverTime ? uaToEpicsTime(serverTime, 0) : tsClient;
    tsSource = tsServer;
    tsData = tsServer;
    setLastStatus(result.statusCode);

    if (debug() >= 2) {
        std::cout << recConnector->getRecordName() << ": call returned "
                  << UA_StatusCode_name(result.statusCode)
                  << " with " << result.outputArgumentsSize << " output arguments" << std::endl;
        for (size_t i = 0; i < result.inputArgumentResultsSize; i++)
            if (result.inputArgumentResults[i] != UA_STATUSCODE_GOOD)
                std::cout << "  input argument " << (i < inputNames.size() ? inputNames[i] : std::to_string(i))
                          << ": " << UA_StatusCode_name(result.inputArgumentResults[i]) << std::endl;
    }

    if (UA_STATUS_IS_BAD(result.statusCode)) {
        setReason(ProcessReason::writeFailure);
        if (auto pd = outputTree.root().lock())
            pd->setIncomingEvent(ProcessReason::readFailure);
        recConnector->requestRecordProcessing(ProcessReason::writeFailure);
    } else {
        setReason(ProcessReason::writeComplete);
        if (auto pd = outputTree.root().lock()) {
            // Ownership of the output arguments is passed to the root node
            UA_Variant outputs;
            UA_Variant_init(&outputs);
            outputs.type = &UA_TYPES[UA_TYPES_VARIANT];
            outputs.arrayLength = result.outputArgumentsSize;
            outputs.data = result.outputArgumentsSize ? result.outputArguments : UA_EMPTY_ARRAY_SENTINEL;
            if (!result.outputArgumentsSize)
                UA_Array_delete(result.outputArguments, 0, &UA_TYPES[UA_TYPES_VARIANT]);
            result.outputArguments = nullptr;
            result.outputArgumentsSize = 0;
            // The outputs were decoded with the session's current custom types:
            // the data elements and queued updates keep them alive
            Guard T(argumentTypesLock);
            incomingTypes = session->getCustomTypes();
            pd->setIncomingData(outputs, ProcessReason::readComplete);
        }
        recConnector->requestRecordProcessing(ProcessReason::writeComplete);
    }
}

void
MethodOpen62541::setCallFailure (const UA_StatusCode status)
{
    tsClient = epicsTime::getCurrent();
    tsServer = tsClient;
    tsSource = tsClient;
    tsData = tsClient;
    setLastStatus(status);
    setReason(ProcessReason::writeFailure);
    if (auto pd = outputTree.root().lock())
        pd->setIncomingEvent(ProcessReason::readFailure);
    recConnector->requestRecordProcessing(ProcessReason::writeFailure);
}

} // namespace DevOpcua
