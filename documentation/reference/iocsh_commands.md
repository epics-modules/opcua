(iocsh-command-reference)=
# iocShell Command Reference

:::{versionadded} 0.9
The unified `opcuaSession`, `opcuaSubscription`, and `opcuaOptions` commands
are replacing the older `opcuaCreate...` commands.
:::

## Session Management

(iocsh-opcuasession)=
### Command `opcuaSession`

Configures a new OPC UA session.

```
opcuaSession <name> <serverURL> [<options>]
```

* `name`:
  Unique name for the session.
* `serverURL`:
  Server endpoint (e.g., `opc.tcp://localhost:4840`).
* `options`:
  Key-value pairs (e.g., `autoconnect=n` or `debug=1`).

### Commands `opcuaConnect` / `opcuaDisconnect`

Manually connect or disconnect sessions matching a glob pattern.

```
opcuaConnect <pattern>
opcuaDisconnect <pattern>
```

* `pattern`:
  Session name glob pattern.

`opcuaDisconnect` also suspends automatic connection attempts
(see the `autoconnect` option), until the next `opcuaConnect`.
If the connection attempt of `opcuaConnect` fails,
sessions using the option `autoconnect=y` keep trying to connect.

(connection-handling)=
#### Connection handling

* At IOC start (after `iocInit`), all sessions with `autoconnect=y` connect.
  If that initial attempt fails, a warning is printed (once)
  and the session keeps trying periodically in the background,
  without printing further messages.
  Sessions with `autoconnect=n` are not connected:
  a note is printed, and they have to be connected with `opcuaConnect`
  (which may be part of the startup script, after `iocInit`).
* With `autoconnect=n`, a failed connection attempt is not retried.
* After the connection to the server has been lost
  (e.g., when the server is restarted or unreachable for a while),
  the session keeps trying to reconnect until it succeeds,
  *independent of* the `autoconnect` option
  (also if an `opcuaConnect` fails while the session is reconnecting).
  The records connected to the session are set to `INVALID` alarm severity
  until the session has reconnected.
* After `opcuaDisconnect`, the session stays disconnected
  until it is connected with `opcuaConnect`.

### Command `opcuaMapNamespace`

:::{versionadded} 0.8
Maps a numerical namespace index used in the database to a URI on the server.
:::

```
opcuaMapNamespace <session> <index> <URI>
```

* `session`:
  Name of the session.
* `index`:
  Namespace index locally used.
* `URI`:
  URI in the server's namespace table to map `index` to.

On the wire, namespaces are always integers.
A few are reserved well-known namespaces for OPC UA or the server itself.
The other namespaces are assigned by the server.
Every namespace has a unique URI, which the server adds to a "namespace array".
The number of a namespace (used on the wire)
is the index of its URI in the server's namespace array.

If a server assigns numbers dynamically, the `opcuaMapNamespace` command
allows to map a namespace number used in the IOC's databases
to its URI on the server.

:::{hint}
In your session `OPC1`,
you want to connect to a device
that is dynamically mapped in the OPC UA server.
You know that the namespace URI is "urn:MyCompany:UaServer:node3".

To connect, use an arbitrary namespace index in your databases, e.g. `42`.
Then call

```
opcuaMapNamespace OPC1 42 urn:MyCompany:UaServer:node3
```

The IOC will download the server's namespace array
and replace namespace index `42` in your records
with the correct index for the specified URI.
:::

## Subscription Management

(iocsh-opcuasubscription)=
### Command `opcuaSubscription`

Configures a new subscription and binds it to an existing session.

```
opcuaSubscription <name> <session> <publishing_interval> [<options>]
```

* `name`:
  Unique name for the subscription.
* `session`:
  Name of the session that this subscription is added to.
* `publishing_interval`:
  Publishing interval for the subscription [ms].
* `options`:
  Key-value pairs (e.g., `priority=50` or `debug=1`).

## Setting Options

### Command `opcuaOptions`

Sets or shows options for existing sessions or subscriptions matching a pattern.

```
opcuaOptions <pattern> [<options>]
```

* `pattern`:
  Session or Subscription name glob pattern.
* `options`:
  Key-value pairs (e.g., `autoconnect=n` or `debug=1`) to set options,
  or option names (e.g., `debug`) to show their current values.
  Both forms can be mixed and are processed in order.
  Without `options`, the current values of all options are shown.

In all commands, options are separated by spaces or colons
(e.g., `debug=1:autoconnect=n`).
A colon in a value must be escaped with a backslash,
except for Windows drive letters
(e.g., `sec-id=C:/ioc/credentials` works as expected).

Example:

```
epics> opcuaOptions OPC1 nodes-max=100 nodes-max
session=OPC1 nodes-max=100
epics> opcuaOptions OPC1
session=OPC1 options:
  debug              0
  autoconnect        y
  ...
```

### Table of Session Options

:::{list-table}
:header-rows: 1

* - Name
  - Function
* - *General*
  -
* - `debug`
  - Verbosity level of debugging [default: `0` = off]
* - `autoconnect`
  - Connect at IOC start and retry failed connection attempts [`y`/`n`; default: `y`]\
    (see {ref}`connection handling <connection-handling>`)
* - *Batch and Throttle*
  -
* - `nodes-max`
  - Maximum number of nodes used in any low-level service call\
    (client will split larger requests into multiple batches)
* - `read-nodes-max`
  - Maximum number of nodes per read service call\
    (client will split larger read requests into multiple batches;\
    each item uses two nodes, as its type and value are read)
* - `read-timeout-min`
  - Timeout (holdoff period) after read service call [ms]\
    (used for minimal one node request if read-timeout-max is set)
* - `read-timeout-max`
  - Timeout (holdoff period) after read service call\
    with maximum number of nodes [ms]
* - `write-nodes-max`
  - Maximum number of nodes per write service call\
    (client will split larger write requests into multiple batches)
* - `write-timeout-min`
  - Timeout (holdoff period) after write service call [ms]\
    (used for minimal one node request if write-timeout-max is set)
* - `write-timeout-max`
  - Timeout (holdoff period) after write service call\
    with maximum number of nodes [ms]
* - *Security*
  -
* - `sec-mode`
  - Requested security mode [`Best`/`None`/`Sign`/`SignAndEncrypt`;\
    default: `Best`; must use `None` for running with no security]
* - `sec-policy`
  - Requested security policy [default: use best available]
* - `sec-id`
  - Set file to read identity credentials from
:::

### Table of Subscription Options

:::{list-table}
:header-rows: 1

* - Name
  - Function
* - `debug`
  - Verbosity level of debugging [default: 0 = off]
* - `priority`
  - Priority of the subscription [0..255; default: 0 = lowest]
* - `resetstats`
  - Resets the data change callback statistics (any value)
:::

## OPC UA Security Management

:::{note}
To connect without security,
you have to explicitly set the option `sec-mode=None`
for the session.
:::

### Command `opcuaClientCertificate`

Sets the client's own certificate and private key.

```
opcuaClientCertificate <public_key> <private_key>
```

* `public_key`:
  Path to the file containing the certificate (public key).
* `private_key`:
  Path to the file containing the private key.

### Command `opcuaSetupPKI`

Sets the location of the PKI certificate store,
where certificates and revocation lists are stored.

```
opcuaSetupPKI <PKI_location>
opcuaSetupPKI <server_certs> <server_revocation_lists> <issuer_certs> <issuer_revocation_lists>
```

* `PKI location`:
  Path to the standard PKI directory structure.
* `server_certs`:
  Path to the location of trusted server certificates.
* `server_revocation_lists`:
  Path to the location of server revocation lists.
* `issuer_certs`:
  Path to the location of trusted issuer certificates.
* `issuer_revocation_lists`:
  Path to the location of issuer revocation lists.

### Command `opcuaSaveRejected`

Sets the location where rejected server certificates are saved.

```
opcuaSaveRejected <rejected_cert_location>
```

* `rejected_cert_location`:
  Path to the location for saving rejected server certificates.

### Command `opcuaShowSecurity`

Shows discovered endpoints and security details for a session
or (without argument) show security related information for the IOC.

```
opcuaShowSecurity <session>
opcuaShowSecurity
```

* `session`:
  Name of the session to show security info for.

## Inspection and Debugging

### Command `opcuaShow`

Shows details for sessions, subscriptions, or records.

```
opcuaShow <pattern>, [<verbosity>]
```

* `pattern`:
  Session, subscription, or record name glob pattern.
  Sessions are tried first, then subscriptions, then records.
* `verbosity`:
  Sets amount of printed information [default: `0` = one line].

Each verbosity level adds one more tier of objects
below the one that the pattern matched:

| verbosity | session                                  | subscription        | record (item)       |
|-----------|------------------------------------------|---------------------|---------------------|
| `0`       | session line                             | subscription line   | item line           |
| `1`       | + namespace mapping, subscription lines  | + item lines        | + data element tree |
| `2`       | + item lines                             | + data element tree |                     |
| `3`       | + data element tree                      |                     |                     |

On a session, items that are not monitored (not in any subscription)
are listed below a `subscription=[none]` line.
An item that is shared by several records is shown only once.

#### Reading the output

Each object is printed as one line of `name=value` pairs.
Where a value is negotiated with the server,
the line shows the actual (revised) value,
followed by the requested (configured) value in parentheses,
e.g. `interval=1000(500)`.
A `?` means that the actual value is not known
(e.g., the session is not connected).

Session line (selection):

* `url`, `sec-mode`, `sec-policy`:
  server URL, actual (and requested) security mode and policy.
* connection state:
  `status` (UA SDK) or
  `connect status`, `sessionState`, `channelState` (open62541).
* `batch` (UA SDK) or `batch r/w` (open62541):
  maximum number of nodes per service call
  as announced by the server (and as configured).
* `items`, `registered`, `subscriptions`:
  number of items, of items registered with the server, and of subscriptions.
* `reader`, `writer`:
  batcher settings `<nodes-max>/<timeout-min>-<timeout-max>ms`.

Subscription line (selection):

* `interval`, `prio`:
  actual (and requested) publishing interval and priority.
* `enable`:
  publishing state on the server (`y`/`n`, `?` if not created on the server),
  followed by the state requested by the IOC (`Y`/`N`).

Item line (selection):

* `ns=...;i=...`/`ns=...;s=...`:
  the node ID; a mapped namespace index is shown as `<server>(<local>)`.
* `record`, `context`:
  the record and `<subscription>@<session>` of the item.
* `state`, `status`:
  connection state of the record connector
  and the last OPC UA status code received.
* `sampling`, `qsize`:
  actual (and requested) sampling interval and server-side queue size.
* `deadband`, `cqsize`, `discard`, `timestamp`, `bini`, `output`, `monitor`:
  the link options.
* `registered`:
  the registered node ID or `-` (and whether registering was requested).
* `dataNodes`, `dataLeafs`:
  number of structure nodes and leaf elements of a structured item
  (not shown for scalars and arrays).

The subscription line includes timing statistics
of the data change callbacks,
i.e., the time spent pushing the data of the items
into the data elements and records, in the client library's callback thread:

```
subscription=SUB session=SESS interval=100(100) prio=0(0) enable=y(Y) debug=0 items=1 callbacks=3 notifications=6 avgMs=102.000 maxMs=300.000 lastMs=4.000 overInterval=1 slowestItemMs=300.000(ns=2;s=item)
```

* `callbacks`, `notifications`: number of callbacks and of data notifications (items) in them
* `avgMs`, `maxMs`, `lastMs`: average, maximum and latest duration of a callback [ms]
* `overInterval`: number of callbacks that took longer than the publishing interval
* `slowestItemMs`: longest time for a single item [ms], with that item's node id in brackets
  (shown once an item has been received)

Reset the statistics with `opcuaOptions <subscription> resetstats=1`.

The UA SDK calls back once for all items of a publish response.
open62541 calls back once per item; these calls are summed up and counted as one
callback per iteration of the session's worker thread (which normally processes
one publish response), so that the numbers of both client libraries compare.
As open62541 does not tell where a publish response ends,
publish responses that are processed in the same iteration
(e.g., after a delay, or while another thread waits for a synchronous service call)
are counted as one callback with the sum of their durations,
which may also be counted in `overInterval`.

### Command `opcuaShowTypes`

Shows the custom data types (structures and enumerations)
that a session has read from the server's type dictionaries.

```
opcuaShowTypes <pattern>, [<verbosity>]
```

* `pattern`:
  Session name glob pattern.
* `verbosity`:
  `0` (default) prints one line per type,
  `1` adds the structure members or enumeration choices.

This is supported by the open62541 client library only
(which needs to be built with XML parser support).
The UA SDK client library does not provide an API to list the type definitions.

## Deprecated Commands

The following commands are still available
(most of them print a deprecation warning when used),
but will be removed with release 1.0.
Please update your startup scripts.

:::{list-table}
:header-rows: 1

* - Deprecated
  - Replacement
* - `opcuaCreateSession`
  - `opcuaSession`
* - `opcuaCreateSubscription`
  - `opcuaSubscription`
* - `opcuaSetOption <session> <name> <value>`
  - `opcuaOptions <session> <name>=<value>`
* - `opcuaDebugSession <session> <level>`
  - `opcuaOptions <session> debug=<level>`
* - `opcuaDebugSubscription <subscription> <level>`
  - `opcuaOptions <subscription> debug=<level>`
* - `opcuaShowSession`, `opcuaShowSubscription`, `opcuaShowData`
  - `opcuaShow`
:::

The session option `batch-nodes` is deprecated as well;
use `nodes-max` instead.
