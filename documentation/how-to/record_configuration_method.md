# EPICS Records for Method Calls

:::{versionadded} 0.12
The `opcuaMethod` record type and support for calling OPC UA methods.
:::

:::{important}
Method support is a _technical preview_ in release 0.12.
The record type, its fields and link options may still change
in future releases, without keeping backward compatibility.
Please try it and report your findings in the
[issue tracker](https://github.com/epics-modules/opcua/issues).
:::

This guide shows how to configure EPICS records
for calling methods on the OPC UA server.
This is achieved using the `opcuaMethod` record type
in combination with regular EPICS records.

The `opcuaMethod` record represents an OPC UA method.
Processing it calls the method on the server.
The input and output arguments of the method
are accessed through regular EPICS records,
one for each argument (or element of a structured argument).
This works the same way as accessing the elements of structured data
through an `opcuaItem` record
(see [EPICS Records for Structured Data](record_configuration_structure.md)).

## Creating the `opcuaMethod` Record

### INP Link Field Format for the `opcuaMethod` Record

`@<session_name> ns=<namespace_index>;<identifier_type>=<identifier>
[<option>=<value>...]`

* `<session_name>`:
  Name of the OPC UA Session.
  (A subscription name may be used as well;
  only its session is used.)
* `<namespace_index>`:
  Numerical namespace index.
* `<identifier_type>`:
  `s` for string identifier, `i` for numerical identifier.
* `<identifier>`:
  The string or numerical ID of the OPC UA Method node.

### Available Options

:::{list-table}
:header-rows: 1

* - Option
  - Default
  - Description
* - `objs`
  -
  - String identifier of the object to call the method on
* - `obji`
  -
  - Numerical identifier of the object to call the method on
* - `objns`
  - `ns`
  - Namespace index of the object to call the method on
    [defaults to the namespace index of the method]
* - `timestamp`
  - `server`
  - Source of timestamp: `server`/`source`
    (the UA SDK does not provide the server time of a method call)
:::

In OPC UA, a method is always called on an object.
The object can be configured in two ways:

* through the link options `objs` or `obji` (and `objns`), or
* through the `OBJ` field of the `opcuaMethod` record,
  using the OPC UA NodeId text format
  `[ns=<namespace_index>;]s=<identifier>` or
  `[ns=<namespace_index>;]i=<identifier>`
  (without `ns=`, the namespace index of the method is used).

If the object is configured through link options,
the `OBJ` field is set accordingly at initialization
(overriding a value set in the database, with a warning).
The `OBJ` field cannot be changed at runtime.

If the object is not configured, it is discovered automatically:
the object that has the method as a component
(through a `HasComponent` reference) is used.
If the method is a component of more than one object
(e.g., a method shared by multiple objects),
the object must be configured explicitly.

### `opcuaMethod` Record Configuration

```
record(opcuaMethod, "$(P)PUMP:START") {
    field(DTYP, "OPCUA")
    field(INP, "@SESS ns=3;s=Pump1.Start")
    field(WOC, "manual")
}
```

* `@SESS`:
  The session name.
* `ns=3;s=Pump1.Start`:
  Points to the OPC UA Method.
  The object (`Pump1`, if the method is one of its components)
  is discovered automatically.
* `OBJ` (not set in this example) configures the object
  to call the method on, e.g. `ns=3;s=Pump1`.
* `WOC` controls the calling behavior
  when input arguments are changed.
  `manual` (default)
  requires explicit processing of the record to call the method.
  `immediate`
  processes the record (calls the method)
  as soon as an input argument changes.

Processing the record calls the method
with the current values of all input arguments.
When the call has completed, the record
processes its forward link (`FLNK`).

The `STATCODE` and `STATTEXT` fields show the OPC UA status
of the most recent call.
If the call fails (bad status),
the record is set to `WRITE` / `INVALID` alarm,
and the records connected to output arguments
are set to `READ` / `INVALID` alarm.
If the session is not connected, or if the method cannot be used
(e.g., because it does not exist on the server),
processing the record sets it to `COMM` / `INVALID` alarm.

After a (re)connect, the definitions of the input and output arguments
are read from the `InputArguments` and `OutputArguments` properties
of the method.
`opcuaShow` with a verbosity of 1 or higher shows the arguments
with their data types.

## Linking Argument Records to `opcuaMethod`

The arguments of the method are accessed by regular records:

* *Output records* (e.g., `ao`, `bo`, `longout`, `stringout`, `aao`)
  set the *input arguments* of the method.
  Writing to such a record only changes the value of the argument;
  the method is called when the `opcuaMethod` record is processed.
  The values of the input arguments are kept for subsequent calls.
  Input arguments without a record (or whose record has never been written)
  are sent with a default value (zero or empty).
* *Input records* (e.g., `ai`, `bi`, `longin`, `stringin`, `waveform`)
  receive the *output arguments* of the method.
  These records are processed when a call has completed
  (independent of their `SCAN` setting).

### INP/OUT Link Field Format for Arguments

`@<opcuaMethod_record_name> element=<argument_name>[.<element>...]
[<option>=<value>...]`

* `<opcuaMethod_record_name>`:
  The name of the `opcuaMethod` record.
* `element=<argument_name>`:
  The name of the method argument (as in the method's argument definition).
  For arguments of a structured data type,
  append the path to the element inside the structure,
  using `.` as a hierarchy separator
  (like for elements of an `opcuaItem` record).

### Available Options

:::{list-table}
:header-rows: 1

* - Option
  - Default
  - Description
* - `element`
  -
  - Name of the argument, optionally followed by the path to an element
    inside a structured argument [`.` = hierarchy separator; required]
* - `timestamp`
  - `server`
  - Source of timestamp: `server`/`source`
:::

### Example

A method `Multiply` with two input arguments `a` and `b`
and an output argument `product`,
called whenever the second input argument is written:

```
record(opcuaMethod, "$(P)CALC:MULTIPLY") {
    field(DTYP, "OPCUA")
    field(INP, "@SESS ns=2;s=Methods.Multiply")
}

record(ao, "$(P)CALC:A") {
    field(DTYP, "OPCUA")
    field(OUT, "@$(P)CALC:MULTIPLY element=a")
}

record(ao, "$(P)CALC:B") {
    field(DTYP, "OPCUA")
    field(OUT, "@$(P)CALC:MULTIPLY element=b")
    field(FLNK, "$(P)CALC:MULTIPLY")
}

record(ai, "$(P)CALC:PRODUCT") {
    field(DTYP, "OPCUA")
    field(INP, "@$(P)CALC:MULTIPLY element=product")
}
```

For a structured argument, e.g., an argument `range`
of the OPC UA standard type `Range` (with elements `Low` and `High`):

```
record(ao, "$(P)RANGE:LOW") {
    field(DTYP, "OPCUA")
    field(OUT, "@$(P)SCALE element=range.Low")
}
```

:::{note}
The data types of the arguments must be concrete data types.
Arguments of an abstract data type (e.g., `BaseDataType` or `Number`)
cannot be set, as the data type to send is not known.
:::
