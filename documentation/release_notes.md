<!-- markdownlint-disable MD043 -->

# Release Notes

## Release 0.12.0

Support for the open62541 v1.4 and v1.5 release series,
addressing nodes by browse path, much faster processing of large structures,
a technical preview of OPC UA method calls,
an end-to-end test suite that runs in CI for all client libraries and platforms,
and a large number of fixes, many of them in the OPC UA security area.

### What's New

- Records linked to structure elements are by default only processed
  when the value of their element or the status has changed (#223).
  The new link option `update=always` restores the previous behavior.
  This changes existing behavior, see [Notes for Updating](#notes-for-updating-0-12)
  and [Updating Only Changed Elements](#updating-only-changed-elements).
- Nodes can be identified by a browse path (sequence of BrowseNames)
  instead of a NodeId (#215),
  using the `bn` link option or the info item `opcua:BROWSENAME`,
  see [Identifying Nodes by BrowseName](#identifying-nodes-by-browsename).
- UA SDK: updates of large structures are processed much faster (#194).
  In benchmarks with about 100,000 elements,
  updates were at least 50 times faster than before.
- Timing statistics for the data change callbacks of each subscription,
  shown by `opcuaShow` and reset by
  `opcuaOptions <subscription> resetstats=1`.
- The `cqsize` and `discard` link options can be used for records
  linked to structure elements, setting their client-side queue.
- _Technical preview:_
  Support for calling OPC UA methods through the new `opcuaMethod` record type.
  The input and output arguments of a method
  are accessed through regular records,
  like the elements of a structure (also supporting structured arguments).
  The record type, its fields and link options may still change
  in future releases.
- open62541: support for the v1.4 and v1.5 release series
  (v1.2 and v1.3 are still supported).
  With v1.4 and newer, string records show OPC UA times in UTC
  (e.g., `2026-12-29T16:12:42.507Z`) instead of local time.
- New end-to-end test suite
  (Python/pytest, with a test server based on `asyncua` < 3):
  connection handling, reading and writing of all supported data types,
  arrays, timestamps, BINI behavior, negative tests,
  and OPC UA security (message security modes and policies,
  self-signed and CA-signed certificates, revocation lists,
  user authentication with user name/password and X.509 certificates).
  It runs in CI for open62541 and UA SDK, on Linux and Windows.
- New iocsh command `opcuaShowTypes`
  to list the custom data types (structures and enumerations)
  read from a server (open62541 only).
- `opcuaOptions` shows the current option values
  (all options, or the ones named without a value).
- `opcuaShow`:
  - verbosity levels are consistent:
    each level adds one tier of objects below the matched one
  - items that are not monitored are shown below a `subscription=[none]` line
  - open62541: custom data types moved from the session output
    to `opcuaShowTypes`
  - items shared by several records are shown only once
  - item lines show the number of structure nodes and leafs
    of structured items
  - open62541: subscription lines show the server-side publishing state
- A warning is printed at IOC start when a session cannot connect
  to its server (once; the autoconnector keeps trying silently),
  and a note for sessions with `autoconnect=n`,
  which are not connected at IOC start.
  The connection handling (`autoconnect`, `opcuaConnect`, `opcuaDisconnect`,
  reconnecting after a connection loss) is now documented
  in the iocsh command reference.
- Windows drive letters can be used in iocsh option values without escaping
  (e.g. `sec-id=C:/ioc/credentials`).
- open62541: building with the XML parser (libxml2) is now controlled
  by `OPEN62541_USE_XMLPARSER` (default `YES`).
  Without it, server-defined structures and enumerations are not supported.
- open62541: install scripts for Linux and MSYS2 (`install_open62541.sh`)
  and Windows (`install_open62541.ps1`) in `devOpcuaSup/open62541`
  download, build and install the client library
  and create a matching `CONFIG_SITE.local` (#184, #187).
- New Sphinx-based documentation at
  <https://epics-modules.github.io/opcua>,
  including a reference for the shared library deployment modes.

### Fixed Bugs

- UA SDK: crashes (segfault or double free) with structured data
  when a connection was lost or re-established
  while data was coming in (#142).
- Crash at IOC start when an `opcuaItem` record was linked
  to another `opcuaItem` record (#154).
  Such links are now rejected with an error message.
- Crash when processing (or writing to the `READ`, `WRITE` or `WOC` field of)
  an `opcuaItem` record with an invalid link.
- UA SDK: crash when the connection was lost (again)
  while the subscriptions were being created.
  They are now created after the next reconnect.
- Incoming data and events for a record were queued
  without holding the lock of its record connector.
- Undefined behavior when an update was discarded
  from a client-side queue with a size of 1.
- Crash or hang when exiting the IOC while a session is (re)connecting.
- `opcuaDisconnect` suspends automatic connection attempts
  until the next `opcuaConnect`
  (open62541 reconnected after a few seconds when `autoconnect=y`).
- Read requests contained up to twice as many nodes as allowed
  by the server's limit (open62541) or the `nodes-max` and `read-nodes-max`
  options, as the type and the value are read for each item (#225).
- open62541: a session did not reconnect after the server reported an error
  for the connection, e.g., when rejecting its security token (#225).
- UA SDK: a failed manual connect of a session with `autoconnect=n`
  was retried in the background by the SDK.
- open62541: with `autoconnect=n`, a session did not reconnect
  after the server had been unavailable for more than a few seconds.
  Established sessions now always reconnect after a connection loss
  (as with UA SDK), also when sending a request was the first to fail.
- OPC UA activity is discarded while the IOC is shutting down
  (avoids flooding the callback queues with connection loss events).
- Crash (`epicsTimeStamp has overflow in nano-seconds field`)
  when receiving invalid OPC UA time stamps (e.g., negative values) (#204).
  Time stamps outside the range of EPICS time stamps are saturated:
  earlier times (including the OPC UA null time) are set to the EPICS epoch
  (1990-01-01), later times to the largest EPICS time stamp (in year 2126).
- open62541: all accesses to the client are serialized
  (fixes hangs during startup and crashes at exit).
- open62541: structures with arrays after a padded length field
  had the wrong size;
  invalid access for an array field without length field.
- open62541: custom types that exceed the type description limits
  (255 members, 64 KiB) are rejected with an error message.
- open62541: the revocation lists of trusted CAs are loaded.
- open62541: X.509 user authentication works with v1.4 and newer;
  fixed the check and a leak of the X.509 identity certificate.
- open62541: heap corruption crash with MinGW
  when setting up the PKI, using an X.509 identity certificate,
  or writing string, byte string and union values
  or structure members.
- open62541: use after free (crashes) with structures of custom types
  when data arrived while disconnecting (at IOC exit or `opcuaDisconnect`),
  after reconnecting to a server with changed custom types,
  or when values were still queued for a record (#230).
  The custom type descriptions are now kept as long as data refers to them.
- UA SDK: segfault when reading string arrays on connection loss.
- UA SDK: wrong text length when writing `locale|text` and `ns|name` values.
- UA SDK: selection of the first endpoint in the security setup.
- UA SDK: order of the issuer PKI locations.
- UA SDK: an application built with a different `HOST_OPT` setting
  than the support module loaded both the debug and release SDK libraries
  and crashed with a double free on exit.
  The SDK library variant is now fixed by the support module.
- UA SDK: building with `UASDK_USE_CRYPTO = YES`
  against an SDK without PKI support fails with a clear error message.
- UA SDK: `UaPlatformLayer::cleanup()` is called on exit.
- Build fix for gcc 15.

### Known Issues

- UA SDK: the IOC may hang at exit after the connection was reset
  while requests were outstanding (#236).
- open62541: some structures cannot be read from servers
  with a large number of custom data types,
  as not all of the types are found (#237).
  This was seen with more than 200 types on a Siemens S7-1500.
  Earlier releases are also affected.

(notes-for-updating-0-12)=

### Notes for Updating

- Records linked to structure elements are no longer processed
  for every update of the structure,
  but only when the value of their element or the status has changed.
  For unchanged elements, the time stamp (`TIME` field) is not updated
  and forward links (`FLNK`) are not processed.
  Set `update=always` in the link of records that depend on being processed
  for every update (e.g., heartbeats or watchdogs),
  or in the link of the `opcuaItem` record
  to make it the default for all its element records.
  (open62541 before v1.3 always processes the records for every update.)
- After `opcuaDisconnect`, a session stays disconnected
  until `opcuaConnect` is called, also with `autoconnect=y`.
  A session that loses an established connection
  always reconnects, also with `autoconnect=n`.
- open62541: revocation lists of trusted CAs in the PKI are now used,
  so connections to servers with a revoked certificate are rejected.
- Applications that include `devOpcua.dbd` directly (instead of `opcua.dbd`)
  need to include the new `opcuaMethodRecord.dbd` as well.
- `opcuaShow` output and verbosity levels have changed.
  Check any scripts that parse its output.
- open62541 v1.3 does not build with OpenSSL 4.
  Use OpenSSL 3, or open62541 v1.4 or v1.5.

Updating to release 0.12 (from 0.11) is considered low-risk
for users that only access scalar and array variables.
Users of structured data should check
if any of their records depend on being processed for every update (see above).

Thanks to all contributors,
especially Karl Vestin (ESS) for the updated end-to-end test suite,
Edmund Blomley (KIT) for the open62541 install scripts,
Dirk Zimoch,
Freddie Akeroyd for improving the documentation on creating certificates,
and Han Lee for reporting the use after free at IOC exit (#230).
As always: Please report any unexpected findings in the
[issue tracker](https://github.com/epics-modules/opcua/issues).

**Full Changelog**:
<https://github.com/epics-modules/opcua/compare/v0.11.2...v0.12.0>
