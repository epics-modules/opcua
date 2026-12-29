/*************************************************************************\
* Copyright (c) 2018-2023 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Dirk Zimoch <dirk.zimoch@psi.ch>
 *
 *  based on the UaSdk implementation by Ralph Lange <ralph.lange@gmx.de>
 *  and the custom type prototype by Carsten Winkler <carsten.winkler@helmholtz-berlin.de>
 */

#define epicsExportSharedSymbols
#include "SessionOpen62541.h"
#include "MethodOpen62541.h"
#include "SubscriptionOpen62541.h"
#include "DataElementOpen62541.h"
#include "linkParser.h"

#ifdef HAS_XMLPARSER
#include <libxml/parser.h>
#include <libxml/tree.h>
// Without XML parser, we cannot read the custom type dictionary
#else
#define readCustomTypeDictionaries()
#define clearCustomTypeDictionaries()
#endif

#include <epicsExit.h>
#include <epicsThread.h>
#include <epicsAtomic.h>
#include <osdSock.h>
#include <initHooks.h>
#include <errlog.h>

#include <open62541/client.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_highlevel_async.h>
#include <open62541/client_config_default.h>
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR < 105
#include <open62541/plugin/pki_default.h>
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR >= 104
#include <open62541/plugin/pki.h>
#endif
#else
#include <open62541/plugin/certificategroup_default.h>
#endif
#include <open62541/plugin/log_stdout.h>

#include <iostream>
#include <iomanip>
#include <string>
#include <map>
#include <algorithm>
#include <functional>
#include <utility>
#include <cstdio>
#include <cctype>
#include <sstream>
#include <fstream>
#include <iterator>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#endif

/* loadFile helper from open62541 examples */

/* loadFile parses the certificate file.
 *
 * @param  path               specifies the file name given in argv[]
 * @return Returns the file content after parsing */
static UA_INLINE UA_ByteString
loadFile(const char *const path) {
    UA_ByteString fileContents = UA_STRING_NULL;

    /* Open the file */
    FILE *fp = fopen(path, "rb");
    if(!fp) {
        errno = 0; /* We read errno also from the tcp layer... */
        return fileContents;
    }

    /* Get the file length, allocate the data and read.
     * The buffer is allocated by the library (not with UA_malloc, which may
     * expand to this module's malloc), as it is freed by the library
     * (e.g. through UA_ByteString_clear or as part of an identity token). */
    fseek(fp, 0, SEEK_END);
    long length = ftell(fp);
    if(length > 0 &&
       UA_ByteString_allocBuffer(&fileContents, (size_t)length) == UA_STATUSCODE_GOOD) {
        fseek(fp, 0, SEEK_SET);
        size_t read = fread(fileContents.data, sizeof(UA_Byte), fileContents.length, fp);
        if(read != fileContents.length)
            UA_ByteString_clear(&fileContents);
    }
    fclose(fp);

    return fileContents;
}
/* end of included loadFile helper code */

#ifdef HAS_SECURITY
typedef std::vector<std::vector<UA_Byte>> FileContents;

/* Load all files with one of the given extensions (case insensitive) from a folder.
 * The file contents are appended to 'files'.
 * (The buffers are owned by this module: open62541 only gets views of them,
 * nothing is freed across the library boundary.) */
static void
loadFolder(const std::string &folder,
           const std::vector<std::string> &extensions,
           FileContents &files)
{
    if (folder.empty())
        return;

    std::vector<std::string> names;
#ifdef _WIN32
    WIN32_FIND_DATAA data;
    HANDLE h = FindFirstFileA((folder + "\\*").c_str(), &data);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                names.emplace_back(data.cFileName);
        } while (FindNextFileA(h, &data));
        FindClose(h);
    }
    const char sep = '\\';
#else
    DIR *dir = opendir(folder.c_str());
    if (dir) {
        while (struct dirent *entry = readdir(dir))
            names.emplace_back(entry->d_name);
        closedir(dir);
    }
    const char sep = '/';
#endif

    for (auto &name : names) {
        size_t dot = name.find_last_of('.');
        if (dot == std::string::npos)
            continue;
        std::string ext = name.substr(dot + 1);
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (std::find(extensions.begin(), extensions.end(), ext) == extensions.end())
            continue;
        std::string path = folder;
        if (path.back() != '/' && path.back() != sep)
            path += sep;
        path += name;
        std::ifstream file(path, std::ios::binary);
        std::vector<UA_Byte> content((std::istreambuf_iterator<char>(file)),
                                     std::istreambuf_iterator<char>());
        if (!content.empty())
            files.push_back(std::move(content));
    }
}

/* Non-owning UA_ByteString views of file contents */
static std::vector<UA_ByteString>
byteStringViews(FileContents &files)
{
    std::vector<UA_ByteString> views;
    for (auto &file : files) {
        UA_ByteString view;
        view.length = file.size();
        view.data = file.data();
        views.push_back(view);
    }
    return views;
}
#endif // #ifdef HAS_SECURITY

namespace DevOpcua {

// print some UA types

std::ostream&
operator << (std::ostream& os, const UA_NodeId& ua_nodeId)
{
    UA_String s = UA_STRING_NULL;
    UA_NodeId_print(&ua_nodeId, &s);
    os << s;
    UA_String_clear(&s);
    return os;
}

void
printValue (const void *data, const UA_DataType *type, UA_String *output)
{
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR < 104
    if (type->typeKind == UA_DATATYPEKIND_DATETIME) {
        // UA_print shows the offset of the time zone, but does not correct the time
        UA_DateTime dt = *static_cast<const UA_DateTime *>(data) + UA_DateTime_localTimeUtcOffset();
        UA_print(&dt, type, output);
        return;
    }
    UA_print(data, type, output);
#else
    // Since v1.4, UA_print uses a JSON format: times are in UTC, and single
    // values that are not numbers are quoted (with quotes inside escaped)
    if (UA_STATUS_IS_BAD(UA_print(data, type, output)))
        return;
    char *s = reinterpret_cast<char *>(output->data);
    if (output->length < 2 || s[0] != '"' || s[output->length - 1] != '"')
        return;
    size_t n = 0;
    for (size_t i = 1; i < output->length - 1; i++) {
        if (s[i] == '\\' && i + 1 < output->length - 1 && (s[i + 1] == '"' || s[i + 1] == '\\'))
            i++;
        s[n++] = s[i];
    }
    output->length = n;
#endif
}

std::ostream&
operator << (std::ostream& os, const UA_Variant &ua_variant)
{
    if (ua_variant.data == nullptr) return os << "NO_DATA";
    if (ua_variant.type == nullptr) return os << "NO_TYPE";
    UA_String s = UA_STRING_NULL;
    if (UA_Variant_isScalar(&ua_variant)) {
        printValue(ua_variant.data, ua_variant.type, &s);
        os << s << " (";
        switch (ua_variant.type->typeKind) {
            case UA_DATATYPEKIND_ENUM:
            case UA_DATATYPEKIND_UNION:
            case UA_DATATYPEKIND_STRUCTURE:
            case UA_DATATYPEKIND_OPTSTRUCT:
                os << typeKindName(ua_variant.type->typeKind) << ' ';
                break;
        }
        os << ua_variant.type->typeName << ')';
    } else {
        os << s << '{';
        char* data = static_cast<char*>(ua_variant.data);
        for (size_t i = 0; i < ua_variant.arrayLength; i++) {
            printValue(data, ua_variant.type, &s);
            data += ua_variant.type->memSize;
            if (i) os << ", ";
            os << s;
            UA_String_clear(&s);
        }
        os << s << "} (";
        switch (ua_variant.type->typeKind) {
            case UA_DATATYPEKIND_ENUM:
            case UA_DATATYPEKIND_UNION:
            case UA_DATATYPEKIND_STRUCTURE:
            case UA_DATATYPEKIND_OPTSTRUCT:
                os << typeKindName(ua_variant.type->typeKind) << ' ';
                break;
        }
        os << ua_variant.type->typeName
           << '[' << ua_variant.arrayLength << "])";
    }
    UA_String_clear(&s);
    return os;
}

inline static std::ostream&
operator << (std::ostream& os, UA_SecureChannelState channelState)
{
    switch (channelState) {
#if UA_OPEN62541_VER_MAJOR*100+UA_OPEN62541_VER_MINOR < 104
        case UA_SECURECHANNELSTATE_FRESH:               return os << "Fresh";
#else
        case UA_SECURECHANNELSTATE_REVERSE_LISTENING:   return os << "ReverseListening";
        case UA_SECURECHANNELSTATE_CONNECTING:          return os << "Connecting";
        case UA_SECURECHANNELSTATE_CONNECTED:           return os << "Connected";
        case UA_SECURECHANNELSTATE_REVERSE_CONNECTED:   return os << "ReverseConnected";
        case UA_SECURECHANNELSTATE_RHE_SENT:            return os << "RheSent";
#endif
        case UA_SECURECHANNELSTATE_HEL_SENT:            return os << "HelSent";
        case UA_SECURECHANNELSTATE_HEL_RECEIVED:        return os << "HelReceived";
        case UA_SECURECHANNELSTATE_ACK_SENT:            return os << "AckSent";
        case UA_SECURECHANNELSTATE_ACK_RECEIVED:        return os << "AckReceived";
        case UA_SECURECHANNELSTATE_OPN_SENT:            return os << "OPNSent";
        case UA_SECURECHANNELSTATE_OPEN:                return os << "Open";
        case UA_SECURECHANNELSTATE_CLOSING:             return os << "Closing";
        case UA_SECURECHANNELSTATE_CLOSED:              return os << "Closed";
        default: return os << "<unknown " << static_cast<unsigned int>(channelState) << ">";
    }
}

inline std::ostream&
operator << (std::ostream& os, UA_SessionState sessionState)
{
    switch (sessionState) {
        case UA_SESSIONSTATE_CLOSED:             return os << "Closed";
        case UA_SESSIONSTATE_CREATE_REQUESTED:   return os << "CreateRequested";
        case UA_SESSIONSTATE_CREATED:            return os << "Created";
        case UA_SESSIONSTATE_ACTIVATE_REQUESTED: return os << "ActivateRequested";
        case UA_SESSIONSTATE_ACTIVATED:          return os << "Activated";
        case UA_SESSIONSTATE_CLOSING:            return os << "Closing";
        default: return os << "<unknown " << static_cast<unsigned int>(sessionState) << ">";
    }
}

inline std::ostream&
operator << (std::ostream& os, UA_MessageSecurityMode securityMode)
{
    switch (securityMode) {
        case UA_MESSAGESECURITYMODE_INVALID:         return os << "Invalid";
        case UA_MESSAGESECURITYMODE_NONE:            return os << "None";
        case UA_MESSAGESECURITYMODE_SIGN:            return os << "Sign";
        case UA_MESSAGESECURITYMODE_SIGNANDENCRYPT:  return os << "SignAndEncrypt";
        default: return os << "<unknown " << static_cast<unsigned int>(securityMode) << ">";
    }
}

inline std::ostream&
operator << (std::ostream& os, RequestedSecurityMode mode)
{
    switch (mode) {
        case RequestedSecurityMode::Best:            return os << "best";
        case RequestedSecurityMode::None:            return os << "None";
        case RequestedSecurityMode::Sign:            return os << "Sign";
        case RequestedSecurityMode::SignAndEncrypt:  return os << "SignAndEncrypt";
        default: return os << "<unknown " << static_cast<unsigned int>(mode) << ">";
    }
}

inline UA_MessageSecurityMode
OpcUaSecurityMode(const RequestedSecurityMode mode)
{
    switch (mode) {
        case RequestedSecurityMode::Best:            return UA_MESSAGESECURITYMODE_INVALID;
        case RequestedSecurityMode::None:            return UA_MESSAGESECURITYMODE_NONE;
        case RequestedSecurityMode::Sign:            return UA_MESSAGESECURITYMODE_SIGN;
        case RequestedSecurityMode::SignAndEncrypt:  return UA_MESSAGESECURITYMODE_SIGNANDENCRYPT;
        default:                                     return UA_MESSAGESECURITYMODE_INVALID;
    }
}

inline bool
operator == (const std::string& str, const UA_String& ua_string)
{
    return str.compare(0, str.size(), reinterpret_cast<const char*>(ua_string.data), ua_string.length) == 0;
}

inline bool
operator != (const std::string& str, const UA_String& ua_string)
{
    return !(str == ua_string);
}

inline std::string
to_string (const UA_String& ua_string)
{
    return std::string(reinterpret_cast<const char*>(ua_string.data), ua_string.length);
}

const char* typeKindName(int typeKind)
{
    static const char* typeKindNames[] = {
        "None",
        "Boolean",
        "SByte",
        "Byte",
        "Int16",
        "UInt16",
        "Int32",
        "UInt32",
        "Int64",
        "UInt64",
        "Float",
        "Double",
        "String",
        "DateTime",
        "Guid",
        "ByteString",
        "XmlElement",
        "NodeId",
        "ExpandedNodeId",
        "StatusCode",
        "QualifiedName",
        "LocalizedText",
        "ExtensionObject",
        "DataValue",
        "Variant",
        "DiagnosticInfo",
        "Decimal",
        "Enum",
        "Structure",
        "OptStruct",
        "Union",
        "BitfieldCluster",
        "???"
    };
    if (typeKind < -1 || typeKind > 31) typeKind = 31;
    return typeKindNames[typeKind+1];
}


static epicsThreadOnceId session_open62541_ihooks_once = EPICS_THREAD_ONCE_INIT;
static epicsThreadOnceId session_open62541_atexit_once = EPICS_THREAD_ONCE_INIT;

Registry<SessionOpen62541> SessionOpen62541::sessions;

// Cargo structure and batcher for write requests
struct WriteRequest {
    ItemOpen62541 *item;
    UA_WriteValue wvalue;
    std::shared_ptr<const void> types;  // custom types the data refers to
};

// Cargo structure and batcher for read requests
struct ReadRequest {
    ItemOpen62541 *item;
    bool initialRead = false;  // part of the initial read after (re)connect
};

// Cargo structure and batcher for method call requests
struct CallRequest {
    MethodOpen62541 *method = nullptr;
    UA_Variant *inputArguments = nullptr;
    size_t noOfInputArguments = 0;
    std::shared_ptr<const void> types;  // custom types the arguments refer to
    ~CallRequest() { UA_Array_delete(inputArguments, noOfInputArguments, &UA_TYPES[UA_TYPES_VARIANT]); }
};

static
void session_open62541_ihooks_register (void*)
{
    initHookRegister(SessionOpen62541::initHook);
}

static
void session_open62541_atexit_register (void *)
{
    epicsAtExit(SessionOpen62541::atExit, nullptr);
}

inline const char *
SessionOpen62541::connectResultString (const ConnectResult result)
{
    switch (result) {
    case ConnectResult::fatal:               return "fatal";
    case ConnectResult::ok:                  return "ok";
    case ConnectResult::cantConnect:         return "cantConnect";
    case ConnectResult::noMatchingEndpoint:  return "noMatchingEndpoint";
    }
    return "";
}

SessionOpen62541::SessionOpen62541 (const std::string &name,
                                    const std::string &serverUrl)
    : Session(name)
    , serverURL(serverUrl)
    , registeredItemsNo(0)
    , reqSecurityMode(RequestedSecurityMode::Best)
    , reqSecurityPolicyUri("http://opcfoundation.org/UA/SecurityPolicy#None")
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
    , client(nullptr)
    , channelState(UA_SECURECHANNELSTATE_CLOSED)
    , sessionState(UA_SESSIONSTATE_CLOSED)
    , connectStatus(UA_STATUSCODE_BADINVALIDSTATE)
    , needsInit(false)
    , MaxNodesPerRead(0)
    , MaxNodesPerWrite(0)
    , MaxNodesPerMethodCall(0)
    , workerThread(nullptr)
    , initialReadsPending(0)
    , monitoredItemsPending(false)
{
    sessions.insert({name, this});
    epicsThreadOnce(&session_open62541_ihooks_once, &session_open62541_ihooks_register, nullptr);
    securityUserName = "Anonymous";
}

const std::string &
SessionOpen62541::getName () const
{
    return name;
}

UA_UInt32
SessionOpen62541::getTransactionId ()
{
    return static_cast<UA_UInt32>(epics::atomic::increment(transactionId));
}

void
SessionOpen62541::setOption (const std::string &name, const std::string &value)
{
    bool updateReadBatcher = false;
    bool updateWriteBatcher = false;

    if (debug || name == "debug")
        std::cerr << "Session " << this->name
                  << ": setting option " << name
                  << " to " << value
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
            errlogPrintf("invalid security-mode (valid: best None Sign SignAndEncrypt)\n");
        }
    } else if (name == "sec-policy") {
        bool found = false;
        for (const auto &p : securitySupportedPolicies) {
            if (value == p.second) {
                found = true;
                reqSecurityPolicyUri = p.first;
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
        Guard G(clientlock);
        UA_ClientConfig *config = UA_Client_getConfig(client);
        if (config) {
            // Starting from v1.4, the UA_LogLevel enum has changed numerical values
            UA_LogLevel loglevel = static_cast<UA_LogLevel>(std::max(
                UA_LOGLEVEL_TRACE,
                static_cast<UA_LogLevel>(UA_LOGLEVEL_FATAL - (UA_LOGLEVEL_DEBUG - UA_LOGLEVEL_TRACE) * debug)));
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR < 104
            if (config->logger.clear)
                config->logger.clear(config->logger.context);
            config->logger = UA_Log_Stdout_withLevel(loglevel);
#else
            if (config->logging)
                *(config->logging) = UA_Log_Stdout_withLevel(loglevel);
#endif
        }
    } else if (name == "batch-nodes") {
        errlogPrintf("DEPRECATED: option 'batch-nodes'; use 'nodes-max' instead\n");
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        readNodesMax = ul;
        writeNodesMax = ul;
        updateReadBatcher = true;
        updateWriteBatcher = true;
    } else if (name == "nodes-max") {
        unsigned long ul = std::strtoul(value.c_str(), nullptr, 0);
        readNodesMax = ul;
        writeNodesMax = ul;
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
    if (MaxNodesPerRead > 0 && readNodesMax > 0) {
        max = std::min<unsigned int>(MaxNodesPerRead, readNodesMax);
    } else {
        max = MaxNodesPerRead + readNodesMax;
    }
    if (updateReadBatcher) reader.setParams(readItemsMax(max), readTimeoutMin, readTimeoutMax);

    if (MaxNodesPerWrite > 0 && writeNodesMax > 0) {
        max = std::min<unsigned int>(MaxNodesPerWrite, writeNodesMax);
    } else {
        max = MaxNodesPerWrite + writeNodesMax;
    }
    if (updateWriteBatcher) writer.setParams(max, writeTimeoutMin, writeTimeoutMax);
}

void
SessionOpen62541::showOption (const std::string &name) const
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

    std::ostringstream secMode;
    secMode << reqSecurityMode;

    show("debug", std::to_string(debug));
    show("autoconnect", autoConnect ? "y" : "n");
    show("nodes-max", readNodesMax == writeNodesMax
                          ? std::to_string(readNodesMax)
                          : "(read-nodes-max and write-nodes-max differ)");
    show("read-nodes-max", std::to_string(readNodesMax));
    show("read-timeout-min", std::to_string(readTimeoutMin));
    show("read-timeout-max", std::to_string(readTimeoutMax));
    show("write-nodes-max", std::to_string(writeNodesMax));
    show("write-timeout-min", std::to_string(writeTimeoutMin));
    show("write-timeout-max", std::to_string(writeTimeoutMax));
    show("sec-mode", secMode.str());
    show("sec-policy", Session::securityPolicyString(reqSecurityPolicyUri));
    show("sec-id", securityIdentityFile);

    if (!all && !found)
        errlogPrintf("unknown option '%s'\n", name.c_str());
}

long
SessionOpen62541::connect (bool manual)
{
    if (shuttingDown || !connectAllowed(manual))
        return -1;

    if (isConnected()) {
        if (debug || manual)
            std::cerr << "Session " << name
                    << " already connected ("
                    << sessionState << ')'
                    << std::endl;
        return 0;
    }

    // Do a proper disconnection before attempting to reconnect
    // (without holding clientlock: this waits for the worker thread, which needs it)
    if (client) {
        disconnect();
    } else if (workerThread) {
        // The worker thread disconnected after an error and exits by itself
        workerThread->exitWait();
        delete workerThread;
        workerThread = nullptr;
    }

    // The client is not thread safe: all accesses must hold clientlock.
    // This includes the state callback (connectionStatusChanged()) that
    // UA_Client_connect() calls on this thread, which flags the session
    // for setup by the worker thread (see initializeSession()).
    Guard G(clientlock);

    // A disconnect (e.g. opcuaDisconnect) needs clientlock, i.e. it waits for
    // a running connection attempt to finish. Check again (holding the lock)
    // for a disconnect in between: that suspended automatic connects.
    if (shuttingDown || (!manual && autoConnectSuspended))
        return -1;

    setupClientSecurityInfo(securityInfo, &name, debug);

    if (!client) {
        client = UA_Client_new();
        if (!client) {
            std::cerr << "Session " << name
                    << ": cannot create new client (out of memory?)"
                    << std::endl;
            return -1;
        }
    }
    // client is guaranteed to be non-NULL at this point, same for config
    UA_ClientConfig *config = UA_Client_getConfig(client);

    // Starting from v1.4, the UA_LogLevel enum has changed numerical values
    UA_LogLevel loglevel = static_cast<UA_LogLevel>(
        std::max(UA_LOGLEVEL_TRACE,
                 static_cast<UA_LogLevel>(UA_LOGLEVEL_FATAL - (UA_LOGLEVEL_DEBUG - UA_LOGLEVEL_TRACE) * debug)));
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR < 104
    if (config->logger.clear)
        config->logger.clear(config->logger.context);
    config->logger = UA_Log_Stdout_withLevel(loglevel);
#else
    if (config->logging)
        *(config->logging) = UA_Log_Stdout_withLevel(loglevel);
#endif

#ifdef HAS_SECURITY
    // We need the client certificate before UA_ClientConfig_setDefaultEncryption
    UA_ClientConfig_setDefaultEncryption(config,
        securityInfo.clientCertificate, securityInfo.privateKey,
        NULL, 0, NULL, 0);

    if (securityCertificateTrustListDir.length() ||
        securityIssuersCertificatesDir.length()) {
        if (debug) {
            std::cout << "Session " << name
                      << ": (connect) setting up PKI provider"
                      << std::endl;
        }
        // The files are (re-)read on every connection attempt.
        // UA_CertificateVerification_CertFolders() is not used, as it supports
        // only one revocation list folder (and only on Linux).
        FileContents trusted, issuers, crls, issuerCrls;
        const std::vector<std::string> certExt = {"der", "pem"};
        const std::vector<std::string> crlExt = {"crl", "der", "pem"};
        loadFolder(securityCertificateTrustListDir, certExt, trusted);
        loadFolder(securityIssuersCertificatesDir, certExt, issuers);
        loadFolder(securityCertificateRevocationListDir, crlExt, crls);
        if (securityIssuersRevocationListDir != securityCertificateRevocationListDir)
            loadFolder(securityIssuersRevocationListDir, crlExt, issuerCrls);
        if (debug) {
            std::cout << "Session " << name
                      << ": (connect) PKI has " << trusted.size() << " trusted certificates, "
                      << issuers.size() << " issuer certificates, "
                      << crls.size() + issuerCrls.size() << " revocation lists"
                      << std::endl;
        }

        // The library copies (parses) the certificates and CRLs
        std::vector<UA_ByteString> trustedViews = byteStringViews(trusted);
        std::vector<UA_ByteString> issuersViews = byteStringViews(issuers);
        std::vector<UA_ByteString> crlsViews = byteStringViews(crls);
        std::vector<UA_ByteString> issuerCrlsViews = byteStringViews(issuerCrls);
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR >= 105
        // v1.5 replaced the PKI provider with certificate groups:
        // pass the files as a trust list to the memory based store.
        UA_TrustListDataType trustList;
        UA_TrustListDataType_init(&trustList);
        trustList.specifiedLists = UA_TRUSTLISTMASKS_ALL;
        trustList.trustedCertificates = trustedViews.data();
        trustList.trustedCertificatesSize = trustedViews.size();
        trustList.trustedCrls = crlsViews.data();
        trustList.trustedCrlsSize = crlsViews.size();
        trustList.issuerCertificates = issuersViews.data();
        trustList.issuerCertificatesSize = issuersViews.size();
        trustList.issuerCrls = issuerCrlsViews.data();
        trustList.issuerCrlsSize = issuerCrlsViews.size();
        UA_NodeId groupId = UA_NS0ID(SERVERCONFIGURATION_CERTIFICATEGROUPS_DEFAULTAPPLICATIONGROUP);
        UA_StatusCode status = UA_CertificateGroup_Memorystore(&config->certificateVerification,
                                                               &groupId, &trustList,
                                                               config->logging, nullptr);
#else
        // UA_CertificateVerification_Trustlist() takes a single revocation list
        crlsViews.insert(crlsViews.end(), issuerCrlsViews.begin(), issuerCrlsViews.end());
        if (config->certificateVerification.clear)
            config->certificateVerification.clear(&config->certificateVerification);
        UA_StatusCode status = UA_CertificateVerification_Trustlist(
            &config->certificateVerification,
            trustedViews.data(), trustedViews.size(),
            issuersViews.data(), issuersViews.size(),
            crlsViews.data(), crlsViews.size());
#endif
        if (UA_STATUS_IS_BAD(status))
            errlogPrintf("OPC UA session %s: setting up PKI context failed with status %s\n",
                         name.c_str(), UA_StatusCode_name(status));
    }
#else // #ifdef HAS_SECURITY
    UA_ClientConfig_setDefault(config);
#endif

    config->clientDescription.applicationType = UA_APPLICATIONTYPE_CLIENT;
    config->clientDescription.applicationName = UA_LOCALIZEDTEXT_ALLOC("en-US", "EPICS IOC");
    config->clientDescription.productUri = UA_STRING_ALLOC("urn:EPICS:IOC");
    config->clientDescription.applicationUri = UA_STRING_ALLOC(applicationUri.c_str());

    config->outStandingPublishRequests = 5; // TODO: configure this as an option
    config->clientContext = this;

    ConnectResult secResult = setupSecurity();
    if (secResult) {
        if (manual || debug)
            errlogPrintf("OPC UA session %s: security discovery and setup failed with status %s\n",
                         name.c_str(),
                         connectResultString(secResult));
        reportInitialConnectFailure(serverURL.c_str(),
                                    secResult == ConnectResult::cantConnect
                                        ? UA_StatusCode_name(connectStatus)
                                        : connectResultString(secResult));
        if (retryConnect())
            autoConnector.start();
        return -1;
    }

    /* connect inactivity callbacks */
    config->inactivityCallback = [] (UA_Client *client)
        {
            static_cast<SessionOpen62541*>(UA_Client_getContext(client))->
                connectionInactive();
        };

    /* connect status change callback */
    config->stateCallback = [] (UA_Client *client,
            UA_SecureChannelState channelState,
            UA_SessionState sessionState,
            UA_StatusCode connectStatus)
        {
            static_cast<SessionOpen62541*>(UA_Client_getContext(client))->
                connectionStatusChanged(channelState, sessionState, connectStatus);
        };

    config->securityMode = securityInfo.securityMode;
    UA_String_copy(&securityInfo.securityPolicyUri, &config->securityPolicyUri);
    UA_copy(&securityInfo.userIdentityToken, &config->userIdentityToken, &UA_TYPES[UA_TYPES_EXTENSIONOBJECT]);
#if defined(HAS_SECURITY) && UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR >= 104 \
    && (defined(UA_ENABLE_ENCRYPTION_OPENSSL) || defined(UA_ENABLE_ENCRYPTION_MBEDTLS))
    // A certificate identity token has to be signed with the user's private key
    if (securityInfo.userIdentityToken.content.decoded.type == &UA_TYPES[UA_TYPES_X509IDENTITYTOKEN]
        && securityInfo.identityPrivateKey.length) {
        const UA_X509IdentityToken *token = static_cast<const UA_X509IdentityToken *>(
            securityInfo.userIdentityToken.content.decoded.data);
        UA_StatusCode status = UA_ClientConfig_setAuthenticationCert(config, token->certificateData,
                                                                     securityInfo.identityPrivateKey);
        if (UA_STATUS_IS_BAD(status))
            errlogPrintf("OPC UA session %s: setting up certificate authentication failed with status %s\n",
                         name.c_str(), UA_StatusCode_name(status));
    }
#endif

    connectStatus = UA_Client_connect(client, serverURL.c_str());

    if (!UA_STATUS_IS_BAD(connectStatus)) {
        if (debug)
            std::cerr << "Session " << name
                      << ": connect service succeeded"
                      << std::endl;
    } else {
        if (manual || debug)
            errlogPrintf("OPC UA session %s: connect service failed with status %s\n",
                         name.c_str(),
                         UA_StatusCode_name(connectStatus));
        reportInitialConnectFailure(serverURL.c_str(), UA_StatusCode_name(connectStatus));
        UA_Client_delete(client);
        client = nullptr;
        if (retryConnect())
            autoConnector.start();
        return -1;
    }
    // asynchronous: Remaining actions are done in connectionStatusChanged()
    // Use low prio because the thread needs to loop a lot, see run().
    workerThread = new epicsThread(*this, ("OPCrun-" + name).c_str(),
                 epicsThreadGetStackSize(epicsThreadStackSmall),
                 epicsThreadPriorityLow);
    workerThread->start();
    return 0;
}

long
SessionOpen62541::disconnect ()
{
    {
        Guard G(clientlock);
        if (client) {
            // Delete the subscriptions while the session is still alive.
            // Closing the session implicitly deletes them on the server, but
            // leaves the publish requests that are queued there orphaned -
            // the server logs an error for each of them.
            if (isConnected())
                deleteAllSubscriptions();
            UA_Client_disconnect(client);
            // Clear the custom types only after the last data was received:
            // deleting the subscriptions and closing the session still
            // process incoming data, which needs the types for decoding
            // and replaces cached data that refers to them.
            clearCustomTypeDictionaries();
            UA_Client_delete(client); // This also deletes all open62541 subscriptions
            client = nullptr;
        }
        sessionState = UA_SESSIONSTATE_CLOSED;
        channelState = UA_SECURECHANNELSTATE_CLOSED;
        markConnectionLoss();
    }

    // Worker thread terminates when client was destroyed
    if (workerThread) {
        if (epicsThreadGetIdSelf() != workerThread->getId()) {
            workerThread->exitWait();
            delete workerThread;
            workerThread = nullptr;
        } else {
            // Called from worker thread itself: it will exit by itself
        }
    }

    return 0;
}

bool
SessionOpen62541::isConnected () const
{
    return client && sessionState == UA_SESSIONSTATE_ACTIVATED;
}

void
SessionOpen62541::requestRead (ItemOpen62541 &item)
{
    if (isShuttingDown())
        return;

    auto cargo = std::make_shared<ReadRequest>();
    cargo->item = &item;
    reader.pushRequest(cargo, item.recConnector->getRecordPriority());
}

// Low level reader function called by the RequestQueueBatcher
void
SessionOpen62541::processRequests (std::vector<std::shared_ptr<ReadRequest>> &batch)
{
    unsigned int initialReads = 0;
    for (auto &c : batch)
        if (c->initialRead)
            initialReads++;

    if (!isConnected() || isShuttingDown()) {
        if (initialReads) {
            Guard G(clientlock);
            initialReadsDone(initialReads);
        }
        return;
    }

    UA_StatusCode status;
    std::unique_ptr<std::vector<ItemOpen62541 *>> itemsToRead(new std::vector<ItemOpen62541 *>);
    UA_UInt32 id = getTransactionId();
    UA_ReadRequest request;
    const bool readTypes = readNodesPerItem > 1;

    UA_ReadRequest_init(&request);
    request.maxAge = 0;
    request.timestampsToReturn = UA_TIMESTAMPSTORETURN_BOTH;
    request.nodesToRead = static_cast<UA_ReadValueId*>(
        UA_Array_new(batch.size() * (readTypes ? 2 : 1), &UA_TYPES[UA_TYPES_READVALUEID]));

    UA_UInt32 i = 0;
    for (auto c : batch) {
        if (readTypes) {
            UA_NodeId_copy(&c->item->getNodeId(), &request.nodesToRead[i].nodeId);
            request.nodesToRead[i].attributeId = UA_ATTRIBUTEID_DATATYPE;
            i++;
        }
        UA_NodeId_copy(&c->item->getNodeId(), &request.nodesToRead[i].nodeId);
        request.nodesToRead[i].attributeId = UA_ATTRIBUTEID_VALUE;
        itemsToRead->push_back(c->item);
        i++;
    }
    request.nodesToReadSize = i;

    {
        Guard G(clientlock);
        if (isConnected()) { // may have disconnected while we waited
            status=UA_Client_sendAsyncReadRequest(client, &request,
                [] (UA_Client *client,
                    void *userdata,
                    UA_UInt32
                    requestId,
                    UA_ReadResponse *response)
                {
                    static_cast<SessionOpen62541*>(userdata)->readComplete(requestId, response);
                },
                this, &id);
            if (UA_STATUS_IS_BAD(status)) {
                errlogPrintf(
                    "OPC UA session %s: (requestRead) beginRead service failed with status %s\n",
                    name.c_str(),
                    UA_StatusCode_name(status));
                // Create readFailure events for all items of the batch
                for (auto c : batch) {
                    c->item->setIncomingEvent(ProcessReason::readFailure);
                }
                initialReadsDone(initialReads);
            } else {
                if (debug >= 5)
                    std::cout << "Session " << name
                              << ": (requestRead) beginRead service ok"
                              << " (transaction id " << id
                              << "; retrieving " << itemsToRead->size()
                              << " nodes)"
                              << std::endl;
                outstandingOps.insert(
                    std::pair<UA_UInt32,
                        std::unique_ptr<std::vector<ItemOpen62541 *>>>(id, std::move(itemsToRead)));
                if (initialReads)
                    initialReadOps[id] = initialReads;
            }
        } else {
            initialReadsDone(initialReads);
        }
    }

    UA_ReadRequest_clear(&request);
}

void
SessionOpen62541::requestWrite (ItemOpen62541 &item)
{
    if (isShuttingDown())
        return;

    auto cargo = std::make_shared<WriteRequest>();
    cargo->item = &item;
    item.copyAndClearOutgoingData(cargo->wvalue, cargo->types);
    if (debug >= 5)
            std::cout << "Session " << name
                      << ": (requestWrite) pushing write request for item " << item
                      << " = " << cargo->wvalue.value.value
                      << std::endl;
    writer.pushRequest(cargo, item.recConnector->getRecordPriority());
}

// Low level writer function called by the RequestQueueBatcher
void
SessionOpen62541::processRequests (std::vector<std::shared_ptr<WriteRequest>> &batch)
{
    if (!isConnected() || isShuttingDown())
        return;

    UA_StatusCode status;
    std::unique_ptr<std::vector<ItemOpen62541 *>> itemsToWrite(new std::vector<ItemOpen62541 *>);
    UA_UInt32 id = getTransactionId();
    UA_WriteRequest request;

    UA_WriteRequest_init(&request);
    request.nodesToWriteSize = batch.size();
    request.nodesToWrite = static_cast<UA_WriteValue*>(UA_Array_new(batch.size(), &UA_TYPES[UA_TYPES_WRITEVALUE]));

    UA_UInt32 i = 0;
    for (auto c : batch) {
        UA_NodeId_copy(&c->item->getNodeId(), &request.nodesToWrite[i].nodeId);
        request.nodesToWrite[i].attributeId = UA_ATTRIBUTEID_VALUE;
        request.nodesToWrite[i].value.hasValue = true;
        request.nodesToWrite[i].value.value = c->wvalue.value.value;
        itemsToWrite->push_back(c->item);
        i++;
    }

    {
        Guard G(clientlock);
        if (isConnected()) { // may have disconnected while we waited
            status=UA_Client_sendAsyncWriteRequest(client, &request,
                [] (UA_Client *client,
                    void *userdata,
                    UA_UInt32 requestId,
                    UA_WriteResponse *response)
                {
                    static_cast<SessionOpen62541*>(userdata)->writeComplete(requestId, response);
                },
                this, &id);

            if (UA_STATUS_IS_BAD(status)) {
                errlogPrintf("OPC UA session %s: (requestWrite) beginWrite service failed with status %s\n",
                             name.c_str(), UA_StatusCode_name(status));
                // Create writeFailure events for all items of the batch
                for (auto c : batch) {
                    c->item->setIncomingEvent(ProcessReason::writeFailure);
                }
            } else {
                if (debug >= 5)
                    std::cout << "Session " << name
                              << ": (requestWrite) beginWrite service ok"
                              << " (transaction id " << id
                              << "; writing " << itemsToWrite->size()
                              << " nodes)"
                              << std::endl;
                outstandingOps.insert(std::pair<UA_UInt32,
                    std::unique_ptr<std::vector<ItemOpen62541 *>>>(id, std::move(itemsToWrite)));
            }
        }
    }

    UA_WriteRequest_clear(&request);
}

void
SessionOpen62541::requestCall (MethodOpen62541 &method)
{
    if (isShuttingDown())
        return;

    auto cargo = std::make_shared<CallRequest>();
    cargo->method = &method;
    method.copyAndClearInputArguments(cargo->inputArguments, cargo->noOfInputArguments, cargo->types);
    caller.pushRequest(cargo, method.recConnector->getRecordPriority());
}

// Low level method caller function called by the RequestQueueBatcher
void
SessionOpen62541::processRequests (std::vector<std::shared_ptr<CallRequest>> &batch)
{
    if (!isConnected() || isShuttingDown())
        return;

    UA_StatusCode status;
    std::unique_ptr<std::vector<ItemOpen62541 *>> methodsToCall(new std::vector<ItemOpen62541 *>);
    UA_UInt32 id = getTransactionId();
    UA_CallRequest request;

    UA_CallRequest_init(&request);
    request.methodsToCall = static_cast<UA_CallMethodRequest *>(
        UA_Array_new(batch.size(), &UA_TYPES[UA_TYPES_CALLMETHODREQUEST]));
    request.methodsToCallSize = batch.size();

    UA_UInt32 i = 0;
    for (auto c : batch) {
        UA_CallMethodRequest &m = request.methodsToCall[i];
        UA_NodeId_copy(&c->method->getObjectId(), &m.objectId);
        UA_NodeId_copy(&c->method->getNodeId(), &m.methodId);
        // move the arguments into the request
        m.inputArguments = c->inputArguments;
        m.inputArgumentsSize = c->noOfInputArguments;
        c->inputArguments = nullptr;
        c->noOfInputArguments = 0;
        methodsToCall->push_back(c->method);
        i++;
    }

    {
        Guard G(clientlock);
        if (isConnected()) { // may have disconnected while we waited
            status = __UA_Client_AsyncService(client, &request, &UA_TYPES[UA_TYPES_CALLREQUEST],
                [] (UA_Client *client,
                    void *userdata,
                    UA_UInt32 requestId,
                    void *response)
                {
                    static_cast<SessionOpen62541*>(userdata)->callComplete(
                        requestId, static_cast<UA_CallResponse *>(response));
                },
                &UA_TYPES[UA_TYPES_CALLRESPONSE], this, &id);

            if (UA_STATUS_IS_BAD(status)) {
                errlogPrintf("OPC UA session %s: (requestCall) call service failed with status %s\n",
                             name.c_str(), UA_StatusCode_name(status));
                for (auto c : batch) {
                    c->method->setCallFailure(status);
                }
            } else {
                if (debug >= 5)
                    std::cout << "Session " << name
                              << ": (requestCall) call service ok"
                              << " (transaction id " << id
                              << "; calling " << methodsToCall->size()
                              << " methods)"
                              << std::endl;
                outstandingOps.insert(std::pair<UA_UInt32,
                    std::unique_ptr<std::vector<ItemOpen62541 *>>>(id, std::move(methodsToCall)));
            }
        }
    }

    UA_CallRequest_clear(&request);
}

void
SessionOpen62541::initializeMethods ()
{
    if (debug && methods.size())
        std::cout << "Session " << name
                  << ": setting up " << methods.size() << " methods" << std::endl;
    for (auto it : methods) {
        UA_StatusCode status = it->initialize(client);
        if (UA_STATUS_IS_BAD(status))
            errlogPrintf("OPC UA session %s: method %s cannot be used - %s\n",
                         name.c_str(), it->recConnector->getRecordName(), UA_StatusCode_name(status));
    }
}

void
SessionOpen62541::createAllSubscriptions ()
{
    for (auto &it : subscriptions) {
        it.second->create();
    }
}

void
SessionOpen62541::deleteAllSubscriptions ()
{
    for (auto &it : subscriptions) {
        it.second->clear();
    }
}

void
SessionOpen62541::addAllMonitoredItems ()
{
    for (auto &it : subscriptions) {
        it.second->addMonitoredItems();
    }
}

void
SessionOpen62541::initialReadsDone (unsigned int n)
{
    initialReadsPending = (n < initialReadsPending) ? initialReadsPending - n : 0;
}

void
SessionOpen62541::addMonitoredItemsAfterInitialRead ()
{
    if (!monitoredItemsPending || initialReadsPending)
        return;
    monitoredItemsPending = false;
    if (shuttingDown || !isConnected())
        return;
    if (debug)
        std::cout << "Session " << name
                  << ": initial read done, adding monitored items" << std::endl;
    addAllMonitoredItems();
}

void
SessionOpen62541::registerNodes ()
{
    UA_RegisterNodesRequest request;
    UA_RegisterNodesRequest_init(&request);

    request.nodesToRegister = static_cast<UA_NodeId*>(UA_Array_new(items.size(), &UA_TYPES[UA_TYPES_NODEID]));
    UA_UInt32 i = 0;
    for (auto &it : items) {
        if (it->linkinfo.registerNode && it->isResolved()) {
            UA_NodeId_copy(&it->getNodeId(), &request.nodesToRegister[i]);
            i++;
        }
    }
    registeredItemsNo = i;
    request.nodesToRegisterSize = registeredItemsNo;

    if (registeredItemsNo) {
        UA_RegisterNodesResponse response = UA_Client_Service_registerNodes(client, request);
        if (UA_STATUS_IS_BAD(response.responseHeader.serviceResult)) {
            errlogPrintf("OPC UA session %s: (registerNodes) registerNodes service failed with status %s\n",
                         name.c_str(), UA_StatusCode_name(response.responseHeader.serviceResult));
        } else {
            if (debug)
                std::cout << "Session " << name
                          << ": (registerNodes) registerNodes service ok"
                          << " (" << response.registeredNodeIdsSize
                          << " nodes registered)"
                          << std::endl;
            i = 0;
            for (auto &it : items) {
                if (it->linkinfo.registerNode && it->isResolved()
                        && i < response.registeredNodeIdsSize) {
                    it->setRegisteredNodeId(response.registeredNodeIds[i]);
                    i++;
                }
            }
            registeredItemsNo = i;
        }
    }
    UA_RegisterNodesRequest_clear(&request);
}

void
SessionOpen62541::rebuildNodeIds ()
{
    for (auto &it : items)
        it->rebuildNodeId();
    for (auto &it : methods)
        it->rebuildNodeId();
}

void
SessionOpen62541::resolveBrowsePaths ()
{
    std::vector<ItemOpen62541 *> toResolve;
    for (auto &it : items)
        if (it->hasBrowsePath())
            toResolve.push_back(it);
    if (toResolve.empty())
        return;

    // Respect the server's operation limit (0 = no limit)
    size_t batchSize = toResolve.size();
    UA_Variant value;
    UA_Variant_init(&value);
    UA_StatusCode status = UA_Client_readValueAttribute(client,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERCAPABILITIES_OPERATIONLIMITS_MAXNODESPERTRANSLATEBROWSEPATHSTONODEIDS),
        &value);
    if (status == UA_STATUSCODE_GOOD && UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_UINT32])) {
        UA_UInt32 limit = *static_cast<UA_UInt32*>(value.data);
        if (limit > 0 && limit < batchSize)
            batchSize = limit;
    }
    UA_Variant_clear(&value);

    if (debug)
        std::cout << "Session " << name
                  << ": resolving " << toResolve.size() << " browse paths"
                  << std::endl;

    unsigned int failed = 0;
    for (size_t start = 0; start < toResolve.size(); start += batchSize) {
        size_t n = std::min(batchSize, toResolve.size() - start);

        UA_TranslateBrowsePathsToNodeIdsRequest request;
        UA_TranslateBrowsePathsToNodeIdsRequest_init(&request);
        request.browsePaths = static_cast<UA_BrowsePath *>(UA_Array_new(n, &UA_TYPES[UA_TYPES_BROWSEPATH]));
        request.browsePathsSize = n;
        for (size_t i = 0; i < n; i++) {
            const ItemOpen62541 *item = toResolve[start + i];
            UA_BrowsePath &path = request.browsePaths[i];
            UA_NodeId_copy(&item->getNodeId(), &path.startingNode);
            const auto &elems = item->linkinfo.browsePath;
            path.relativePath.elements = static_cast<UA_RelativePathElement *>(
                UA_Array_new(elems.size(), &UA_TYPES[UA_TYPES_RELATIVEPATHELEMENT]));
            path.relativePath.elementsSize = elems.size();
            size_t j = 0;
            for (const auto &e : elems) {
                UA_RelativePathElement &rpe = path.relativePath.elements[j++];
                rpe.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HIERARCHICALREFERENCES);
                rpe.isInverse = false;
                rpe.includeSubtypes = true;
                rpe.targetName.namespaceIndex = mapNamespaceIndex(
                    e.hasNamespace ? e.namespaceIndex : item->linkinfo.namespaceIndex);
                rpe.targetName.name = UA_STRING_ALLOC(e.name.c_str());
            }
        }

        UA_TranslateBrowsePathsToNodeIdsResponse response =
            UA_Client_Service_translateBrowsePathsToNodeIds(client, request);
        UA_StatusCode serviceResult = response.responseHeader.serviceResult;
        if (UA_STATUS_IS_BAD(serviceResult) || response.resultsSize != n) {
            errlogPrintf("OPC UA session %s: (resolveBrowsePaths) translateBrowsePathsToNodeIds "
                         "service failed with status %s (%llu results for %llu paths)\n",
                         name.c_str(), UA_StatusCode_name(serviceResult),
                         static_cast<unsigned long long>(response.resultsSize),
                         static_cast<unsigned long long>(n));
        }
        for (size_t i = 0; i < n; i++) {
            ItemOpen62541 *item = toResolve[start + i];
            const char *recName = item->recConnector->getRecordName();
            if (UA_STATUS_IS_BAD(serviceResult) || i >= response.resultsSize) {
                failed++;
                continue;
            }
            const UA_BrowsePathResult &result = response.results[i];
            // Only count targets in this server that match the complete path
            const UA_ExpandedNodeId *target = nullptr;
            size_t matches = 0;
            for (size_t t = 0; t < result.targetsSize; t++) {
                if (result.targets[t].remainingPathIndex == UA_UINT32_MAX
                        && result.targets[t].targetId.serverIndex == 0) {
                    if (!target)
                        target = &result.targets[t].targetId;
                    matches++;
                }
            }
            if (UA_STATUS_IS_BAD(result.statusCode) || matches == 0) {
                errlogPrintf("OPC UA session %s: record %s: browse path '%s' not found (%s)"
                             " - leaving record unconnected\n",
                             name.c_str(), recName, nodeSpecString(item->linkinfo).c_str(),
                             UA_StatusCode_name(UA_STATUS_IS_BAD(result.statusCode)
                                                ? result.statusCode : UA_STATUSCODE_BADNOMATCH));
                failed++;
            } else if (matches > 1) {
                errlogPrintf("OPC UA session %s: record %s: browse path '%s' is not unique"
                             " (%llu matching nodes) - leaving record unconnected\n",
                             name.c_str(), recName, nodeSpecString(item->linkinfo).c_str(),
                             static_cast<unsigned long long>(matches));
                failed++;
            } else {
                item->setResolvedNodeId(target->nodeId);
                if (debug >= 5)
                    std::cout << "** Session " << name
                              << ": (resolveBrowsePaths) record " << recName
                              << " browse path '" << nodeSpecString(item->linkinfo)
                              << "' resolved to " << item->getNodeId()
                              << std::endl;
            }
        }
        UA_TranslateBrowsePathsToNodeIdsResponse_clear(&response);
        UA_TranslateBrowsePathsToNodeIdsRequest_clear(&request);
    }

    if (failed)
        errlogPrintf("OPC UA session %s: %u of %llu browse paths could not be resolved\n",
                     name.c_str(), failed, static_cast<unsigned long long>(toResolve.size()));
    else if (debug)
        std::cout << "Session " << name
                  << ": resolved all " << toResolve.size() << " browse paths"
                  << std::endl;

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
SessionOpen62541::addNamespaceMapping (const unsigned short nsIndex, const std::string &uri)
{
    errlogPrintf("SessionOpen62541::addNamespaceMappingindex %u = %s\n", nsIndex, uri.c_str());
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
SessionOpen62541::updateNamespaceMap(const UA_String *nsArray, UA_UInt16 nsCount)
{
    if (debug)
        std::cout << "Session " << name
                  << ": (updateNamespaceMap) namespace array with " << nsCount
                  << " elements read; updating index map with " << namespaceMap.size()
                  << " entries" << std::endl;
    if (namespaceMap.size()) {
        nsIndexMap.clear();
        for (UA_UInt16 i = 0; i < nsCount; i++) {
            std::string ns = to_string(nsArray[i]);
            auto it = namespaceMap.find(ns);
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
SessionOpen62541::showSecurity ()
{
    UA_StatusCode status;
    UA_ApplicationDescription* applicationDescriptions;
    size_t applicationDescriptionsLength;

    UA_Client* discovery = UA_Client_new();
    UA_ClientConfig *config = UA_Client_getConfig(discovery);
    UA_ClientConfig_setDefault(config);

    status = UA_Client_findServers(discovery, serverURL.c_str(),
        0, NULL, 0, NULL,
        &applicationDescriptionsLength, &applicationDescriptions);
    if (UA_STATUS_IS_BAD(status)) {
        std::cerr << "Session " << name << ": (showSecurity) UA_Client_findServers failed"
                  << " with status " << UA_StatusCode_name(status)
                  << std::endl;
        UA_Client_delete(discovery);
        return;
    }

#ifndef HAS_SECURITY
    std::cout << "Client library does not support security features." << std::endl;
#endif

    setupClientSecurityInfo(securityInfo, &name, debug);
    setupIdentity();

    for (size_t i = 0; i < applicationDescriptionsLength; i++) {
        for (size_t j = 0; j < applicationDescriptions[i].discoveryUrlsSize; j++) {
            std::cout << "Session " << name << " (discovery at " << serverURL << ")"
                      << "\n  Server Name: " << applicationDescriptions[i].applicationName
                      << "\n  Server URI:  " << applicationDescriptions[i].applicationUri
                      << "\n  Server URL:  " << applicationDescriptions[i].discoveryUrls[j];
            if (serverURL != applicationDescriptions[i].discoveryUrls[j])
                std::cout << "    (using " << serverURL << ")";
            std::cout << "\n  Requested Mode: " << reqSecurityMode
                      << "    Policy: " << Session::securityPolicyString(reqSecurityPolicyUri)
                      << "\n  Identity: ";
            if (config->userIdentityToken.encoding == UA_EXTENSIONOBJECT_DECODED &&
                config->userIdentityToken.content.decoded.type == &UA_TYPES[UA_TYPES_USERNAMEIDENTITYTOKEN]) {
                UA_UserNameIdentityToken* identityToken =
                    static_cast<UA_UserNameIdentityToken*>(config->userIdentityToken.content.decoded.data);
                std::cout << "Username token '" << identityToken->userName << "'"
                          << " (credentials from " << securityIdentityFile << ")";
            }
            else
                std::cout << "Anonymous";

            if (serverURL.compare(0, 7, "opc.tcp") == 0) {
                UA_EndpointDescription* endpointDescriptions;
                size_t endpointDescriptionsLength;
                status = UA_Client_getEndpoints(discovery, serverURL.c_str(),
                    &endpointDescriptionsLength, &endpointDescriptions);
                if (UA_STATUS_IS_BAD(status)) {
                    std::cout << std::endl;
                    std::cerr << "Session " << name << ": (showSecurity) UA_Client_getEndpoints failed"
                              << " with status" << UA_StatusCode_name(status)
                              << std::endl;
                    UA_Client_delete(discovery);
                    return;
                }

                for (size_t k = 0; k < endpointDescriptionsLength; k++) {
                    if (to_string(endpointDescriptions[k].endpointUrl).compare(0, 7, "opc.tcp") == 0) {
                        char dash = '-';
                        std::string marker;
                        if (isConnected()
                            && endpointDescriptions[k].securityMode
                                   == securityInfo.securityMode
                            && UA_String_equal(&endpointDescriptions[k].securityPolicyUri,
                                   &securityInfo.securityPolicyUri)) {
                            dash = '=';
                            marker = " connected =====";
                        }
                        std::cout << "\n  " << std::setfill(dash) << std::setw(5) << dash
                                  << " Endpoint " << k << " " << std::setw(5) << dash
                                  << std::setfill(' ') << " Level: " << std::setw(3)
                                  << +endpointDescriptions[k].securityLevel << " "
                                  << std::setfill(dash) << std::setw(50) << dash
                                  << std::setfill(' ')  << marker
                                  << "\n    Security Mode: " << std::setw(14) << std::left
                                  << endpointDescriptions[k].securityMode
                                  << std::right << "    Policy: "
                                  << securityPolicyString(
                                        endpointDescriptions[k].securityPolicyUri)
                                  << "\n    URL: "
                                  << endpointDescriptions[k].endpointUrl;
                        if (UA_String_equal(&endpointDescriptions[k].endpointUrl, &applicationDescriptions[i].discoveryUrls[j]))
                            std::cout << "    (using " << serverURL << ")";

                        UA_ByteString_copy(&endpointDescriptions[k].serverCertificate, &securityInfo.serverCertificate);
#ifdef HAS_SECURITY
/* TODO: Certificate parsing not implemented in Open62541
   Use openssl directly?
                        UA_ByteString cert = securityInfo.serverCertificate;
                        UaPkiIdentity id = cert.subject();
                        std::cout << "\n    Server Certificate: " << id.commonName
                                  << " (" << id.organization << ")"
                                  << " serial " << cert.serialNumber()
                                  << " (thumb " << cert.thumbPrint().toHex(false) << ")"
                                  << (cert.isSelfSigned() ? " self-signed" : "")
                                  << (securityInfo.verifyServerCertificate().isBad() ? " - not" : " -")
                                  << " trusted";
*/
#endif
                    }
                }
                std::cout << std::endl;
                UA_Array_delete(endpointDescriptions, endpointDescriptionsLength, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
            }
        }
    }
    UA_Client_delete(discovery);
}

SessionOpen62541::ConnectResult
SessionOpen62541::setupSecurity ()
{
#ifdef HAS_SECURITY
    if (reqSecurityMode == RequestedSecurityMode::None) {
#endif
        securityInfo.securityMode = UA_MESSAGESECURITYMODE_NONE;
        UA_String_clear(&securityInfo.securityPolicyUri);
        securityLevel = 0;
        UA_ByteString_clear(&securityInfo.serverCertificate);
        setupIdentity();

        if (debug)
            std::cout << "Session " << name
                      << ": (setupSecurity) no security configured "
                      << std::endl;
        return ConnectResult::ok;
#ifdef HAS_SECURITY
    } else {
        setupIdentity();
        if (serverURL.compare(0, 7, "opc.tcp") == 0) {
            UA_ClientConfig *config = UA_Client_getConfig(client);
            UA_EndpointDescription* endpointDescriptions;
            size_t endpointDescriptionsLength;
            if (debug)
                std::cout << "Session " << name
                          << ": (setupSecurity) reading endpoints from " << serverURL
                          << std::endl;

            connectStatus = UA_Client_getEndpoints(client, serverURL.c_str(),
                    &endpointDescriptionsLength, &endpointDescriptions);
            if (UA_STATUS_IS_BAD(connectStatus)) {
                if (debug)
                    std::cout << "Session " << name
                              << ": (setupSecurity) UaDiscovery::getEndpoints from " << serverURL
                              << " failed with status "
                              << UA_StatusCode_name(connectStatus)
                              << std::endl;
                return ConnectResult::cantConnect;
            }

            int selectedSecurityLevel = -1;
            int selectedEndpoint = -1;
            for (size_t k = 0; k < endpointDescriptionsLength; k++) {
                if (to_string(endpointDescriptions[k].endpointUrl).compare(0, 7, "opc.tcp") == 0) {
                    if (reqSecurityMode == RequestedSecurityMode::Best ||
                        OpcUaSecurityMode(reqSecurityMode) == endpointDescriptions[k].securityMode) {
                        if (reqSecurityPolicyUri.find("#None") != std::string::npos ||
                            reqSecurityPolicyUri == endpointDescriptions[k].securityPolicyUri) {
                            if (endpointDescriptions[k].securityLevel > selectedSecurityLevel) {
                                size_t l;
                                for (l = 0; l < config->securityPoliciesSize; l++) {
                                    if (UA_String_equal(&config->securityPolicies[l].policyUri, &endpointDescriptions[k].securityPolicyUri)) {
                                        selectedEndpoint = static_cast<int>(k);
                                        selectedSecurityLevel = endpointDescriptions[k].securityLevel;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (selectedEndpoint >= 0) {
                securityInfo.securityMode = endpointDescriptions[selectedEndpoint].securityMode;
                UA_String_clear(&securityInfo.securityPolicyUri);
                UA_String_copy(&endpointDescriptions[selectedEndpoint].securityPolicyUri, &securityInfo.securityPolicyUri);
                UA_ByteString_clear(&securityInfo.serverCertificate);
                UA_ByteString_copy(&endpointDescriptions[selectedEndpoint].serverCertificate, &securityInfo.serverCertificate);
                securityLevel = endpointDescriptions[selectedEndpoint].securityLevel;

                // Verify server certificate (and save if rejected and securitySaveRejected is set)
/* TODO: Implement verification
   Be trusty for now. Open62541 will reject servers with invalid certificates at connect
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
                                          << UaString(rejectedDir.toUtf16()) << ")" << std::endl;
                                save = false;
                            }
                        }
                        if (save) {
                            std::string cleanCN(
                                replaceInvalidFilenameChars(id.commonName).c_str());
                            UaString fileName = UaString("%1/%2 [%3].der")
                                                    .arg(securitySaveRejectedDir.c_str())
                                                    .arg(cleanCN.c_str())
                                                    .arg(cert.thumbPrint().toHex());
                            UaUniString uniFileName(UaDir::fromNativeSeparators(fileName.toUtf16()));
                            if (!dirHelper.exists(uniFileName)) {
                                int status = cert.toDERFile(
                                    UaDir::toNativeSeparators(uniFileName).toLocal8Bit());
                                if (status)
                                    std::cout << "Session " << name
                                              << ": (setupSecurity) ERROR - cannot save rejected "
                                                 "certificate as "
                                              << fileName << std::endl;
                                else
                                    std::cout << "Session " << name
                                              << ": (setupSecurity) saved rejected certificate as "
                                              << UaString(uniFileName.toUtf16()) << std::endl;
                            }
                        }
                    }
                } else
*/
                {
                    if (debug)
                        std::cout << "Session " << name
                                  << ": (setupSecurity) found matching endpoint number " << selectedEndpoint
                                  << ", using mode="
                                  << endpointDescriptions[selectedEndpoint].securityMode
                                  << " policy="
                                  << securityPolicyString(endpointDescriptions[selectedEndpoint].securityPolicyUri)
                                  << " (level " << +securityLevel << ")" << std::endl;
                }
            } else {
                if (debug)
                    std::cout << "Session " << name
                              << ": (setupSecurity) found no endpoint that matches"
                              << " the security requirements" << std::endl;
                UA_Array_delete(endpointDescriptions, endpointDescriptionsLength, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
                return ConnectResult::noMatchingEndpoint;
            }
            UA_Array_delete(endpointDescriptions, endpointDescriptionsLength, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
            return ConnectResult::ok;
        } else {
            errlogPrintf("OPC UA session %s: fatal - only URLs of type 'opc.tcp' supported\n",
                         name.c_str());
            return SessionOpen62541::fatal;
        }
    }
    return ConnectResult::ok;
#endif // #ifdef HAS_SECURITY
}

void SessionOpen62541::setupClientSecurityInfo(ClientSecurityInfo &securityInfo,
                                      const std::string *sessionName,
                                      const int debug)
{
#ifdef HAS_SECURITY
    if (securityClientCertificateFile.length() && securityClientPrivateKeyFile.length()) {
        if (debug) {
            if (sessionName)
                std::cout << "Session " << *sessionName;
            std::cout << ": (initClientSecurity) loading client certificate "
                      << securityClientCertificateFile
                      << std::endl;
        }
        UA_ByteString cert = loadFile(securityClientCertificateFile.c_str());
        if (cert.length == 0) {
            errlogPrintf("%s%s: loading client certificate %s failed\n",
                         sessionName ? "OPC UA Session " : "OPC UA",
                         sessionName ? sessionName->c_str() : "",
                         securityClientCertificateFile.c_str());
            return;
        }
/* TODO: Implement certificate validity check
        if (!cert_is_valid()) {
            errlogPrintf("%s%s: configured client certificate is not valid (expired?)\n",
                         sessionName ? "OPC UA Session " : "OPC UA",
                         sessionName ? sessionName->c_str() : "");
            return;
        }
*/
        if (debug) {
            if (sessionName)
                std::cout << "Session " << *sessionName;
            std::cout << ": (initClientSecurity) loading client private key "
                      << securityClientPrivateKeyFile
                      << std::endl;
        }
        UA_ByteString key;
        key = loadFile(securityClientPrivateKeyFile.c_str());
        if (key.length == 0) {
            errlogPrintf("%s%s: loading client private key %s failed\n",
                         sessionName ? "OPC UA Session " : "OPC UA",
                         sessionName ? sessionName->c_str() : "",
                         securityClientPrivateKeyFile.c_str());
            return;
        }
/* TODO: Implement check if key matches certificate
        if (!cert_and_key_match(cert, key)) {
            errlogPrintf("%s%s: client certificate and client key don't match\n",
                         sessionName ? "OPC UA Session " : "OPC UA",
                         sessionName ? sessionName->c_str() : "");
            return;
        }
*/
        securityInfo.clientCertificate = cert;
        securityInfo.privateKey = key;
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
SessionOpen62541::show (const int level) const
{
    std::cout << "session="      << name
              << " url="         << serverURL
              << " connect status=" << UA_StatusCode_name(connectStatus)
              << " sessionState="   << sessionState
              << " channelState="   << channelState
              << " sec-mode="    << securityInfo.securityMode
              << "(" << reqSecurityMode << ")"
              << " sec-policy="  << securityPolicyString(securityInfo.securityPolicyUri)
              << "(" << reqSecurityPolicyUri << ")"
              << " debug="       << debug
              << " batch r/w="   << MaxNodesPerRead << "/" << MaxNodesPerWrite
              << "(" << readNodesMax << "/" << writeNodesMax << ")"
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
SessionOpen62541::showTypes (const int level) const
{
    std::cout << "session=" << name;
#ifdef HAS_XMLPARSER
    std::shared_ptr<CustomTypeSet> set;
    {
        Guard G(clientlock);
        set = customTypeSet;
    }
    if (!set || set->types.empty()) {
        std::cout << " no custom data types" << std::endl;
    } else {
        std::cout << " custom data types=" << set->types.size() << std::endl;
        showCustomDataTypes(*set, level);
    }
#else
    std::cout << " no custom data type support (built without XML parser)" << std::endl;
#endif
}

void
SessionOpen62541::addItemOpen62541 (ItemOpen62541 *item)
{
    items.push_back(item);
}

void
SessionOpen62541::removeItemOpen62541 (ItemOpen62541 *item)
{
    auto it = std::find(items.begin(), items.end(), item);
    if (it != items.end())
        items.erase(it);
}

void
SessionOpen62541::addMethodOpen62541 (MethodOpen62541 *method)
{
    methods.push_back(method);
}

void
SessionOpen62541::removeMethodOpen62541 (MethodOpen62541 *method)
{
    auto it = std::find(methods.begin(), methods.end(), method);
    if (it != methods.end())
        methods.erase(it);
}

UA_UInt16
SessionOpen62541::mapNamespaceIndex (const UA_UInt16 nsIndex) const
{
    UA_UInt16 serverIndex = nsIndex;
    if (nsIndexMap.size()) {
        auto it = nsIndexMap.find(nsIndex);
        if (it != nsIndexMap.end())
            serverIndex = it->second;
    }
    return serverIndex;
}

inline void
SessionOpen62541::markConnectionLoss()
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
SessionOpen62541::setupIdentity()
{
    UA_ExtensionObject_clear(&securityInfo.userIdentityToken);
    UA_ByteString_clear(&securityInfo.identityPrivateKey);
    securityUserName = "Anonymous";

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
                std::cout << "Session " << name
                          << ": (setupIdentity) setting Username token (" << user
                          << "/*****)" << std::endl;
            securityUserName = user;
            UA_UserNameIdentityToken* identityToken = UA_UserNameIdentityToken_new();
            if (!identityToken) {
                errlogPrintf(
                    "OPC UA session %s: out of memory",
                    name.c_str());
                return;
            }
            identityToken->userName = UA_STRING_ALLOC(user.c_str());
            identityToken->password = UA_STRING_ALLOC(pass.c_str());
            securityInfo.userIdentityToken.encoding = UA_EXTENSIONOBJECT_DECODED;
            securityInfo.userIdentityToken.content.decoded.type = &UA_TYPES[UA_TYPES_USERNAMEIDENTITYTOKEN];
            securityInfo.userIdentityToken.content.decoded.data = identityToken;

        } else if (certfile.length() && keyfile.length()) {
            if (debug)
                std::cout << "Session " << name
                          << ": (setupIdentity) loading identity certificate "
                          << certfile << std::endl;

            UA_ByteString cert = loadFile(certfile.c_str());
            if (cert.length == 0) {
                errlogPrintf("OPC UA Session %s: loading client certificate %s failed: %s\n",
                             name.c_str(), certfile.c_str(), strerror(errno));
                return;
            }
            if (client) {
            /* TODO: certificate verification before connect(), when client
               does not yet exist!
               Even if we cannot verify here, UA_Client_connect will verify.
            */
                UA_ClientConfig *config = UA_Client_getConfig(client);
                if (!config->certificateVerification.verifyCertificate) {
                    errlogPrintf("OPC UA session %s: No certificate validation support available",
                                name.c_str());
                } else {
                    UA_StatusCode status = config->certificateVerification.verifyCertificate(
#if UA_OPEN62541_VER_MAJOR*100+UA_OPEN62541_VER_MINOR < 104
                        config->certificateVerification.context,
#else
                        &config->certificateVerification,
#endif
                        &cert);
                    if (UA_STATUS_IS_BAD(status)) {
                        errlogPrintf("OPC UA session %s: identity certificate is not valid: %s\n",
                                    name.c_str(), UA_StatusCode_name(status));
                        UA_ByteString_clear(&cert);
                        return;
                    }
                }
            }
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR >= 104
            // The private key is needed to sign the token (proof of possession)
            UA_ByteString key = loadFile(keyfile.c_str());
            if (key.length == 0) {
                errlogPrintf("OPC UA Session %s: loading identity private key %s failed\n",
                             name.c_str(), keyfile.c_str());
                UA_ByteString_clear(&cert);
                return;
            }
            UA_ByteString password = UA_BYTESTRING_NULL;
            if (pass.length())
                password = UA_BYTESTRING(const_cast<char *>(pass.c_str()));
#if UA_OPEN62541_VER_MAJOR * 100 + UA_OPEN62541_VER_MINOR < 105
            UA_StatusCode status = UA_PKI_decryptPrivateKey(key, password,
                                                            &securityInfo.identityPrivateKey);
#else
            UA_StatusCode status = UA_CertificateUtils_decryptPrivateKey(key, password,
                                                                         &securityInfo.identityPrivateKey);
#endif
            UA_ByteString_clear(&key);
            if (UA_STATUS_IS_BAD(status)) {
                errlogPrintf("OPC UA Session %s: reading identity private key %s failed: %s\n",
                             name.c_str(), keyfile.c_str(), UA_StatusCode_name(status));
                UA_ByteString_clear(&cert);
                return;
            }
#endif
            UA_X509IdentityToken* identityToken = UA_X509IdentityToken_new();
            if (!identityToken) {
                errlogPrintf(
                    "OPC UA session %s: out of memory",
                    name.c_str());
                UA_ByteString_clear(&cert);
                UA_ByteString_clear(&securityInfo.identityPrivateKey);
                return;
            }
            securityUserName = "Certificate user";
            // TODO: get user name from certificate
            identityToken->certificateData = cert;
            securityInfo.userIdentityToken.encoding = UA_EXTENSIONOBJECT_DECODED;
            securityInfo.userIdentityToken.content.decoded.type = &UA_TYPES[UA_TYPES_X509IDENTITYTOKEN];
            securityInfo.userIdentityToken.content.decoded.data = identityToken;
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
            std::cout << "Session " << name << ": (setupIdentity) setting Anonymous token"
                      << std::endl;
    }
}

void
SessionOpen62541::run ()
{
    // Currently (open62541 version 1.3), the client has no internal mechanism
    // to run asynchronous tasks. We need to create our own thread to call
    // UA_Client_run_iterate() repeatedly for asynchronous events to happen.
    // Also until now, the client is not thread safe. We have to use our own
    // mutex (clientlock) to synchonize access to the client object from
    // different threads. These are in particular this worker thread, which
    // calls the callbacks connectionStatusChanged() and read/writeComplete(),
    // the batcher threads, which call processRequests(), and the iocsh.
    // Unfortunately, there is no way to release the mutex while
    // UA_Client_run_iterate() waits for incoming network traffic.
    // Thus use a short timeout and sleep without holding the mutex.

    UA_StatusCode status = 0;

    if (debug)
        std::cerr << "Session " << name << " worker thread starts" << std::endl;

    Guard G(clientlock);

    while (true)
    {
        if (!client) {
            if (debug)
                std::cerr << "Session " << name << " worker thread: client destroyed. Exiting."
                          << std::endl;
            return;
        }
        status = UA_Client_run_iterate(client, 1);
        for (auto &it : subscriptions)
            it.second->recordDataChangeStats();
        if (needsInit) {
            needsInit = false;
            initializeSession();
        }
        addMonitoredItemsAfterInitialRead();
        {
            UnGuard U(G);
            epicsThreadSleep(0.01); // give other threads a chance to execute
        }
        if (client && UA_STATUS_IS_BAD(status))
            break;
    }
    if (debug)
        std::cerr << "Session " << name
                  << " worker thread error: status:" << UA_StatusCode_name(status)
                  << std::endl;

    // The connection failed, e.g. the server reported an error. The state
    // callback ignores state changes with a bad status, so the loss of an
    // established session has to be handled here.
    if (isConnected()) {
        errlogPrintf("OPC UA session %s: disconnected (%s)\n", name.c_str(), UA_StatusCode_name(status));
        // The connection is gone: don't try to delete the subscriptions
        sessionState = UA_SESSIONSTATE_CLOSED;
        registeredItemsNo = 0;
        // Never after a manual disconnect (opcuaDisconnect)
        if (!autoConnectSuspended)
            reconnectAfterLoss = true;
    }
    disconnect();
    if (retryConnect())
        autoConnector.start();
}

#ifdef HAS_XMLPARSER

#ifndef UA_ENABLE_TYPEDESCRIPTION
// Without type description, we cannot resolve type names
#error Set UA_ENABLE_TYPEDESCRIPTION in open62541
#endif


// Two small helper functions because xmlChar is not char.
inline static const char*
nodeName(xmlNode* node)
{
    return reinterpret_cast<const char*>(node->name);
}

inline static const char*
getProp(xmlNode* node, const char* name)
{
    return reinterpret_cast<const char*>(xmlGetProp(node, reinterpret_cast<const xmlChar*>(name)));
}

// Pseudo-index for unknown type
static const UA_UInt16 UnknownType = static_cast<UA_UInt16>(~0);

size_t
SessionOpen62541::getTypeIndexByName(UA_UInt16 nsIndex, const char* typeName)
{
    if (((strncmp(typeName, "opc:", 4) == 0) && (typeName += 4)) ||
        ((strncmp(typeName, "ua:", 3) == 0) && (typeName += 3))) {
        // Search in built-in types.
        for (UA_UInt16 i = 0; i < UA_TYPES_COUNT; i++) {
            if (strcmp(typeName, UA_TYPES[i].typeName) == 0)
                return i;
        }
        if (strcmp(typeName, "CharArray") == 0)
            return UA_TYPES_STRING;
    }
    else
    {
        // Search in custom type definitions.
        bool tns = false;
        if (strncmp(typeName, "tns:", 4) == 0 && (typeName += 4))
            tns = true; // tns="Target Name Space": limit search to our nsIndex
        for (size_t i = 0; i < customTypes.size(); i++) {
            if (tns && customTypes[i].typeId.namespaceIndex != nsIndex)
                continue;
            if (strcmp(typeName, customTypes[i].typeName) == 0)
                return i + UA_TYPES_COUNT; // Start our index after the built-in types
        }
    }
    return UnknownType;
}

// Wrapper to use lambda with capture in C callback
struct LambdaHolder {
    std::function<UA_StatusCode(const UA_NodeId&, UA_Boolean, const UA_NodeId&, void*)> func;
};

static UA_StatusCode iteratorCallbackAdapter(UA_NodeId childId, UA_Boolean isInverse,
                              UA_NodeId referenceTypeId, void *handle)
{
    LambdaHolder *holder = static_cast<LambdaHolder*>(handle);
    return holder->func(childId, isInverse, referenceTypeId, handle);
}

void
SessionOpen62541::readCustomTypeDictionaries()
{
    clearCustomTypeDictionaries();
    UA_ClientConfig *config = UA_Client_getConfig(client);
    if (debug)
        std::cout << "Session " << name
                  << ": reading Enums"
                  << std::endl;
    UA_Client_forEachChildNodeCall(client, UA_NODEID_NUMERIC(0, UA_NS0ID_ENUMERATION),
        [] (UA_NodeId childNodeId, UA_Boolean isInverse, UA_NodeId referenceTypeId, void *handle)
        {
            return static_cast<SessionOpen62541*>(handle)->
                enumIteratorCallback(childNodeId, referenceTypeId);
        }, this);
    if (debug)
        std::cout << "\nSession " << name
                  << ": reading type dictionaries"
                  << std::endl;
    UA_Client_forEachChildNodeCall(client, UA_NODEID_NUMERIC(0, UA_NS0ID_OPCBINARYSCHEMA_TYPESYSTEM),
        [] (UA_NodeId childNodeId, UA_Boolean isInverse, UA_NodeId referenceTypeId, void *handle)
        {
            return static_cast<SessionOpen62541*>(handle)->
                typeSystemIteratorCallback(childNodeId);
        }, this);
#ifdef UA_DATATYPES_USE_POINTER
    // Resolve all pointers to custom types
    for (auto type: customTypes) {
        for (UA_UInt32 i = 0; i < type.membersSize; i++) {
            size_t typeIndex = reinterpret_cast<size_t>(type.members[i].memberType);
            if (!typeIndex) {
                std::cerr << "Session " << name
                          << ": type " << type.typeName << " is unresolved!" << std::endl;
                exit(1);
            }
            if (typeIndex & 1)
                type.members[i].memberType = &customTypes[typeIndex>>1];
        }
    }
#endif

    Guard G(clientlock);
    if (!client) return;

    // Add collected types to client
    UA_DataTypeArray *customTypesArray = static_cast<UA_DataTypeArray*>(calloc(1, sizeof(UA_DataTypeArray)));
    if (!customTypesArray) {
        errlogPrintf(
            "OPC UA Session %s: (readCustomTypeDictionaries) out of memory\n",
            name.c_str());
        return;
    }

    // Move the types into a new set (moving the vector keeps the addresses
    // of the type descriptions, which the members refer to)
    auto set = std::make_shared<CustomTypeSet>();
    set->types = std::move(customTypes);
    set->enums = std::move(enumTypes);
    customTypes.clear();
    enumTypes.clear();
    binaryTypeIds.clear();
    set->array = customTypesArray;

    customTypesArray->next = config->customDataTypes; // Put our types in front of linked list (probably empty)
    *const_cast<size_t*>(&customTypesArray->typesSize) = set->types.size();
    customTypesArray->types = set->types.data(); // zero-copy: direct access to vector data
    config->customDataTypes = customTypesArray;
    customTypeSet = set;

    if (debug >= 2) {
        for (size_t i = 0; i < config->customDataTypes->typesSize; i++) {
            const UA_DataType &customDataType = config->customDataTypes->types[i];
            std::cerr << "- " << typeKindName(customDataType.typeKind)
                      << " " << customDataType.typeName
                      << " size:" << customDataType.memSize;
            if (!UA_NodeId_isNull(&customDataType.binaryEncodingId))
                std::cerr << " binaryEncodingId:" << customDataType.binaryEncodingId;
            if (debug >= 3 && customDataType.membersSize) {
                std::cerr << "\n  " << customDataType.membersSize << " Members:";
                for (size_t j = 0; j < customDataType.membersSize; j++) {
                    UA_DataTypeMember &member = customDataType.members[j];
                    const UA_DataType& memberType =
#ifdef UA_DATATYPES_USE_POINTER
                        *member.memberType;
#else
                        (member.namespaceZero ? UA_TYPES : customTypesArray->types)[member.memberTypeIndex];
#endif
                    std::cerr << "\n    " << memberType.typeName
                              << " " << member.memberName;
                    if (member.isArray)
                        std::cerr << "[]";
                    if (member.isOptional)
                        std::cerr << " (optional)";
                    std::cerr << " typeId:" << memberType.typeId;
                    if (!UA_NodeId_isNull(&memberType.binaryEncodingId))
                        std::cerr << " binaryEncodingId:" << memberType.binaryEncodingId;
                }
            }
            std::cerr << std::endl;
        }
    }

    if (debug)
        std::cout << "Session " << name
                  << ": found " << config->customDataTypes->typesSize
                  << " custom data types" << std::endl;
}

void
SessionOpen62541::clearCustomTypeDictionaries()
{
    Guard G(clientlock);
    if (customTypeSet) {
        // Remove the types from the client config (no more decoding with them)
        // (constness of the list pointers depends on the open62541 version)
        if (client) {
            typedef decltype(UA_ClientConfig::customDataTypes) HeadPtr;
            typedef decltype(UA_DataTypeArray::next) NextPtr;
            UA_ClientConfig *config = UA_Client_getConfig(client);
            const UA_DataTypeArray *array = customTypeSet->array;
            if (config->customDataTypes == array) {
                config->customDataTypes = const_cast<HeadPtr>(array->next);
            } else {
                for (auto a = const_cast<UA_DataTypeArray *>(config->customDataTypes); a;
                     a = const_cast<UA_DataTypeArray *>(a->next)) {
                    if (a->next == array) {
                        a->next = const_cast<NextPtr>(array->next);
                        break;
                    }
                }
            }
        }
        // Data decoded with these types still refers to them:
        // the set is freed when the last data holding it is gone (#230)
        customTypeSet.reset();
    }
    // Discard leftovers of an incomplete read
    CustomTypeSet::freeTypes(customTypes);
    binaryTypeIds.clear();
    enumTypes.clear();
}

void
CustomTypeSet::freeTypes(std::vector<UA_DataType> &types)
{
    for (auto &type : types) {
        for (UA_UInt32 i = 0; i < type.membersSize; i++)
            free(const_cast<char*>(type.members[i].memberName));
        free(type.members);
        free(const_cast<char*>(type.typeName));
        UA_NodeId_clear(&type.typeId);
        UA_NodeId_clear(&type.binaryEncodingId);
    }
    types.clear();
}

CustomTypeSet::~CustomTypeSet()
{
    freeTypes(types);
    free(array);
}

std::shared_ptr<const void>
SessionOpen62541::getCustomTypes()
{
    Guard G(clientlock);
    return customTypeSet;
}

UA_StatusCode
SessionOpen62541::enumIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId)
{
    UA_StatusCode status = UA_STATUSCODE_GOOD;
    UA_QualifiedName typeName;
    UA_QualifiedName_init(&typeName);
    UA_Client_readBrowseNameAttribute(client, childId, &typeName);
    UA_NodeId binaryEncodingId = UA_NODEID_NULL;
    UA_NodeId_copy(&childId, &binaryEncodingId);
    if (debug >= 4)
        std::cout << "\nEnum " << typeName
                  << " { # binaryEncodingId: " << binaryEncodingId
                  << std::endl;
    EnumChoices enumChoices;
    LambdaHolder holder;
    holder.func = [&enumChoices, this] (UA_NodeId childNodeId, UA_Boolean isInverse, UA_NodeId referenceTypeId, void *handle)
    {
        return this->enumChoiceIteratorCallback(childNodeId, referenceTypeId, enumChoices);
    };
    status = UA_Client_forEachChildNodeCall(client, childId, iteratorCallbackAdapter, &holder);
    if (debug >= 4)
        std::cout << "};" << std::endl;
    if (enumChoices.size() > 0) {
        if (debug >= 5)
            std::cout << "# adding enum " << typeName << " to known types" << std::endl;
        enumTypes.emplace(binaryEncodingId, std::move(enumChoices));
        binaryTypeIds.emplace(to_string(typeName.name), binaryEncodingId);

        UA_DataType customDataType = {};
        customDataType.memSize = sizeof(UA_UInt32);
        customDataType.typeKind = UA_DATATYPEKIND_ENUM;
        customDataType.pointerFree = true;
        customDataType.overlayable = UA_BINARY_OVERLAYABLE_INTEGER;
#ifndef UA_DATATYPES_USE_POINTER
        customDataType.typeIndex = static_cast<UA_UInt16>(customTypes.size());
#endif
        UA_NodeId_copy(&binaryEncodingId, &customDataType.binaryEncodingId);
        UA_NodeId_copy(&binaryEncodingId, &customDataType.typeId);
        char* ctypeName = static_cast<char*>(calloc(typeName.name.length+1, 1));
        if (!customDataType.typeName) {
            status = UA_STATUSCODE_BADOUTOFMEMORY;
        } else {
            strncpy(ctypeName, reinterpret_cast<char*>(typeName.name.data), typeName.name.length);
            customDataType.typeName = ctypeName;
            customTypes.push_back(customDataType);
        }
    }

    UA_QualifiedName_clear(&typeName);
    return status;
}

UA_StatusCode
SessionOpen62541::enumChoiceIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId, EnumChoices& enumChoices)
{
    UA_StatusCode status = UA_STATUSCODE_GOOD;
    const UA_NodeId hasProperty = UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY);

    if (UA_NodeId_equal(&referenceTypeId, &hasProperty))
    {
        UA_Variant value;
        UA_Variant_init(&value);
        UA_Client_readValueAttribute(client, childId, &value);
        if (UA_Variant_hasArrayType(&value, &UA_TYPES[UA_TYPES_LOCALIZEDTEXT]))
        {
            UA_LocalizedText* choices = static_cast<UA_LocalizedText*>(value.data);
            for (size_t i = 0; i < value.arrayLength; i++) {
                if (debug >= 4)
                    std::cout << "  " << i << " = " << choices[i].text << ';' << std::endl;
                enumChoices.emplace(static_cast<epicsInt32>(i), to_string(choices[i].text));
            }
        }
        else if (UA_Variant_hasArrayType(&value, &UA_TYPES[UA_TYPES_EXTENSIONOBJECT]))
        {
            UA_ExtensionObject* choices = static_cast<UA_ExtensionObject*>(value.data);
            for (size_t i = 0; i < value.arrayLength; i++) {
                if (choices[i].encoding == UA_EXTENSIONOBJECT_DECODED &&
                    choices[i].content.decoded.type == &UA_TYPES[UA_TYPES_ENUMVALUETYPE])
                {
                    UA_EnumValueType *enumValue = static_cast<UA_EnumValueType*>(choices[i].content.decoded.data);
                    if (debug >= 4)
                        std::cout << "  " << enumValue->value << " = " << enumValue->displayName.text << ';' << std::endl;
                    enumChoices.emplace(static_cast<epicsInt32>(enumValue->value),
                        to_string(enumValue->displayName.text));
                }
            }
        }
        UA_Variant_clear(&value);
    }
    return status;
}

UA_StatusCode
SessionOpen62541::typeSystemIteratorCallback(const UA_NodeId& dictNodeId)
{
    UA_QualifiedName dictName;
    UA_QualifiedName_init(&dictName);
    if (debug) {
        // Show the dict name in debug messages
        UA_Client_readBrowseNameAttribute(client, dictNodeId, &dictName);
    }

    if (dictNodeId.namespaceIndex == 0) { // custom type dictionaries only
        if (debug) {
            std::cout << "Session " << name
                      << ": ignoring system dict " << dictName
                      << std::endl;
            UA_QualifiedName_clear(&dictName);
        }
        return UA_STATUSCODE_GOOD;
    }

    if (debug) {
        std::cout << "Session " << name
                  << ": browsing custom dict " << dictName
                  << " for binary encoding IDs"
                  << std::endl;
    }

    // Browse the dictionary for binaryTypeIds
    UA_Client_forEachChildNodeCall(client, dictNodeId,
        [] (UA_NodeId childNodeId, UA_Boolean isInverse, UA_NodeId referenceTypeId, void *handle)
        {
            return static_cast<SessionOpen62541*>(handle)->
                dictIteratorCallback(childNodeId, referenceTypeId);
        }, this);

    // Read the XML type descriptions
    UA_Variant xmldata;
    UA_Variant_init(&xmldata);
    UA_Client_readValueAttribute(client, dictNodeId, &xmldata);
    if (UA_Variant_hasScalarType(&xmldata, &UA_TYPES[UA_TYPES_BYTESTRING])) {
        UA_ByteString* xmlstring = static_cast<UA_ByteString*>(xmldata.data);
        if (debug >= 5)
            std::cout << "\nSession " << name
                      << ": Data type XML of dict " << dictName
                      << '\n' << *xmlstring
                      << std::endl;
        xmlDocPtr xmldoc = xmlReadMemory(reinterpret_cast<const char*>(xmlstring->data),
            static_cast<int>(xmlstring->length), NULL, NULL, 0);
        if (xmldoc) {
            parseCustomDataTypes(xmlDocGetRootElement(xmldoc), dictNodeId.namespaceIndex);
            xmlFreeDoc(xmldoc);
        }
    }
    UA_Variant_clear(&xmldata);
    UA_QualifiedName_clear(&dictName);
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode
SessionOpen62541::dictIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId)
{
    UA_StatusCode status = UA_STATUSCODE_GOOD;
    const UA_NodeId hasComponent = UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT);

    if (UA_NodeId_equal(&referenceTypeId, &hasComponent))
    {
        UA_QualifiedName typeName;
        UA_QualifiedName_init(&typeName);
        UA_Client_readBrowseNameAttribute(client, childId, &typeName);
        if (debug >= 5)
            std::cout << "Session " << name
                      << ": type " << childId << " = " << typeName
                      << std::endl;
        LambdaHolder holder;
        holder.func = [&typeName, this] (UA_NodeId childNodeId, UA_Boolean isInverse, UA_NodeId referenceTypeId, void *handle)
        {
            return this->typeIteratorCallback(childNodeId, referenceTypeId, typeName);
        };
        status = UA_Client_forEachChildNodeCall(client, childId, iteratorCallbackAdapter, &holder);
        UA_QualifiedName_clear(&typeName);
    }
    return status;
}

UA_StatusCode
SessionOpen62541::typeIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId, const UA_QualifiedName& typeName)
{
    const UA_NodeId hasDescription = UA_NODEID_NUMERIC(0, UA_NS0ID_HASDESCRIPTION);

    if (UA_NodeId_equal(&referenceTypeId, &hasDescription))
    {
        if (typeName.namespaceIndex != childId.namespaceIndex) {
            if (debug)
                std::cerr << "Session " << name
                          << ": custom type " << typeName
                          << " and its nodeId " << childId
                          << " have different name spaces!"
                          << std::endl;
            return UA_STATUSCODE_BADUNEXPECTEDERROR;
        }
        if (debug >= 4)
            std::cout << "Session " << name
                      << ": custom type " << typeName
                      << " has binaryEncodingId " << childId
                      << std::endl;

#if UA_OPEN62541_VER_MAJOR*100+UA_OPEN62541_VER_MINOR < 103
        // open62541 v1.2 crashes with non-numeric binaryEncodingIds
        if (childId.identifierType != UA_NODEIDTYPE_NUMERIC) {
            std::cerr << "Session " << name
                      << ": (readCustomTypeDictionaries) Can't use type " << typeName
                      << " because open62541 v1.2 can't handle non-numeric binaryEncodingId "
                      << childId << std::endl;
            return UA_STATUSCODE_BADUNEXPECTEDERROR;
        }
#endif

        // Need copy because content of non-numeric (e.g. string) childId is freed after this function returns
        UA_NodeId binaryEncodingId = UA_NODEID_NULL;
        UA_NodeId_copy(&childId, &binaryEncodingId);
        binaryTypeIds.emplace(to_string(typeName.name), binaryEncodingId);
    }
    return UA_STATUSCODE_GOOD;
}

static inline bool typeAlreadyKnown(const std::vector<UA_DataType>& knownTypes, const char* name)
{
    for (auto known: knownTypes)
        if (strcmp(name, known.typeName) == 0)
            return true;
    return false;
}

void
SessionOpen62541::parseCustomDataTypes(xmlNode* node, UA_UInt16 nsIndex)
{
    for (;node; node = node->next) {
        if (node->type != XML_ELEMENT_NODE)
            continue; // In particular ignore all text elements (mainly whitespace)

        UA_DataType customDataType = {};
        customDataType.typeKind = UA_DATATYPEKIND_STRUCTURE; // until proven otherwise
        customDataType.pointerFree = true;
#ifndef UA_DATATYPES_USE_POINTER
        customDataType.typeIndex = static_cast<UA_UInt16>(customTypes.size());
#endif
        std::vector<UA_DataTypeMember> members;
        const char* nodeKind = nodeName(node);

        if (strcmp(nodeKind, "TypeDictionary") == 0) {
            if (debug >= 4)
                std::cout << "\n# namespace " << nsIndex
                          << " " << getProp(node, "TargetNamespace")
                          << std::endl;
            // actual type definitions are one level deeper
            parseCustomDataTypes(node->children, nsIndex);
            continue;
        }

        const char* typeName = getProp(node, "Name");
        if (!typeName) {
             // All nodeKinds we are interested in (StructuredType, EnumeratedType) have names.
             continue;
        }

        if (typeAlreadyKnown(customTypes, typeName)) {
            if (debug >= 4)
                std::cout << "# Type " << typeName << " already known" << std::endl;
            break;
        }

        auto binaryType = binaryTypeIds.find(typeName);
        if (binaryType == binaryTypeIds.end()) {
            if (debug)
                std::cerr << "Session " << name
                          << ": Ignoring type " << typeName
                          << " which has no binaryEncodingId" << std::endl;
            continue;
        }
        UA_NodeId_copy(&binaryType->second, &customDataType.binaryEncodingId);

        if (strcmp(nodeKind, "StructuredType") == 0) {
            UA_UInt32 structureAlignment = 0;
            UA_UInt32 memberSize;
            // Size of the structure in memory - kept wider than UA_DataType::memSize (16 bit)
            // to detect structures that are too large for open62541 (instead of wrapping around)
            size_t structSize = 0;
            bool valid = true; // false: the type can not be used (error in definition or limits exceeded)

            const char* baseType = getProp(node, "BaseType");
            if (baseType && strcmp(baseType, "ua:Union") == 0)
                customDataType.typeKind = UA_DATATYPEKIND_UNION;

            if (debug >= 4)
                std::cout << "\n" << typeKindName(customDataType.typeKind)
                          <<  " " << typeName
                          <<  " { # binaryEncodingId: " << customDataType.binaryEncodingId
                          << std::endl;

            for (xmlNode* field = node->children; field; field = field->next) {
                if (field->type != XML_ELEMENT_NODE)
                    continue;
                if (strcmp(nodeName(field), "Documentation") == 0) {
                    for (xmlNode* doc = field->children; doc; doc = doc->next) {
                        if (debug >= 4 && doc->content)
                            std::cout << "# " << doc->content << std::endl;
                    }
                    continue;
                }
                if (strcmp(nodeName(field), "Field") != 0) {
                    if (debug >= 4)
                        std::cerr << "# unexpected node " <<  nodeName(field) << std::endl;
                    continue;
                }

                const char* fieldName = getProp(field, "Name");
                if (!fieldName) {
                    if (debug >= 4)
                        std::cerr << "# unexpected Field node without field name" << std::endl;
                    continue;
                }

                const char* fieldTypeName = getProp(field, "TypeName");
                if (!fieldName) {
                    if (debug >= 4)
                        std::cerr << "# unexpected field " << fieldName << " without type name" << std::endl;
                    continue;
                }

                if (structSize == 0 &&
                    customDataType.typeKind != UA_DATATYPEKIND_UNION &&
                    strcmp(fieldTypeName, "opc:Bit") == 0) {
                    // Bit fields at the beginning of stuctures are part of
                    // a mask of optional fields.
                    // They are not stored explicitly.
                    customDataType.typeKind = UA_DATATYPEKIND_OPTSTRUCT;
                    const char* length = getProp(field, "Length");
                    if (debug >= 4) {
                        std::cout << "  # " << fieldTypeName
                                  << " " << fieldName;
                        if (length)
                            std::cout << ":" << length;
                        std::cout << " # implicit" << std::endl;
                    }
                    continue;
                }

                UA_DataTypeMember member = {};
                size_t memberTypeIndex = getTypeIndexByName(nsIndex, fieldTypeName);
                if (memberTypeIndex == UnknownType) {
                    // Member type not read yet, will boably be defined later...
                    if (debug >= 4)
                        std::cout << "# unresolved member type " << fieldTypeName
                                  << "\n#------------------------"
                                     "\n# reading the other types first ..."
                                  << std::endl;
                    // read the other types first
                    parseCustomDataTypes(node->next, nsIndex);
                    if (debug >= 4)
                        std::cout << "\n#------------------------"
                                     "\n# returning to " << typeName
                                  << "\n# fixing unresolved member type " << fieldTypeName
                                  << std::endl;
                    memberTypeIndex = getTypeIndexByName(nsIndex, fieldTypeName);
                    if (memberTypeIndex == UnknownType) {
                        if (debug >= 4)
                            std::cerr << "Session " << name
                                      << ": member type " << fieldTypeName
                                      << " of " << typeName << '.' << fieldName
                                      << " still not found." << std::endl;
                        valid = false;
                        break;
                    }
                }
                const UA_DataType *memberType = memberTypeIndex < UA_TYPES_COUNT ?
                    &UA_TYPES[memberTypeIndex] : &customTypes[memberTypeIndex - UA_TYPES_COUNT];

#ifdef UA_DATATYPES_USE_POINTER
                if (memberTypeIndex < UA_TYPES_COUNT) // builtin type
                    member.memberType = memberType;
                else
                    // Remember that memberType pointer to custom types is only valid
                    // until customTypes vector grows!
                    // Abuse memberType pointer to store index instead:
                    // A UA_DataType* never has an odd address, thus
                    // store our index (which has an offset of UA_TYPES_COUNT)
                    // as an odd number ((memberTypeIndex - UA_TYPES_COUNT) << 1 | 1).
                    // The set LSB is our marker for later.
                    member.memberType = reinterpret_cast<const UA_DataType*>
                        (((memberTypeIndex - UA_TYPES_COUNT) << 1) | 1);
                #define memberTypeOf(field) ((reinterpret_cast<size_t>((field).memberType) & 1) ? \
                    &customTypes[reinterpret_cast<size_t>((field).memberType) >> 1] : (field).memberType)
#else
                member.namespaceZero = memberType >= &UA_TYPES[0] && memberType < &UA_TYPES[UA_TYPES_COUNT];
                member.memberTypeIndex = memberType ? memberType->typeIndex : UnknownType;
                #define memberTypeOf(field) ((field).memberTypeIndex == UnknownType ? \
                    nullptr : ((field).namespaceZero ? UA_TYPES : customTypes.data()) + (field).memberTypeIndex)
#endif

                if (structSize == 0 &&
                    customDataType.typeKind == UA_DATATYPEKIND_UNION)
                {
                    // First field of a union must be UInt32 switch field,
                    if (memberTypeIndex != UA_TYPES_UINT32)
                    {
                        if (debug >= 4)
                            std::cerr << "Session " << name
                                      << ": union " << typeName
                                      << " has switch field of unexpected type "
                                      << memberType->typeName
                                      << " instead of Unt32"
                                      << std::endl;
                        valid = false;
                        break;
                    }
                    // It is not added to members but included in padding.
                    structSize = sizeof(UA_UInt32);
                    if (debug >= 4)
                        std::cout << "  # " << memberType->typeName
                                  << " " << fieldName
                                  << "; # in padding"
                                  << std::endl;
                    continue;
                }

                member.memberName = strdup(fieldName);

                const char* lengthFieldName = getProp(field, "LengthField");
                const char* switchFieldName = getProp(field, "SwitchField");

                if (lengthFieldName) {
                    // Fields with length field are (mandatory or optional) arrays.
                    // First remove already added Int32 lengthField from members,
                    // which should be the previous member.
                    // We did not know that it was the length field until now.
                    {
                        if (members.empty() || strcmp(members.back().memberName, lengthFieldName) != 0) {
                            // previous field was not the length field!
                            if (debug >= 4)
                                std::cerr << "Session " << name
                                          << ": struct " << typeName
                                          << " has array field " << fieldName
                                          << " not immediately following its length field " << lengthFieldName
                                          << std::endl;
                            valid = false;
                            break;
                        }
                        UA_DataTypeMember& lengthField = members.back();
                        if (memberTypeOf(lengthField) != &UA_TYPES[UA_TYPES_INT32]) {
                            if (debug >= 4)
                                std::cerr << "Session " << name
                                          << ": struct " << typeName
                                          << " has array " << fieldName
                                          << " with length field " << lengthFieldName
                                          << " of unexpected type "
                                          << (memberTypeOf(lengthField) ? memberTypeOf(lengthField)->typeName : "Unknown")
                                          << " instead of Int32"
                                          << std::endl;
                            valid = false;
                            break;
                        }
                        structSize -= lengthField.padding +
                            (lengthField.isOptional ? sizeof(void*) : memberTypeOf(lengthField)->memSize);
                        if (debug >= 4)
                            std::cout << "  # removed array length field " << memberTypeOf(lengthField)->typeName
                                      << " " << lengthField.memberName
                                      << " memberSize=" << (lengthField.isOptional ? sizeof(void*) : memberTypeOf(lengthField)->memSize)
                                      << " padding=" << static_cast<unsigned int>(lengthField.padding)
                                      << " memSize=" << structSize
                                      << std::endl;
                        free(const_cast<char*>(lengthField.memberName));
                        members.pop_back();
                    }

                    // Arrays are stored as {size_t length; void* data;}.
                    customDataType.pointerFree = false;
                    memberSize = sizeof(size_t) + sizeof(void*);
                    member.isArray = true;
                    if (switchFieldName && customDataType.typeKind != UA_DATATYPEKIND_UNION)
                        member.isOptional = true;
                    if (debug >= 4)
                        std::cout << "  size_t " << fieldName << "_Size;\n  "
                                  << memberType->typeName << "* " << fieldName
                                  << "; # " << (member.isOptional ? "optional" : "mandatory")
                                  << " " << fieldTypeName
                                  << " array" << std::endl;
                }
                else if (switchFieldName && customDataType.typeKind != UA_DATATYPEKIND_UNION) {
                    // Structure fields with switch field are optional.
                    // They are stored as pointers.
                    customDataType.pointerFree = false;
                    memberSize = sizeof(void*);
                    member.isOptional = true;
                    if (debug >= 4)
                        std::cout << "  " << memberType->typeName << "* " << fieldName
                                  << "; # optional " << fieldTypeName
                                  << std::endl;
                }
                else {
                    // Scalars are stored in-place.
                    memberSize = memberType->memSize;
                    customDataType.pointerFree = customDataType.pointerFree && memberType->pointerFree;
                    if (debug >= 4)
                        std::cout << "  " << memberType->typeName
                                  << " " << fieldName
                                  << " # mandatory " << fieldTypeName
                                  << std::endl;
                }

                // Pad to align this member.
                // Primitives are max 8 bytes long (double, void*, int64).
                // Thus, maximal 8 byte alignment is sufficient.
                UA_UInt32 memberAlignment = (memberSize-1) & 7; // actually alignment-1
                if (customDataType.typeKind != UA_DATATYPEKIND_UNION) {
                    // Align this member on top of structure so far.
                    member.padding = memberAlignment & ~(structSize-1);
                    // Total size is the sum of all member sizes including padding.
                    structSize += member.padding + memberSize;
                } else {
                    // For unions padding includes the UInt32 switch field.
                    member.padding = sizeof(UA_UInt32) + (memberAlignment & ~(sizeof(UA_UInt32)-1));
                    // Total size is the maximum of all member sizes including padding.
                    if (member.padding + memberSize > structSize)
                        structSize = member.padding + memberSize;
                }
                // Align structure to largest member alignment.
                if (memberAlignment > structureAlignment)
                    structureAlignment = memberAlignment;
                if (debug >= 4)
                    std::cout << "  # memberSize=" << memberSize
                              << " alignment=" << memberAlignment+1
                              << " padding=" << static_cast<unsigned int>(member.padding)
                              << " memSize=" << structSize
                              << std::endl;

                members.push_back(member);
            }

            if (members.size() > 255) {
                errlogPrintf("OPC UA session %s: ignoring type %s with %zu members "
                             "(open62541 supports max. 255)\n",
                             name.c_str(), typeName, members.size());
                valid = false;
            }

            // Pad structure to align with its largest primitive.
            if (structSize)
                structSize += (structureAlignment & ~(structSize-1));

            if (valid && structSize > UA_UINT16_MAX) {
                errlogPrintf("OPC UA session %s: ignoring type %s with an in-memory size of %zu bytes "
                             "(open62541 supports max. %u)\n",
                             name.c_str(), typeName, structSize, static_cast<unsigned>(UA_UINT16_MAX));
                valid = false;
            }

            if (!valid) // Error bail out: Clean up and ignore invalid types.
            {
                if (debug >= 5)
                    std::cerr << "# cleaning up invalid type " << typeName << std::endl;
                for (auto member: members) {
                    if (debug >= 5)
                        std::cerr << "#  cleaning up member " << member.memberName << std::endl;
                    free(const_cast<char*>(member.memberName));
                }
                members.clear();
                UA_NodeId_clear(&customDataType.binaryEncodingId);
                continue;
            }

            customDataType.memSize = static_cast<UA_UInt32>(structSize);
            if (debug >= 4)
                std::cout << "}; # alignment=" << structureAlignment+1
                          << " memSize=" << structSize
                          << " " << members.size() << " members"
                          << std::endl;

            // Move collected members into customDataType.
            customDataType.membersSize = members.size();
            customDataType.members = static_cast<UA_DataTypeMember*>(malloc(customDataType.membersSize * sizeof(UA_DataTypeMember)));
            if (!customDataType.members) {
                errlogPrintf(
                    "OPC UA Session %s: (parseCustomDataTypes) out of memory\n",
                    name.c_str());
                return;
            }
            memcpy(customDataType.members, members.data(), customDataType.membersSize * sizeof(UA_DataTypeMember));
        }

        if (strcmp(nodeKind, "EnumeratedType") == 0) {
            // Enums are stored as UInt32 index.
            const char* enumSizeStr = getProp(node, "LengthInBits");
            unsigned int enumSize = enumSizeStr ? atoi(enumSizeStr) : 0;
            if (enumSize != 32) {
                if (debug >= 4)
                    std::cerr << "Session " << name
                              << ": enum " << typeName
                              << " has unexpected size of " << enumSize
                              << " bits instead of 32"
                              << std::endl;
                continue;
            }

            customDataType.typeKind = UA_DATATYPEKIND_ENUM;
            customDataType.memSize = sizeof(UA_UInt32);
            customDataType.overlayable = UA_BINARY_OVERLAYABLE_INTEGER;

            if (debug >= 4)
                std::cout << "\nEnum " << typeName
                          << " { # binaryEncodingId: " << customDataType.binaryEncodingId
                          << std::endl;
            EnumChoices enumChoices;
            for (xmlNode* choice = node->children; choice; choice = choice->next) {
                if (choice->type != XML_ELEMENT_NODE)
                    continue;
                if (strcmp(nodeName(choice), "Documentation") == 0) {
                    for (xmlNode* doc = choice->children; doc; doc = doc->next) {
                        if (debug >= 4 && doc->content)
                            std::cout << "# " << doc->content << std::endl;
                    }
                    continue;
                }
                if (strcmp(nodeName(choice), "EnumeratedValue") != 0) {
                    if (debug >= 4)
                        std::cerr << "# unexpected node " << nodeName(choice) << std::endl;
                    continue;
                }
                const char* choiceName = getProp(choice, "Name");
                const char* choiceValue = getProp(choice, "Value");
                if (debug >= 4)
                    std::cout << "  " << choiceValue << " = " << choiceName << ';' << std::endl;
                enumChoices.emplace(atol(choiceValue), choiceName);
            }
            enumTypes.emplace(customDataType.binaryEncodingId, std::move(enumChoices));
            if (debug >= 4)
                std::cout << "};" << std::endl;
        }

        // Update customTypes array for searching type names.
        if (typeName) {
            if (debug >= 5)
                std::cout << "# adding type " << typeName << " to known types" << std::endl;
            UA_NodeId_copy(&customDataType.binaryEncodingId, &customDataType.typeId);
            customDataType.typeName = strdup(typeName);
            customTypes.push_back(customDataType);
        }
    }
}

const EnumChoices*
SessionOpen62541::getEnumChoices(const UA_NodeId* typeId)
{
    Guard G(clientlock);
    if (client && typeId) {
        const UA_DataType* type = UA_Client_findDataType(client, typeId);
        if (type && type->typeKind == UA_DATATYPEKIND_ENUM && customTypeSet)
        {
            auto enumChoices = customTypeSet->enums.find(*typeId);
            if (enumChoices != customTypeSet->enums.end())
                return &enumChoices->second;
        }
    }
    return nullptr;
}

void
SessionOpen62541::showCustomDataTypes(const CustomTypeSet &set, int level) const
{
    for (const auto &type: set.types)
    {
        std::cout << "  " << type.typeName
                  << " : " << typeKindName(type.typeKind);
        if (level >= 1) {
            std::cout << " {";
            if (type.typeKind == UA_DATATYPEKIND_ENUM)
            {
                for (auto it: set.enums.at(type.typeId))
                    std::cout << "\n    " << it.first << " = " << it.second;
            } else
            for (UA_UInt32 i = 0; i < type.membersSize; i++) {
                UA_DataTypeMember member = type.members[i];
                const UA_DataType& memberType =
#ifdef UA_DATATYPES_USE_POINTER
                    *member.memberType;
#else
                    (member.namespaceZero ? UA_TYPES : set.types.data())[member.memberTypeIndex];
#endif
                std::cout << "\n    " << member.memberName << " : " << memberType.typeName;
                if (member.isArray)
                    std::cout << "[]";
                if (member.isOptional)
                    std::cout << " (optional)";
            }
            std::cout << "\n  }";
        }
        std::cout << std::endl;
    }
}
#endif // HAS_XMLPARSER

// callbacks
void
SessionOpen62541::connectionInactive()
{
    UA_Client_getConfig(client)->connectivityCheckInterval = 0;
    errlogPrintf("OPC UA Session %s: server inactive\n", name.c_str());
    markConnectionLoss();
    clearCustomTypeDictionaries();
    return;
}

void
SessionOpen62541::connectionStatusChanged (
    UA_SecureChannelState newChannelState,
    UA_SessionState newSessionState,
    UA_StatusCode newConnectStatus)
{
    connectStatus = newConnectStatus;
    if (UA_STATUS_IS_BAD(newConnectStatus)) {
        if (debug)
            std::cout << "Session " << name
                      << " irrecoverably failed: "
                      << UA_StatusCode_name(connectStatus)
                      << std::endl;
        return;
    }

    if (newChannelState != channelState) {
        if (debug)
            std::cerr << "Session " << name
                      << ": secure channel state changed from "
                      << channelState << " to "
                      << newChannelState
                      << std::endl;
// TODO: What to do for each channelState change?
        switch (newChannelState) {
            case UA_SECURECHANNELSTATE_CLOSED:
                // Deactivated by user or server shut down
                markConnectionLoss();
                registeredItemsNo = 0;
                // Reconnect after losing an established session (independent
                // of autoconnect, which governs failed connection attempts).
                // (sessionState is still the state before this change.)
                // Never after a manual disconnect (opcuaDisconnect): that
                // closes the session before the channel, but don't rely on it.
                if (sessionState == UA_SESSIONSTATE_ACTIVATED && !autoConnectSuspended)
                    reconnectAfterLoss = true;
                if (retryConnect())
                    autoConnector.start();
                break;
            case UA_SECURECHANNELSTATE_OPEN: {
                // Connection to server has been established
                break;
            }
            default: break;
        }
        channelState = newChannelState;
    }

    if (newSessionState != sessionState) {
        if (debug)
            std::cerr << "Session " << name
                      << ": session state changed from "
                      << sessionState << " to "
                      << newSessionState
                      << std::endl;
        // The session may be lost before the channel is closed (e.g. when
        // sending fails): also reconnect in that case, see above.
        if (sessionState == UA_SESSIONSTATE_ACTIVATED && !autoConnectSuspended)
            reconnectAfterLoss = true;
// TODO: What to do for each sessionState change?
        switch (newSessionState) {

            case UA_SESSIONSTATE_ACTIVATED:
            {
                needsInit = true;
                break;
            }

            case UA_SESSIONSTATE_CLOSED:
            case UA_SESSIONSTATE_CLOSING:
            {
                needsInit = false;
                break;
            }

            case UA_SESSIONSTATE_CREATED: {
                if (sessionState == UA_SESSIONSTATE_ACTIVATED)
                    errlogPrintf("OPC UA session %s: disconnected\n", name.c_str());
                needsInit = false;
                clearCustomTypeDictionaries();
                break;
            }

            default: break;
        }
        sessionState = newSessionState;
    }
}

void
SessionOpen62541::readComplete (UA_UInt32 transactionId,
                            UA_ReadResponse* response)
{
    auto init = initialReadOps.find(transactionId);
    if (init != initialReadOps.end()) {
        initialReadsDone(init->second);
        initialReadOps.erase(init);
    }

    auto it = outstandingOps.find(transactionId);
    if (it == outstandingOps.end()) {
        errlogPrintf("OPC UA session %s: (readComplete) received a callback "
                     "with unknown transaction id %u - ignored\n",
                     name.c_str(), transactionId);
    } else if (!UA_STATUS_IS_BAD(response->responseHeader.serviceResult)) {
        if (debug >= 2)
            std::cout << "Session " << name
                      << ": (readComplete) getting data for read service"
                      << " (transaction id " << transactionId
                      << "; data for " << response->resultsSize << " items)"
                      << std::endl;
        // The request contains one (value) or two (type and value) nodes per item
        const size_t noOfItems = (*it->second).size();
        const bool hasTypes = response->resultsSize >= 2 * noOfItems;
        if (response->resultsSize != (hasTypes ? 2 : 1) * noOfItems)
            errlogPrintf("OPC UA session %s: (readComplete) received a callback "
                         "with %llu values for a request containing %llu items\n",
                         name.c_str(),
                         static_cast<long long unsigned>(response->resultsSize),
                         static_cast<long long unsigned>((*it->second).size()));
        UA_UInt32 i = 0;
        for (auto item : (*it->second)) {
            if (i >= response->resultsSize) {
                item->setIncomingEvent(ProcessReason::readFailure);
            } else {
                const UA_DataType* type = nullptr;
                if (hasTypes) {
                    if (!UA_STATUS_IS_BAD(response->results[i].status)) {
                        type = UA_Client_findDataType(client, static_cast<UA_NodeId *>(response->results[i].value.data));
                    }
                    i++;
                }
                if (typeKindOf(type) == UA_DATATYPEKIND_ENUM  &&
                    typeKindOf(response->results[i].value.type) == UA_DATATYPEKIND_INT32) {
                    // Enums arrive as INT32. Tweak the type to what we find in structs for better diagnosics.
                    response->results[i].value.type = type;
                }
                if (debug >= 5) {
                    std::cout << "** Session " << name
                              << ": (readComplete) getting data for item "
                              << item
                              << "\" = " << response->results[i].value
                              << ' ' << UA_StatusCode_name(response->results[i].status)
                              << std::endl;
                }
                ProcessReason reason = ProcessReason::readComplete;
                if (UA_STATUS_IS_BAD(response->results[i].status))
                    reason = ProcessReason::readFailure;
                item->setIncomingData(response->results[i], reason);
                i++;
            }
        }
        outstandingOps.erase(it);
    } else {
        if (debug)
            std::cout << "Session " << name
                      << ": (readComplete) for read service"
                      << " (transaction id " << transactionId
                      << ") failed with status "
                      << UA_StatusCode_name(response->responseHeader.serviceResult)
                      << std::endl;
        for (auto item : (*it->second)) {
            if (debug >= 5) {
                std::cout << "** Session " << name
                          << ": (readComplete) filing read error (no data) for item "
                          << item << std::endl;
            }
            item->setIncomingEvent(ProcessReason::readFailure);
            // Not doing initial write if the read has failed
            item->setState(ConnectionStatus::up);
        }
        outstandingOps.erase(it);
    }
}

void
SessionOpen62541::writeComplete (UA_UInt32 transactionId,
                            UA_WriteResponse* response)
{
    auto it = outstandingOps.find(transactionId);
    if (it == outstandingOps.end()) {
        errlogPrintf("OPC UA session %s: (writeComplete) received a callback "
                     "with unknown transaction id %u - ignored\n",
                     name.c_str(), transactionId);
    } else if (!UA_STATUS_IS_BAD(response->responseHeader.serviceResult)) {
        if (debug >= 2)
            std::cout << "Session " << name
                      << ": (writeComplete) getting results for write service"
                      << " (transaction id " << transactionId
                      << "; results for " << response->resultsSize << " items)" << std::endl;
        UA_UInt32 i = 0;
        for (auto item : (*it->second)) {
            if (debug >= 5) {
                std::cout << "** Session " << name
                          << ": (writeComplete) getting results for item "
                          << item
                          << ' ' << UA_StatusCode_name(response->results[i])
                          << std::endl;
            }
            ProcessReason reason = ProcessReason::writeComplete;
            if (UA_STATUS_IS_BAD(response->results[i]))
                reason = ProcessReason::writeFailure;
            item->setIncomingEvent(reason);
            item->setState(ConnectionStatus::up);
            i++;
        }
        outstandingOps.erase(it);
    } else {
        if (debug)
            std::cout << "Session " << name
                      << ": (writeComplete) for write service"
                      << " (transaction id " << transactionId
                      << ") failed with status "
                      << UA_StatusCode_name(response->responseHeader.serviceResult)
                      << std::endl;
        for (auto item : (*it->second)) {
            if (debug >= 5) {
                std::cout << "** Session " << name
                          << ": (writeComplete) filing write error for item "
                          << item
                          << std::endl;
            }
            item->setIncomingEvent(ProcessReason::writeFailure);
            item->setState(ConnectionStatus::up);
        }
        outstandingOps.erase(it);
    }
}

void
SessionOpen62541::callComplete (UA_UInt32 transactionId,
                                UA_CallResponse* response)
{
    auto it = outstandingOps.find(transactionId);
    if (it == outstandingOps.end()) {
        errlogPrintf("OPC UA session %s: (callComplete) received a callback "
                     "with unknown transaction id %u - ignored\n",
                     name.c_str(), transactionId);
    } else if (!UA_STATUS_IS_BAD(response->responseHeader.serviceResult)) {
        if (debug >= 2)
            std::cout << "Session " << name
                      << ": (callComplete) getting results for call service"
                      << " (transaction id " << transactionId
                      << "; results for " << response->resultsSize << " methods)" << std::endl;
        UA_UInt32 i = 0;
        for (auto item : (*it->second)) {
            auto method = static_cast<MethodOpen62541 *>(item);
            if (i < response->resultsSize)
                method->setCallResult(response->results[i], response->responseHeader.timestamp);
            else
                method->setCallFailure(UA_STATUSCODE_BADUNEXPECTEDERROR);
            i++;
        }
        outstandingOps.erase(it);
    } else {
        if (debug)
            std::cout << "Session " << name
                      << ": (callComplete) for call service"
                      << " (transaction id " << transactionId
                      << ") failed with status "
                      << UA_StatusCode_name(response->responseHeader.serviceResult)
                      << std::endl;
        for (auto item : (*it->second)) {
            static_cast<MethodOpen62541 *>(item)->setCallFailure(response->responseHeader.serviceResult);
        }
        outstandingOps.erase(it);
    }
}

void
SessionOpen62541::showAll (const int level)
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
              << items << " items"
              << std::endl;
    if (level >= 1) {
        for (auto &it : sessions) {
            it.second->show(level-1);
        }
    }
}

SessionOpen62541::~SessionOpen62541 ()
{
    if (client)
        disconnect(); // also deletes client
}

void
SessionOpen62541::initHook (initHookState state)
{
    switch (state) {
    case initHookAfterIocRunning:
    {
        errlogPrintf("OPC UA: Autoconnecting sessions\n");
        for (auto &it : sessions) {
            it.second->markConnectionLoss();
            it.second->initialConnect();
        }
        epicsThreadOnce(&DevOpcua::session_open62541_atexit_once, &DevOpcua::session_open62541_atexit_register, nullptr);
        break;
    }
    default:
        break;
    }
}

void
SessionOpen62541::atExit (void *)
{
    // The EPICS database is still running at this point (Base registers the
    // handler that stops the scan and callback threads during iocInit, i.e.
    // before this one, and atExit handlers run in reverse order).
    // Announce the shutdown first, so that everything the closing sessions and
    // the still processing records produce from now on is discarded quietly.
    announceShutdown();
    errlogPrintf("OPC UA: Disconnecting sessions\n");
    // Stop all reconnects first (waits for running connect attempts,
    // which run the connection handler on the reconnect timer thread)
    for (auto &it : sessions)
        it.second->beginShutdown();
    for (auto &it : sessions) {
        SessionOpen62541 *session = it.second;
        // Wait for a running connection handler to finish
        // (it bails out early as shuttingDown is set)
        { Guard G(session->connectHandlerLock); }
        session->disconnect();
    }
}

void
SessionOpen62541::initializeSession ()
{
    // Setting up the session may take a while - atExit() must wait for it to finish
    Guard G(connectHandlerLock);
    // (Not when manually disconnected while an automatic attempt was running:
    // the waiting disconnect closes the session.)
    if (!client || shuttingDown || autoConnectSuspended) return;
    UA_ClientConfig *config = UA_Client_getConfig(client);
    config->connectivityCheckInterval = 1000; // 1 sec
    reconnectAfterLoss = false;

    std::string token;
    auto type = config->userIdentityToken.content.decoded.type;
    if (type == &UA_TYPES[UA_TYPES_USERNAMEIDENTITYTOKEN])
        token = " (username token)";
    if (type == &UA_TYPES[UA_TYPES_X509IDENTITYTOKEN])
        token = " (certificate token)";
    std::ostringstream buf;
    buf << "OPC UA session " << name << ": connected as '" << securityUserName << "'"
        << token << " with security level " << securityLevel
        << " (mode=" << config->securityMode
        << "; policy=" << securityPolicyString(config->securityPolicyUri) << ")"
        << std::endl;
    errlogPrintf("%s", buf.str().c_str());
    if (config->securityMode == UA_MESSAGESECURITYMODE_NONE) {
        errlogPrintf("OPC UA session %s: WARNING - this session uses *** NO SECURITY ***\n",
                        name.c_str());
    }

    // read some settings from server
    UA_Variant value;
    UA_StatusCode status;
    unsigned int max;

    UA_Variant_init(&value);

    // max nodes per read request
    status = UA_Client_readValueAttribute(client,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERCAPABILITIES_OPERATIONLIMITS_MAXNODESPERREAD)
        , &value);
    if (status == UA_STATUSCODE_GOOD && UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_UINT32]))
        MaxNodesPerRead = *static_cast<UA_UInt32*>(value.data);
    UA_Variant_clear(&value);
    if (MaxNodesPerRead > 0 && readNodesMax > 0)
        max = std::min<unsigned int>(MaxNodesPerRead, readNodesMax);
    else
        max = MaxNodesPerRead + readNodesMax;
    reader.setParams(readItemsMax(max), readTimeoutMin, readTimeoutMax);

    // max nodes per write request
    status = UA_Client_readValueAttribute(client,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERCAPABILITIES_OPERATIONLIMITS_MAXNODESPERWRITE)
        , &value);
    if (status == UA_STATUSCODE_GOOD && UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_UINT32]))
        MaxNodesPerWrite = *static_cast<UA_UInt32*>(value.data);
    UA_Variant_clear(&value);
    if (MaxNodesPerWrite > 0 && writeNodesMax > 0)
        max = std::min<unsigned int>(MaxNodesPerWrite, writeNodesMax);
    else
        max = MaxNodesPerWrite + writeNodesMax;
    if (max != writeNodesMax)
        writer.setParams(max, writeTimeoutMin, writeTimeoutMax);

    // max methods per call request
    status = UA_Client_readValueAttribute(client,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERCAPABILITIES_OPERATIONLIMITS_MAXNODESPERMETHODCALL)
        , &value);
    if (status == UA_STATUSCODE_GOOD && UA_Variant_hasScalarType(&value, &UA_TYPES[UA_TYPES_UINT32]))
        MaxNodesPerMethodCall = *static_cast<UA_UInt32*>(value.data);
    UA_Variant_clear(&value);
    caller.setParams(MaxNodesPerMethodCall);

    // namespaces
    status = UA_Client_readValueAttribute(client,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_NAMESPACEARRAY)
        , &value);
    if (status == UA_STATUSCODE_GOOD && UA_Variant_hasArrayType(&value, &UA_TYPES[UA_TYPES_STRING]))
        updateNamespaceMap(static_cast<UA_String*>(value.data), static_cast<UA_UInt16>(value.arrayLength));
    UA_Variant_clear(&value);

    readCustomTypeDictionaries();
    rebuildNodeIds();
    resolveBrowsePaths();
    registerNodes();
    initializeMethods();
    createAllSubscriptions();
    auto cargo = std::vector<std::shared_ptr<ReadRequest>>();
    cargo.reserve(items.size());
    for (auto it : items) {
        if (!it->isResolved())
            continue;
        it->setState(ConnectionStatus::initialRead);
        cargo.push_back(std::make_shared<ReadRequest>());
        cargo.back()->item = it;
        cargo.back()->initialRead = true;
    }
    if (debug) {
        std::cout << "Session " << name
                  << ": triggering initial read for "
                  << cargo.size() << " of " << items.size() << " items"
                  << std::endl;
    }
    // The worker thread adds the monitored items once the initial
    // reads are done (see addMonitoredItemsAfterInitialRead()).
    // Must not wait for that here: we are holding clientlock,
    // which the reader thread needs to send the requests.
    initialReadOps.clear();
    initialReadsPending = static_cast<unsigned int>(cargo.size());
    monitoredItemsPending = true;
    reader.pushRequest(cargo, menuPriorityHIGH);
}

} // namespace DevOpcua
