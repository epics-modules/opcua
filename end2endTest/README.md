<!-- markdownlint-disable MD013 -->
<!-- markdownlint-disable MD043 -->

# End-to-End Test Setup - opcua

This directory contains the end-to-end test suite for the EPICS OPCUA module.

## Prerequisites

The OPC UA module must be built and the EPICS environment configured:

```shell
export EPICS_BASE=/path/to/epics/base
export EPICS_HOST_ARCH=$($EPICS_BASE/startup/EpicsHostArch)
```

Required Python version >= 3.11.

Required Python packages:

```shell
python3 -m pip install pytest "asyncua<3" pyepics run-iocsh
```

Build the standalone test IOC:

```shell
make -C end2endTest/ioc
```

## Test Setup

The suite consists of:

* A Python OPC UA test server implemented with `asyncua`
* A standalone EPICS IOC linked directly against the OPC UA module
* Pytest-based end-to-end tests

The OPC UA server is started and stopped automatically by the tests and listens on:

```text
opc.tcp://localhost:4840
```

The server provides variables covering the supported scalar OPC UA types, arrays, timestamps, monitoring, BINI behaviour, writable and read-only nodes, and negative test cases.
It also provides methods (on the object `Methods`) with scalar, string, array and structured arguments, without input or output arguments, and a method that returns a bad status.

For the security tests (`test_security.py`), the server is started with a security configuration
(see `ServerSecurity` in `opcua_test_server.py`):
it offers only secure endpoints (modes `Sign` and `SignAndEncrypt`, policies `Basic256Sha256` and `Aes128_Sha256_RsaOaep`),
trusts only the IOC's client certificate and checks user name/password and X.509 user certificates.
All certificates are created for each test session by `security_certs.py`
(in pytest's temporary directory), together with the IOC's PKI directory structures:
self-signed certificates, and CA-signed certificates issued by a root CA, an intermediate CA
and an unrelated CA (with revocation lists, also revoking the server or client certificate).
For the CA-signed certificates, both the IOC and the server only trust the root CA.
The IOC startup script is generated for each test.

For the multiple-server tests (`test_multi_server.py`), two servers (A and B) listen on
ports 4841 and 4842; the IOC has one session and subscription per server and loads
the records of `ioc/test_multi.db` for each of them (prefixes `A:` and `B:`).
The tests shut servers down and start new server instances on the same port
(fresh address space with initial values, no sessions or subscriptions).
Each server instance publishes its name (e.g. `e2e server A#2` for the second instance of server A)
in the node `Sim.ServerName`, so that the tests can check which server instance the IOC is connected to.

## Tests

The tests cover:

* Connection, disconnection and reconnection
* Reading and writing supported OPC UA datatypes
* Arrays
* Structures of a custom (server-defined) type, also across reconnects,
  `opcuaDisconnect`/`opcuaConnect`, changes of the server's types,
  and with values queued for a record across a reconnect
  (on Linux, these tests set `MALLOC_PERTURB_` and disable glibc's tcache
  to make accesses to freed memory fail)
* OPC UA timestamps
* BINI read, write and ignore behaviour
* Invalid NodeIds and datatype mismatches
* Invalid links of `opcuaItem` and `opcuaMethod` records (records in `ioc/test_bad_links.db`)
* Performance and repeated access
* Method calls (`opcuaMethod` record, records in `ioc/test_methods.db`):
  scalar, string, array and structured arguments, multiple output arguments,
  methods without input or output arguments, argument values kept between calls,
  call-on-change, explicitly configured object, failing calls, unknown methods,
  configuration errors, and calls after a reconnect
* OPC UA security (`test_security.py`):
  * Message security modes `Sign` and `SignAndEncrypt` with different security policies,
    `best` mode, reconnect of a secure session
  * Rejection of connections without security or with a policy the server does not offer
  * Certificate trust: untrusted server certificate (IOC side) and untrusted client certificate (server side)
  * CA-signed server and client certificates: secure session and reconnect with only the root CA trusted,
    server certificate issued by an intermediate CA (chain built from the PKI's issuers list),
    rejection of server certificates from an unknown or only-issuer (not trusted) CA,
    with a missing intermediate CA, or revoked by the CA's CRL,
    and of client certificates from an untrusted CA or revoked
  * User authentication with user name/password and with an X.509 user certificate
    (also with a password-protected private key),
    rejection of wrong credentials and of anonymous access
* Multiple servers (`test_multi_server.py`):
  * Independent sessions: reads, writes, monitored items and periodic reads go to their own server
  * Shutdown of one server: its records go INVALID (writes fail), the other session is not affected
  * Restart of one server, all servers, repeated alternating restarts, and a quick restart
    (before the IOC noticed the shutdown): the IOC connects to the new server instance,
    reads the initial values again (`bini=read`), writes `bini=write` values
    (also values set while the server was down) and gets subscription updates
  * A server that is down when the IOC starts is connected once it comes up
  * The IOC exits cleanly while one or all servers are down

The security tests are skipped if the module was built without crypto support
(`OPEN62541_USE_CRYPTO`/`UASDK_USE_CRYPTO` not set to `YES`).

`run-iocsh` is used to start and stop the standalone IOC.
`asyncua` is used both for the test server and for direct inspection of server-side values.

## Running the Tests

From the repository root:

```shell
make
make -C end2endTest/ioc
pytest -v end2endTest
```

The tests restrict Channel Access to `127.0.0.1` (unless `EPICS_CA_ADDR_LIST` /
`EPICS_CA_AUTO_ADDR_LIST` are already set).

On Windows, the DLLs of EPICS Base and of the OPC UA client library
(and its dependencies) must be found through `PATH`.

To run only the security tests:

```shell
pytest -v end2endTest/test_security.py
```

## References

* [asyncua](https://github.com/FreeOpcUa/opcua-asyncio)
* [pytest](https://docs.pytest.org/en/stable/)
* [run-iocsh](https://e3.pages.ess.eu/run-iocsh/)


