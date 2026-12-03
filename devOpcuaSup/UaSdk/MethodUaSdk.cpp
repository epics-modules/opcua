/*************************************************************************\
* Copyright (c) 2026 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Ralph Lange <ralph.lange@gmx.de>
 */

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <uaargument.h>
#include <uaextensionobject.h>
#include <uagenericstructurevalue.h>
#include <uaenumdefinition.h>
#include <uastructuredefinition.h>

#include <errlog.h>
#include <epicsTime.h>
#include <epicsThread.h>
#include <epicsEvent.h>

#define epicsExportSharedSymbols
#include "MethodUaSdk.h"
#include "DataElementUaSdk.h"
#include "RecordConnector.h"
#include "SessionUaSdk.h"

namespace DevOpcua {

using namespace UaClientSdk;

/* Specific implementation of Item's factory method for methods */
Item *
Item::newMethod (const linkInfo &info)
{
    return new MethodUaSdk(info);
}

MethodUaSdk::MethodUaSdk (const linkInfo &info)
    : ItemUaSdk(info)
{
    session->addMethodUaSdk(this);
}

MethodUaSdk::~MethodUaSdk ()
{
    session->removeMethodUaSdk(this);
}

void
MethodUaSdk::rebuildNodeId ()
{
    ItemUaSdk::rebuildNodeId();
    objectId.clear();
    if (linkinfo.hasObjectId) {
        OpcUa_UInt16 ns = session->mapNamespaceIndex(linkinfo.objectNamespaceIndex);
        if (linkinfo.objectIdentifierIsNumeric)
            objectId = UaNodeId(linkinfo.objectIdentifierNumber, ns);
        else
            objectId = UaNodeId(linkinfo.objectIdentifierString.c_str(), ns);
    }
}

void
MethodUaSdk::requestCall ()
{
    session->requestCall(*this);
}

ItemUaSdk::DataTree &
MethodUaSdk::elementTree (const RecordConnector *pconnector)
{
    // Output records set input arguments, input records receive output arguments
    if (pconnector->plinkinfo->isOutput)
        return dataTree;
    else
        return outputTree;
}

void
MethodUaSdk::showArguments (const char *kind,
                            const std::vector<std::string> &names,
                            const std::vector<std::string> &typeNames) const
{
    std::cout << "  " << kind << " arguments (" << names.size() << "):";
    for (size_t i = 0; i < names.size(); i++)
        std::cout << " " << names[i] << "(" << typeNames[i] << ")";
    std::cout << std::endl;
}

void
MethodUaSdk::show (int level) const
{
    std::cout << "method"
              << " ns=";
    if (nodeid && (nodeid->namespaceIndex() != linkinfo.namespaceIndex))
        std::cout << nodeid->namespaceIndex() << "(" << linkinfo.namespaceIndex << ")";
    else
        std::cout << linkinfo.namespaceIndex;
    if (linkinfo.identifierIsNumeric)
        std::cout << ";i=" << linkinfo.identifierNumber;
    else
        std::cout << ";s=" << linkinfo.identifierString;
    std::cout << " object=" << (objectId.isNull() ? "-" : objectId.toString().toUtf8())
              << (linkinfo.hasObjectId ? "(configured)" : "(discovered)")
              << " record=" << recConnector->getRecordName()
              << " state=" << connectionStatusString(recConnector->state())
              << " status=" << UaStatus(lastStatus).toString().toUtf8()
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
MethodUaSdk::setState (const ConnectionStatus state)
{
    ItemUaSdk::setState(state);
    if (auto pd = outputTree.root().lock())
        pd->setState(state);
}

void
MethodUaSdk::setIncomingEvent (ProcessReason reason)
{
    if (auto pd = outputTree.root().lock())
        pd->setIncomingEvent(reason);
    // Input argument records are only informed about connection loss
    // (processing them for other reasons may trigger the method call again)
    if (reason == ProcessReason::connectionLoss) {
        ItemUaSdk::setIncomingEvent(reason);
    } else {
        tsClient = epicsTime::getCurrent();
        setReason(reason);
        recConnector->requestRecordProcessing(reason);
    }
}

namespace {

UaStatus
browseReferences (UaSession *session,
                  const UaNodeId &node,
                  const OpcUa_BrowseDirection direction,
                  const OpcUa_UInt32 referenceType,
                  const OpcUa_UInt32 nodeClassMask,
                  UaReferenceDescriptions &references)
{
    ServiceSettings serviceSettings;
    BrowseContext browseContext;
    UaByteString continuationPoint;
    browseContext.browseDirection = direction;
    browseContext.referenceTypeId = referenceType;
    browseContext.includeSubtype = OpcUa_True;
    browseContext.nodeClassMask = nodeClassMask;
    browseContext.resultMask = OpcUa_BrowseResultMask_All;
    return session->browse(serviceSettings, node, browseContext, continuationPoint, references);
}

// Data type of a method argument, as needed to create a default value
struct ArgumentType
{
    OpcUa_BuiltInType builtInType = OpcUaType_Null;
    UaStructureDefinition structure;  // for structures
    std::string name;
};

// Find the built-in type (and structure definition) for a data type node id
// (walking up the type hierarchy for subtypes)
bool
findArgumentType (UaSession *session, const UaNodeId &dataTypeId, ArgumentType &type)
{
    UaNodeId current(dataTypeId);

    for (int depth = 0; depth < 20; depth++) {
        if (current.namespaceIndex() == 0 && current.identifierType() == OpcUa_IdentifierType_Numeric) {
            OpcUa_UInt32 id = current.identifierNumeric();
            if (id == OpcUaId_BaseDataType || id == OpcUaId_Structure)
                return false; // abstract: no concrete type
            if (id == OpcUaId_Enumeration) {
                type.builtInType = OpcUaType_Int32;
                return true;
            }
            if (id >= OpcUaType_Boolean && id <= OpcUaType_DiagnosticInfo) {
                type.builtInType = static_cast<OpcUa_BuiltInType>(id);
                type.name = variantTypeString(type.builtInType);
                return true;
            }
        }
        UaStructureDefinition structure = session->structureDefinition(current);
        if (!structure.isNull()) {
            type.builtInType = OpcUaType_ExtensionObject;
            type.structure = structure;
            type.name = structure.name().toUtf8();
            return true;
        }
        UaEnumDefinition enumeration = session->enumDefinition(current);
        if (!enumeration.isNull()) {
            type.builtInType = OpcUaType_Int32;
            type.name = enumeration.name().toUtf8();
            return true;
        }
        UaReferenceDescriptions references;
        UaStatus status = browseReferences(session, current, OpcUa_BrowseDirection_Inverse,
                                           OpcUaId_HasSubtype, OpcUa_NodeClass_DataType, references);
        if (status.isBad() || references.length() == 0)
            return false;
        current = UaNodeId(references[0].NodeId.NodeId);
    }
    return false;
}

// Default value of a method argument
UaVariant
defaultValue (const ArgumentType &type, const bool isArray)
{
    UaVariant value;
    if (type.builtInType == OpcUaType_ExtensionObject && !isArray) {
        UaGenericStructureValue structure(type.structure);
        UaExtensionObject extensionObject;
        structure.toExtensionObject(extensionObject);
        value.setExtensionObject(extensionObject, OpcUa_True);
    } else {
        OpcUa_Variant v;
        OpcUa_Variant_Initialize(&v);
        v.Datatype = static_cast<OpcUa_Byte>(type.builtInType);
        v.ArrayType = isArray ? OpcUa_VariantArrayType_Array : OpcUa_VariantArrayType_Scalar;
        value = v;
    }
    return value;
}

} // namespace

UaStatus
MethodUaSdk::discoverObject (UaSession *session)
{
    UaReferenceDescriptions references;
    UaStatus status = browseReferences(session, *nodeid, OpcUa_BrowseDirection_Inverse,
                                       OpcUaId_HasComponent,
                                       OpcUa_NodeClass_Object | OpcUa_NodeClass_ObjectType,
                                       references);
    if (status.isGood()) {
        const OpcUa_ReferenceDescription *found = nullptr;
        unsigned int noOfObjects = 0;
        for (OpcUa_UInt32 i = 0; i < references.length(); i++) {
            if (references[i].NodeClass == OpcUa_NodeClass_Object) {
                found = &references[i];
                noOfObjects++;
            }
        }
        if (!found && references.length() == 1)
            found = &references[0];
        if (noOfObjects > 1) {
            errlogPrintf("%s: method is a component of %u objects - "
                         "use the 'objs' or 'obji' link option to specify the object\n",
                         recConnector->getRecordName(), noOfObjects);
            status = OpcUa_BadNoMatch;
        } else if (!found) {
            errlogPrintf("%s: cannot find the object of the method - "
                         "use the 'objs' or 'obji' link option to specify the object\n",
                         recConnector->getRecordName());
            status = OpcUa_BadNotFound;
        } else {
            objectId = UaNodeId(found->NodeId.NodeId);
        }
    } else {
        errlogPrintf("%s: cannot browse the method node - %s\n",
                     recConnector->getRecordName(), status.toString().toUtf8());
    }
    return status;
}

void
MethodUaSdk::setupArguments (UaSession *session,
                             const UaVariant &definitions,
                             std::vector<std::string> &names,
                             std::vector<UaNodeId> &dataTypes,
                             std::vector<std::string> &typeNames,
                             UaVariant &templ)
{
    names.clear();
    dataTypes.clear();
    typeNames.clear();

    UaExtensionObjectArray extensionObjects;
    if (definitions.type() == OpcUaType_ExtensionObject) {
        if (definitions.isArray()) {
            definitions.toExtensionObjectArray(extensionObjects);
        } else {
            UaExtensionObject extensionObject;
            definitions.toExtensionObject(extensionObject);
            extensionObjects.create(1);
            extensionObject.copyTo(&extensionObjects[0]);
        }
    } else if (!definitions.isEmpty()) {
        errlogPrintf("%s: unexpected type %s of method argument definitions - ignored\n",
                     recConnector->getRecordName(), variantTypeString(definitions.type()));
    }

    UaVariantArray values;
    values.create(extensionObjects.length());
    for (OpcUa_UInt32 i = 0; i < extensionObjects.length(); i++) {
        UaArgument arg(extensionObjects[i]);
        names.push_back(arg.getName().toUtf8());
        dataTypes.push_back(arg.getDataType());
        // Value rank: -3 = scalar or 1-dim, -2 = any, -1 = scalar, 0 = one or more dims, n = n dims
        bool isArray = arg.getValueRank() >= 0;
        ArgumentType type;
        if (findArgumentType(session, arg.getDataType(), type)) {
            defaultValue(type, isArray).copyTo(&values[i]);
            typeNames.push_back(type.name + (isArray ? "[]" : ""));
        } else {
            errlogPrintf("%s: method argument %s has an abstract or unknown data type (%s)\n",
                         recConnector->getRecordName(), names.back().c_str(),
                         arg.getDataType().toString().toUtf8());
            typeNames.push_back("unknown");
        }
        if (debug() >= 3)
            std::cout << recConnector->getRecordName() << ": argument " << names.back()
                      << " type " << typeNames.back() << " (valueRank " << arg.getValueRank() << ")" << std::endl;
    }
    templ.setVariantArray(values);
}

UaStatus
MethodUaSdk::readArgumentDefinitions (UaSession *session)
{
    UaReferenceDescriptions references;
    UaStatus status = browseReferences(session, *nodeid, OpcUa_BrowseDirection_Forward,
                                       OpcUaId_HasProperty, OpcUa_NodeClass_Variable, references);
    if (status.isBad()) {
        errlogPrintf("%s: cannot browse the method node - %s\n",
                     recConnector->getRecordName(), status.toString().toUtf8());
        return status;
    }

    UaVariant definitions[2];
    const char *propertyNames[2] = { "InputArguments", "OutputArguments" };
    for (int j = 0; j < 2; j++) {
        for (OpcUa_UInt32 i = 0; i < references.length(); i++) {
            const OpcUa_QualifiedName &bn = references[i].BrowseName;
            if (bn.NamespaceIndex == 0 && UaString(&bn.Name) == UaString(propertyNames[j])) {
                ServiceSettings serviceSettings;
                UaReadValueIds nodesToRead;
                UaDataValues values;
                UaDiagnosticInfos diagnosticInfos;
                nodesToRead.create(1);
                UaNodeId(references[i].NodeId.NodeId).copyTo(&nodesToRead[0].NodeId);
                nodesToRead[0].AttributeId = OpcUa_Attributes_Value;
                UaStatus s = session->read(serviceSettings, 0, OpcUa_TimestampsToReturn_Neither,
                                           nodesToRead, values, diagnosticInfos);
                if (s.isGood() && values.length() == 1)
                    s = values[0].StatusCode;
                if (s.isBad()) {
                    errlogPrintf("%s: cannot read method property %s - %s\n",
                                 recConnector->getRecordName(), propertyNames[j], s.toString().toUtf8());
                    status = s;
                } else {
                    definitions[j] = values[0].Value;
                }
                break;
            }
        }
    }

    if (status.isGood()) {
        UaVariant inputTemplate, outputTemplate;
        setupArguments(session, definitions[0], inputNames, inputDataTypes, inputTypes, inputTemplate);
        setupArguments(session, definitions[1], outputNames, outputDataTypes, outputTypes, outputTemplate);

        Guard G(dataTreeWriteLock);
        inputDefaults = inputTemplate;

        // Set the argument lists using ProcessReason::none, so that the records are not processed
        if (auto pd = dataTree.root().lock()) {
            pd->setArguments(inputNames, inputDataTypes);
            pd->setIncomingData(inputTemplate, ProcessReason::none);
        }
        if (auto pd = outputTree.root().lock()) {
            pd->setArguments(outputNames, outputDataTypes);
            pd->setIncomingData(outputTemplate, ProcessReason::none);
        }
        dataTreeDirty = false;
    }
    return status;
}

UaStatus
MethodUaSdk::initialize (UaSession *session)
{
    UaStatus status;

    // State initialRead allows the data elements to pick up enum definitions
    setState(ConnectionStatus::initialRead);

    if (!linkinfo.hasObjectId)
        status = discoverObject(session);
    if (status.isGood())
        status = readArgumentDefinitions(session);

    setLastStatus(status.statusCode());
    if (status.isGood()) {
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
MethodUaSdk::copyAndClearInputArguments (UaVariantArray &arguments)
{
    Guard G(dataTreeWriteLock);
    UaVariant args(inputDefaults);
    if (auto pd = dataTree.root().lock()) {
        args = pd->getOutgoingData();
        pd->clearOutgoingData();
        // The values are kept for the next call
        pd->setIncomingData(args, ProcessReason::none);
    }
    if (args.type() == OpcUaType_Variant && args.isArray())
        args.toVariantArray(arguments);
    else
        arguments.clear();
    dataTreeDirty = false;

    if (debug() >= 5)
        std::cout << recConnector->getRecordName() << ": calling with " << arguments.length()
                  << " arguments " << args.toString().toUtf8() << std::endl;
}

void
MethodUaSdk::setCallResult (const UaStatus &result, const CallOut &callResult)
{
    if (result.isBad()) {
        setCallFailure(result.statusCode());
        return;
    }

    tsClient = epicsTime::getCurrent();
    tsServer = tsClient;
    tsSource = tsClient;
    tsData = tsClient;
    setLastStatus(callResult.callResult.statusCode());

    if (debug() >= 2) {
        std::cout << recConnector->getRecordName() << ": call returned "
                  << callResult.callResult.toString().toUtf8()
                  << " with " << callResult.outputArguments.length() << " output arguments" << std::endl;
        for (OpcUa_UInt32 i = 0; i < callResult.inputArgumentResults.length(); i++)
            if (OpcUa_IsNotGood(callResult.inputArgumentResults[i]))
                std::cout << "  input argument " << (i < inputNames.size() ? inputNames[i] : std::to_string(i))
                          << ": " << UaStatus(callResult.inputArgumentResults[i]).toString().toUtf8()
                          << std::endl;
    }

    if (callResult.callResult.isBad()) {
        setReason(ProcessReason::writeFailure);
        if (auto pd = outputTree.root().lock())
            pd->setIncomingEvent(ProcessReason::readFailure);
        recConnector->requestRecordProcessing(ProcessReason::writeFailure);
    } else {
        setReason(ProcessReason::writeComplete);
        if (auto pd = outputTree.root().lock()) {
            UaVariant outputs;
            outputs.setVariantArray(callResult.outputArguments);
            pd->setIncomingData(outputs, ProcessReason::readComplete);
        }
        recConnector->requestRecordProcessing(ProcessReason::writeComplete);
    }
}

void
MethodUaSdk::setCallFailure (const UaStatusCode &status)
{
    tsClient = epicsTime::getCurrent();
    tsServer = tsClient;
    tsSource = tsClient;
    tsData = tsClient;
    setLastStatus(status.code());
    setReason(ProcessReason::writeFailure);
    if (auto pd = outputTree.root().lock())
        pd->setIncomingEvent(ProcessReason::readFailure);
    recConnector->requestRecordProcessing(ProcessReason::writeFailure);
}

} // namespace DevOpcua
