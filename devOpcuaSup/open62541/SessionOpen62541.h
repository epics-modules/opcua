/*************************************************************************\
* Copyright (c) 2018-2023 ITER Organization.
* This module is distributed subject to a Software License Agreement found
* in file LICENSE that is included with this distribution.
\*************************************************************************/

/*
 *  Author: Dirk Zimoch <dirk.zimoch@psi.ch>
 *
 *  based on the UaSdk implementation by Ralph Lange <ralph.lange@gmx.de>
 */

#ifndef DEVOPCUA_SESSIONOPEN62541_H
#define DEVOPCUA_SESSIONOPEN62541_H

#include "OpcuaRegistry.h"
#include "RequestQueueBatcher.h"
#include "Session.h"

#include <epicsMutex.h>
#include <epicsTypes.h>
#include <epicsThread.h>
#include <initHooks.h>

#include <open62541/client.h>
#include <Item.h>
#include <DataElement.h>

#ifndef UA_BUILTIN_TYPES_COUNT
// Newer open62541 since version 1.3 uses type pointer
#define UA_DATATYPES_USE_POINTER
// Older open62541 uses type index
#endif

#ifdef HAS_XMLPARSER
#include <libxml/tree.h>
#endif

#include <string>
#include <ostream>
#include <vector>
#include <set>
#include <map>
#include <unordered_map>
#include <memory>

namespace std {

/* Allow UA_NodeId as key */
template<>
struct hash<UA_NodeId>
{
    inline std::size_t operator()(const UA_NodeId& nodeId) const noexcept
    {
        return UA_NodeId_hash(&nodeId);
    }
};

template<>
struct equal_to<UA_NodeId>
{
    inline bool operator()(const UA_NodeId& nodeId1, const UA_NodeId& nodeId2) const noexcept
    {
        return UA_NodeId_equal(&nodeId1, &nodeId2);
    }
};

}

namespace DevOpcua {

class SubscriptionOpen62541;
class ItemOpen62541;
class MethodOpen62541;
struct WriteRequest;
struct ReadRequest;
struct CallRequest;

#ifdef HAS_XMLPARSER
/**
 * @brief Set of custom data type descriptions read from a server.
 *
 * Data decoded with these types refers to the descriptions.
 * Everything that holds such data (cached values, queued updates,
 * write requests) shares the ownership of the set it was decoded with,
 * so that a set is freed only when no data refers to it anymore.
 */
struct CustomTypeSet {
    std::vector<UA_DataType> types;                       /**< type descriptions */
    std::unordered_map<UA_NodeId, EnumChoices> enums;     /**< choices of the enum types */
    UA_DataTypeArray *array = nullptr;                    /**< types array for the client config */
    CustomTypeSet() = default;
    CustomTypeSet(const CustomTypeSet &) = delete;
    CustomTypeSet &operator=(const CustomTypeSet &) = delete;
    ~CustomTypeSet();
    /** @brief Free the resources of type descriptions and clear the vector */
    static void freeTypes(std::vector<UA_DataType> &types);
};
#endif

/**
 * @brief Enum for the requested security mode
 */
enum RequestedSecurityMode { Best, None, Sign, SignAndEncrypt };

// print some UA types

inline std::ostream& operator << (std::ostream& os, const UA_String& ua_string)
{
    // ua_string.data is not terminated!
    return os.write(reinterpret_cast<const char*>(ua_string.data), ua_string.length);
}

inline std::ostream& operator << (std::ostream& os, const UA_LocalizedText& ua_localizedText)
{
    if (ua_localizedText.locale.length) os << '[' << ua_localizedText.locale << ']';
    return os << '"' << ua_localizedText.text << '"';
}

inline std::ostream& operator << (std::ostream& os, const UA_QualifiedName& ua_qualifiedName)
{
    if (ua_qualifiedName.namespaceIndex)
        os << "ns" << ua_qualifiedName.namespaceIndex << ':';
    return os << '"' << ua_qualifiedName.name << '"';
}

/**
 * @brief Print a value as human readable string.
 *
 * Wrapper for UA_print() with the same output format for all versions of
 * open62541, i.e. local time for DateTime values before v1.4, and
 * no quotes around single values (e.g. DateTime, Guid, NodeId) since v1.4.
 *
 * @param data  pointer to the value
 * @param type  data type of the value
 * @param[out] output  resulting string (to be cleared by the caller)
 */
void printValue(const void *data, const UA_DataType *type, UA_String *output);

std::ostream& operator << (std::ostream& os, const UA_NodeId& ua_nodeId);

std::ostream& operator << (std::ostream& os, const UA_Variant &ua_variant);

const char* typeKindName(int typeKind);

// Open62541 has no ClientSecurityInfo structure
// Make our own for convenience
struct ClientSecurityInfo {
    UA_ByteString serverCertificate;
    UA_ByteString clientCertificate;
    UA_ByteString privateKey;
    UA_ExtensionObject userIdentityToken;
    UA_ByteString identityPrivateKey;   // private key for a certificate identity token (DER)
    UA_String securityPolicyUri;
    UA_MessageSecurityMode securityMode;
    ClientSecurityInfo () {
        serverCertificate = UA_STRING_NULL;
        clientCertificate = UA_STRING_NULL;
        privateKey = UA_STRING_NULL;
        userIdentityToken = {};
        identityPrivateKey = UA_STRING_NULL;
        securityPolicyUri = UA_STRING_NULL;
        securityMode = UA_MESSAGESECURITYMODE_NONE;
    }
    ~ClientSecurityInfo () {
        UA_ExtensionObject_clear(&userIdentityToken);
        UA_ByteString_clear(&identityPrivateKey);
        UA_ByteString_clear(&privateKey);
        UA_ByteString_clear(&clientCertificate);
        UA_ByteString_clear(&serverCertificate);
        UA_String_clear(&securityPolicyUri);
    }
};

/**
 * @brief The SessionOpen62541 implementation of an open62541 client session.
 *
 * See DevOpcua::Session
 *
 * The connect call establishes and maintains a Session with a Server.
 * After a successful connect, the connection is monitored by the low level driver.
 * Connection status changes are reported through the callback
 * SessionOpen62541::connectionStatusChanged.
 *
 * The disconnect call disconnects the Session, deleting all Subscriptions
 * and freeing all related resources on both server and client.
 */

class SessionOpen62541
        : public Session
        , public RequestConsumer<WriteRequest>
        , public RequestConsumer<ReadRequest>
        , public RequestConsumer<CallRequest>
        , public epicsThreadRunable
{
    // Cannot copy a Session
    SessionOpen62541(const SessionOpen62541 &) = delete;
    SessionOpen62541 &operator=(const SessionOpen62541 &) = delete;

    friend class SubscriptionOpen62541;
    friend class SessionOpen62541TestAccess; // unit tests: access to the custom type handling

public:
    /**
     * @brief Create an OPC UA session.
     *
     * @param name               session name (used in EPICS record configuration)
     * @param serverUrl          OPC UA server URL
     */
    SessionOpen62541(const std::string &name, const std::string &serverUrl);
    ~SessionOpen62541() override;

    /**
     * @brief Connect session. See DevOpcua::Session::connect
     * @return long status (0 = OK)
     */
    virtual long connect(bool manual=true) override;

    /**
     * @brief Disconnect session. See DevOpcua::Session::disconnect
     * @return long status (0 = OK)
     */
    virtual long disconnect() override;

    /**
     * @brief Return connection status. See DevOpcua::Session::isConnected
     * @return
     */
    virtual bool isConnected() const override;

    /**
     * @brief Print configuration and status. See DevOpcua::Session::show
     * @param level
     */
    virtual void show(const int level) const override;

    /**
     * @brief Print the custom data types. See DevOpcua::Session::showTypes
     * @param level
     */
    virtual void showTypes(const int level) const override;

    /**
     * @brief Do a discovery and show the available endpoints.
     */
    virtual void showSecurity() override;

    /**
     * @brief Get session name. See DevOpcua::Session::getName
     * @return session name
     */
    virtual const std::string & getName() const override;

    /**
     * @brief Get pointer to enumChoices if typeId refers to enum type, else nullptr
     */
#ifdef HAS_XMLPARSER
    const EnumChoices* getEnumChoices(const UA_NodeId* typeId);
#else
    const EnumChoices* getEnumChoices(const UA_NodeId*) { return nullptr; }
#endif

    /**
     * @brief Get the custom data type descriptions currently used for decoding.
     *
     * Data decoded now refers to these descriptions; holding the returned
     * pointer keeps them alive (also after the session has dropped them).
     *
     * @return shared pointer to the current custom types (nullptr if none)
     */
#ifdef HAS_XMLPARSER
    std::shared_ptr<const void> getCustomTypes();
#else
    std::shared_ptr<const void> getCustomTypes() { return nullptr; }
#endif

    /**
     * @brief Request a beginRead service for an item
     *
     * @param item  item to request beginRead for
     */
    void requestRead(ItemOpen62541 &item);

    /**
     * @brief Request a beginWrite service for an item
     *
     * @param item  item to request beginWrite for
     */
    void requestWrite(ItemOpen62541 &item);

    /**
     * @brief Request a method call.
     *
     * @param method  method to call
     */
    void requestCall(MethodOpen62541 &method);

    /**
     * @brief Create all subscriptions related to this session.
     */
    void createAllSubscriptions();

    /**
     * @brief Delete all subscriptions related to this session on the server.
     *
     * Must be called (with the session still active) before the session is
     * closed: the server would otherwise be left with publish requests of a
     * subscription whose session has just gone away, and log an error for
     * each of them.
     */
    void deleteAllSubscriptions();

    /**
     * @brief Add all monitored items to subscriptions related to this session.
     */
    void addAllMonitoredItems();

    /**
     * @brief Add the monitored items once all initial reads are done.
     *
     * Called by the worker thread (holding clientlock) between iterations.
     * After a (re)connect, the monitored items must only be created after
     * the initial read of all items has completed.
     */
    void addMonitoredItemsAfterInitialRead();

    /**
     * @brief Account for completed (or failed) initial reads.
     *
     * Caller must hold clientlock.
     *
     * @param n  number of initial reads that are done
     */
    void initialReadsDone(unsigned int n);

    /**
     * @brief Print configuration and status of all sessions on stdout.
     *
     * The verbosity level controls the amount of information:
     * 0 = one summary
     * 1 = one line per session
     * 2 = one session line, then one line per subscription
     *
     * @param level  verbosity level
     */
    static void showAll(const int level);

    /**
     * @brief Find a session by name.
     *
     * @param name  session name to search for
     *
     * @return  pointer to session, nullptr if not found
     */
    static SessionOpen62541 *
    find(const std::string &name)
    {
        return sessions.find(name);
    }

    static std::set<Session *>
    glob(const std::string &pattern)
    {
        return sessions.glob<Session>(pattern);
    }

    /**
     * @brief Set an option for the session. See DevOpcua::Session::setOption
     */
    virtual void setOption(const std::string &name, const std::string &value) override;

    /**
     * @brief Print the current value of an option. See DevOpcua::Session::showOption
     */
    virtual void showOption(const std::string &name) const override;

    /**
     * @brief Add namespace index mapping (local). See DevOpcua::Session::addNamespaceMapping
     */
    virtual void addNamespaceMapping(const unsigned short nsIndex, const std::string &uri) override;

    unsigned int noOfSubscriptions() const { return static_cast<unsigned int>(subscriptions.size()); }
    unsigned int noOfItems() const { return static_cast<unsigned int>(items.size()); }

    /**
     * @brief Add an item to the session.
     *
     * @param item  item to add
     */
    void addItemOpen62541(ItemOpen62541 *item);

    /**
     * @brief Remove an item from the session.
     *
     * @param item  item to remove
     */
    void removeItemOpen62541(ItemOpen62541 *item);

    void addMethodOpen62541(MethodOpen62541 *method);

    void removeMethodOpen62541(MethodOpen62541 *method);

    /**
     * @brief Map namespace index (local -> server)
     *
     * @param nsIndex  local namespace index
     *
     * @return server-side namespace index
     */
    UA_UInt16 mapNamespaceIndex(const UA_UInt16 nsIndex) const;

    /**
     * @brief EPICS IOC Database initHook function.
     *
     * Hook function called when the EPICS IOC is being initialized.
     * Connects all sessions with autoConnect=true.
     *
     * @param state  initialization state
     */
    static void initHook(initHookState state);

    /**
     * @brief EPICS IOC Database atExit function.
     *
     * Hook function called when the EPICS IOC is exiting.
     * Disconnects all sessions.
     */
    static void atExit(void *);

    // Get a new (unique per session) transaction id
    UA_UInt32 getTransactionId();

    // Open62541 session callbacks
    void connectionInactive();

    void connectionStatusChanged(
            UA_SecureChannelState channelState,
            UA_SessionState sessionState,
            UA_StatusCode connectStatus);

    void readComplete(
            UA_UInt32 transactionId,
            UA_ReadResponse* response);

    void  writeComplete(
            UA_UInt32 transactionId,
            UA_WriteResponse* response);

    void callComplete(
            UA_UInt32 transactionId,
            UA_CallResponse* response);

    // RequestConsumer<> interfaces
    virtual void processRequests(std::vector<std::shared_ptr<WriteRequest>> &batch) override;
    virtual void processRequests(std::vector<std::shared_ptr<ReadRequest>> &batch) override;
    virtual void processRequests(std::vector<std::shared_ptr<CallRequest>> &batch) override;

    /**
     * @brief Setup ClientSecurityInfo object from PKI store locations and cert files
     */
    static void setupClientSecurityInfo(ClientSecurityInfo &securityInfo,
                                        const std::string *sessionName = nullptr,
                                        const int debug = 0);

private:
    /**
     * @brief Register all nodes that are configured to be registered.
     */
    void registerNodes();

    /**
     * @brief Rebuild nodeIds for all nodes that were registered.
     */
    void rebuildNodeIds();

    void initializeMethods();

    /**
     * @brief Resolve the browse paths of all items configured through a browse path.
     *
     * Uses the TranslateBrowsePathsToNodeIds service. A browse path must resolve to
     * exactly one node, else an error is printed and the item is left unconnected
     * (its records are set to INVALID).
     */
    void resolveBrowsePaths();

    /**
     * @brief Rebuild the namespace index map from the server's array.
     */
    void updateNamespaceMap(const UA_String *nsArray, UA_UInt16 nsCount);

    enum ConnectResult { fatal = -1, ok = 0
                         , cantConnect
                         , noMatchingEndpoint
                       };
    const char* connectResultString (const ConnectResult result);

    /**
     * @brief Mark connection loss: clear request queues and process records.
     */
    void markConnectionLoss();

    /**
     * @brief Read user/pass or cert/key/pass credentials from credentials file.
     */
    void setupIdentity();

    /**
     * @brief Set up security.
     *
     * Discovers the endpoints and finds the one matching the user configuration.
     * Verifies the presented server certificate.
     *
     * @returns status (0 = OK)
     */
    ConnectResult setupSecurity();

    /**
     * @brief Asynchronous worker thread body.
     */
    virtual void run() override;

    /**
     * @brief Initialize session after successful activation.
     */
    void initializeSession();

    // Wrapper for Session::securityPolicyString to match argument type
    static std::string securityPolicyString(const UA_String& policy)
    {
        return Session::securityPolicyString(
            std::string(reinterpret_cast<const char*>(policy.data), policy.length));
    }

    static Registry<SessionOpen62541> sessions;                   /**< session management */

    const std::string serverURL;                                  /**< server URL */
    std::map<std::string, SubscriptionOpen62541*> subscriptions;  /**< subscriptions on this session */
    std::vector<ItemOpen62541 *> items;                           /**< items on this session */
    std::vector<MethodOpen62541 *> methods;                       /**< methods on this session */
    UA_UInt32 registeredItemsNo;                                  /**< number of registered items */
    std::map<std::string, UA_UInt16> namespaceMap;                /**< local namespace map (URI->index) */
    std::map<UA_UInt16, UA_UInt16> nsIndexMap;                    /**< namespace index map (local->server-side) */

    ClientSecurityInfo securityInfo;                              /**< security metadata */
    unsigned int securityLevel;                                   /**< actual security level */
    RequestedSecurityMode reqSecurityMode;                        /**< requested security mode */
    std::string reqSecurityPolicyUri;                             /**< requested security policy */

    int transactionId;                                            /**< next transaction id */
    /** itemOpen62541 vectors of outstanding read or write operations, indexed by transaction id */
    std::map<UA_UInt32, std::unique_ptr<std::vector<ItemOpen62541 *>>> outstandingOps;
    /** number of initial reads in outstanding read operations, indexed by transaction id */
    std::map<UA_UInt32, unsigned int> initialReadOps;

    RequestQueueBatcher<WriteRequest> writer;                     /**< batcher for write requests */
    unsigned int writeNodesMax;                                   /**< max number of nodes per write request */
    unsigned int writeTimeoutMin;                                 /**< timeout after write request batch of 1 node [ms] */
    unsigned int writeTimeoutMax;                                 /**< timeout after write request of NodesMax nodes [ms] */
    RequestQueueBatcher<ReadRequest> reader;                      /**< batcher for read requests */
    unsigned int readNodesMax;                                    /**< max number of nodes per read request */
    unsigned int readTimeoutMin;                                  /**< timeout after read request batch of 1 node [ms] */
    unsigned int readTimeoutMax;                                  /**< timeout after read request batch of NodesMax nodes [ms] */
    RequestQueueBatcher<CallRequest> caller;                      /**< batcher for method call requests */

    /** open62541 interfaces */
    UA_Client *client;                                            /**< low level handle for this session */
    mutable epicsMutex clientlock;                                /**< lock for client implementation */
    epicsMutex connectHandlerLock;                                /**< held while setting up a (re)connected session */
    UA_SecureChannelState channelState;                           /**< status for this session */
    UA_SessionState sessionState;                                 /**< status for this session */
    UA_StatusCode connectStatus;                                  /**< status for this session */
    bool needsInit;                                               /**< initialization needed after activation */
    unsigned int MaxNodesPerRead;                                 /**< server max number of nodes per write request */
    unsigned int MaxNodesPerWrite;                                /**< server max number of nodes per write request */
    unsigned int MaxNodesPerMethodCall;                           /**< server max number of methods per call request */
    epicsThread *workerThread;                                    /**< Asynchronous worker thread */
    unsigned int initialReadsPending;                             /**< initial reads not done yet (clientlock) */
    bool monitoredItemsPending;                                   /**< monitored items to be added (clientlock) */

#ifdef HAS_XMLPARSER
    /** open62541 type dictionary handling */
    std::shared_ptr<CustomTypeSet> customTypeSet;                 /**< current custom types (clientlock) */
    // Used while reading the types, then moved into customTypeSet
    std::vector<UA_DataType> customTypes;                         /**< descriptions of custom (non-standard) OPC-UA types */
    std::map<std::string, UA_NodeId> binaryTypeIds;               /**< server defined binary ids of custom types */
    std::unordered_map<UA_NodeId, EnumChoices> enumTypes;         /**< all the enum definitions from the server */
    void readCustomTypeDictionaries();                            /**< read custom types from the server */
    void clearCustomTypeDictionaries();                           /**< clear old custom types */
    void parseCustomDataTypes(xmlNode* node, UA_UInt16 nsIndex);  /**< parse XML representation of custom types */
    size_t getTypeIndexByName(UA_UInt16 nsIndex, const char* typeName);
    UA_StatusCode typeSystemIteratorCallback(const UA_NodeId& dictNodeId);
    UA_StatusCode enumIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId);
    UA_StatusCode enumChoiceIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId, EnumChoices& enumChoices);
    UA_StatusCode dictIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId);
    UA_StatusCode typeIteratorCallback(const UA_NodeId& childId, const UA_NodeId& referenceTypeId, const UA_QualifiedName& typeName);
    void showCustomDataTypes(const CustomTypeSet &set, int level) const;
#endif
};

} // namespace DevOpcua

#endif // DEVOPCUA_SESSIONOPEN62541_H
