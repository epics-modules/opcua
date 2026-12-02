# Basics, Terms and Concepts

## Basics

### What is EPICS?

[https://docs.epics-controls.org/en/latest/guides/EPICS_Intro.html][epics-intro]

[https://epics-controls.org/][epics-web]

### What is OPC UA?

OPC Unified Architecture (OPC UA) is a cross-platform,
open-source,
IEC62541 standard for data exchange from sensors to cloud applications
developed by the [OPC Foundation][opc-foundation].

The OPC UA protocol has become increasingly popular
with vendors of controllers (like PLCs) and sensors
as a very powerful integration tool.
It allows connecting almost any device to almost any SCADA client,
across vendors, with a certification mechanism that ensures compatibility.

OPC UA integrates all functionality of the individual specifications
of the former OPC Classic protocol into one extensible framework,
providing:

* _Functional equivalence_: 
  all COM OPC Classic specifications are mapped to UA

* _Platform independence_:
  from embedded to cloud-based infrastructure

* _Security_:
  encryption, authentication, and auditing

* _Extensibility_:
  ability to add new features without affecting existing applications

* _Information modelling_:
  for defining complex information

OPC UA is designed for exchanging information in an object-oriented manner,
rather than as isolated data points.
This increases the accessibility of plant floor data
by allowing to re-use information stored in a common object.

The [Wikipedia page on OPC UA][opcua-wiki] has a good overview
of its characteristics, history and specification.

The complete [OPC UA specification][opcua-spec] is freely available
on the OPC Foundation web site.

## OPC UA Terms and Concepts

### Node

A _Node_ is a uniquely identified piece of information on the server.
The OPC information model is a mesh network based on nodes.
These nodes are objects holding process data or any kind of meta information,
such as attributes, references, methods, types, ...

### NodeID

A _NodeID_ is an identifier for a node, e.g., for a particular OPC UA item.
A Node ID consists of:

* a namespace index number
* an identifier type
* an identifier.

The identifier can be either a string identifier, consisting of a name string,
or a numerical identifier, consisting of an integer.
Whenever a client requests to either read or write data to an OPC UA item,
it identifies the node by means of its NodeID.

### Item

Within the Data Access part of OPC UA,
an _Item_ is any piece of accessible process data on a server.
It can represent a single data point or a block of structured data.
Elements of structured data can be simple data points
or other structured items.

### Data Element

In the context of this Device Support only
(i.e., not part of the OPC UA specification),
a _Data Element_ is a unique data point belonging to a server-side item.
If that item is of basic or array type, the data element corresponds
to the value of the item.
If the item is of a structured type, the data element corresponds
to one element of the item's structure.

### Namespace

A _Namespace_ is one of multiple server-side scopes for node identifiers,
which the server uses to avoid name clashes.

A namespace is uniquely defined by an URI.
To improve performance, the server keeps a table of the URIs
and the index in that table is used between client and server.
Some namespaces (and their index numbers)
are reserved by the OPC UA specification for the protocol and the server.

### Channel

In OPC UA, a _Channel_ is the low-level transport connection
between a client and a server.
(The OPC UA Device Support module only supports the TCP transport.)
A channel can be secured by running it through SSL to be encrypted,
and/or by signing all messages that are sent through it.

### Session

A _Session_ is a named connection
between an OPC UA client and an OPC UA server,
using the transport provided by the channel.
Typically, there is one session between each client and each server.
While it is possible to have multiple sessions
between a single client/server pair,
this increases resource usage on both ends and is generally not recommended
unless there is a particular justifying reason
(such as making use of parallel processing).

### Subscription

A _Subscription_ is a mechanism within a session
that the client uses to retrieve value updates from a server
without the need to poll regularly.
A client establishes a subscription within a session and adds items to it,
requesting that the server notify the client
whenever data of the _Monitored Items_ within that subscription changes.

When defining a subscription,
the client can specify a _publishing interval_ for the server,
telling it how often it would like to receive updated data.
For each monitored item that is part of a subscription,
the client can also specify its _sampling interval_,
which defines the rate at which the server checks the data source for changes.
If the OPC UA server supports server-side queueing of data samples,
the client can also specify for each monitored item the size of that queue.

### Object

An _Object_ is a node that groups other nodes into a meaningful unit,
e.g., a pump, a valve or a drive.
The nodes that belong to an object are its _components_
(variables, other objects and methods, referenced through `HasComponent`)
and its _properties_ (referenced through `HasProperty`).
Objects are instances of _Object Types_,
which define the components that each instance has.

### Method

A _Method_ is a node that represents a function provided by the server,
similar to a member function of an object in a programming language.
Methods are used for actions and commands that do not map well
to writing individual variables,
e.g., starting a sequence, acknowledging an alarm,
or changing several related parameters in one consistent step.

A method always belongs to an object.
To call a method, a client uses the _Call_ service,
giving both the NodeID of the object
and the NodeID of the method.
Usually, the method is a component of the object it is called on.
A server can also use a single method node for several objects
(e.g., a method defined once on the object type),
in which case the object that the client names in the call
determines which object the method acts on.

A method call is a single request/response transaction:
the client sends the values of the input arguments,
the server executes the method
and returns a status code and the values of the output arguments.
Methods have no value of their own that could be read, written or monitored;
every call is independent of the previous ones.
A server may refuse to execute a method
(e.g., if the user is not allowed to call it),
or return a bad status code if it fails.
The Call service can call several methods in one request.

### Method Arguments

A method has an ordered list of _input arguments_
and an ordered list of _output arguments_.
Each list can be empty.
The server describes them in two properties of the method node,
`InputArguments` and `OutputArguments`.
Each of these holds an array of `Argument` structures with:

* the name of the argument
* its data type (a NodeID of a data type node,
  e.g. `Double`, `String`, or a structured data type)
* its value rank (scalar or array) and array dimensions
* a description.

In the Call service, the argument values are passed by position
(in the order of their definition), not by name.
The server returns a status code for each input argument,
which tells the client which argument was rejected
if the call fails because of invalid input.

Like the values of variables,
arguments can have basic, array or structured data types.

## The OPC UA Device Support

EPICS applications run processes called IOCs,
which interface device data to the EPICS Process Database,
which provides it to the control system through the EPICS network protocols,
Channel Access and pvAccess.

The Device Support layer enables records in the EPICS Process Database
to communicate with different device types.
The OPC UA Device Support is a client of the OPC UA protocol,
which can read, write and monitor variables residing on an OPC UA server.
(The relevant part of the OPC UA specification is called "Data Access".)

If your IOC is built correctly (see [Building an IOC](building-an-ioc)),
the OPC UA Device Support is ready to be used.
You can set up OPC UA sessions and subscriptions from the IOC startup script
through commands in the IOCshell
and link EPICS database records to remote OPC UA variables
through the configuration of your EPICS records.

To support commissioning and troubleshooting, additional IOCshell commands
allow introspection of the Device Support's internal data structures.
The regular EPICS trace and debug modes can be used to investigate
the OPC UA operations at run time.

### Addressing Basic/Array and Structured Types

If an OPC UA item is of basic or array type,
a single EPICS data record connects to it.
That record is configured with the session or subscription to be used,
the nodeID of the item and options that apply to the item level.

If an OPC UA item is of a structured type, a single instance
of the special opcuaItemRecord type represents the complete structure.
Many EPICS data records each connect to a single structure element.
The opcuaItemRecord is configured with all item level configuration.
The single element data records refer to the opcuaItemRecord
and specify the address of the strcuture element they connect to
as well as data element level options.

### Calling Methods

An OPC UA method is represented by an instance
of the special opcuaMethodRecord type.
Processing that record calls the method on the server.
The arguments of the method are accessed like the elements of a structure:
EPICS output records refer to the opcuaMethodRecord
and set the input arguments,
EPICS input records refer to the opcuaMethodRecord
and receive the output arguments.

The records address the arguments by their names.
After connecting, the Device Support reads the argument definitions
from the method's `InputArguments` and `OutputArguments` properties
and maps the names to the argument positions used in the Call service.
The values of the input arguments are kept between calls,
so that a call only needs the records for the changed arguments
to be written first.
The object that the method is called on
is either configured explicitly or discovered automatically
(the object that has the method as a component).
See [EPICS Records for Method Calls](../how-to/record_configuration_method.md)
for the configuration details.

% external links

[epics-intro]: https://docs.epics-controls.org/en/latest/guides/EPICS_Intro.html
[epics-web]: https://epics-controls.org/

[opc-foundation]: https://opcfoundation.org/
[opcua-wiki]: https://en.wikipedia.org/wiki/OPC_Unified_Architecture
[opcua-spec]: https://opcfoundation.org/developer-tools/documents/?type=Specification
