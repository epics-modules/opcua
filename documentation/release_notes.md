<!-- markdownlint-disable MD043 -->

# Release Notes

## Release 0.12.0 (unreleased - draft)

Support for the open62541 v1.4 and v1.5 release series,
an end-to-end test suite that runs in CI for all client libraries and platforms,
and a large number of fixes, most of them in the OPC UA security area.

### What's New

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
- New end-to-end test suite
  (Python/pytest, with an `asyncua` based test server):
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
- New Sphinx-based documentation at
  <https://epics-modules.github.io/opcua>,
  including a reference for the shared library deployment modes.

### Fixed Bugs

- Crash or hang when exiting the IOC while a session is (re)connecting.
- `opcuaDisconnect` suspends automatic connection attempts
  until the next `opcuaConnect`
  (open62541 reconnected after a few seconds when `autoconnect=y`).
- UA SDK: a failed manual connect of a session with `autoconnect=n`
  was retried in the background by the SDK.
- open62541: with `autoconnect=n`, a session did not reconnect
  after the server had been unavailable for more than a few seconds.
  Established sessions now always reconnect after a connection loss
  (as with UA SDK).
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
  when setting up the PKI or using an X.509 identity certificate.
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

### Notes for Updating

- Applications that include `devOpcua.dbd` directly (instead of `opcua.dbd`)
  need to include the new `opcuaMethodRecord.dbd` as well.
- `opcuaShow` output and verbosity levels have changed.
  Check any scripts that parse its output.
- open62541 v1.3 does not build with OpenSSL 4.
  Use OpenSSL 3, or open62541 v1.4 or v1.5.

Updating to release 0.12 (from 0.11) is considered low-risk for all users.

Thanks to all contributors,
especially Karl Vestin (ESS) for the updated end-to-end test suite,
and Dirk Zimoch.
As always: Please report any unexpected findings in the
[issue tracker](https://github.com/epics-modules/opcua/issues).

**Full Changelog**:
<https://github.com/epics-modules/opcua/compare/v0.11.2...v0.12.0>
