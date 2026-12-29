import asyncio
import logging
import threading
import uuid
from dataclasses import dataclass, field
from datetime import UTC, datetime
from pathlib import Path
from types import TracebackType
from typing import Any, Self

from asyncua import Server, ua
from asyncua.common.callback import CallbackType
from asyncua.common.type_dictionary_builder import DataTypeDictionaryBuilder
from asyncua.common.methods import uamethod
from asyncua.crypto.permission_rules import User, UserRole
from asyncua.crypto.truststore import TrustStore
from asyncua.crypto.validator import CertificateValidator, CertificateValidatorOptions
from asyncua.server.internal_session import SessionState
from asyncua.server.user_managers import UserManager

NS_URI = "http://epics-controls.org/OpcUa"
RAMP_MAX_VALUE = 1000
RAMP_UPDATE_PERIOD_S = 1
CUSTOM_STRUCT_UPDATE_PERIOD_S = 0.1
CUSTOM_STRUCT_NAME = "custom"

# OPC UA DateTime: 100ns ticks since 1601-01-01 00:00 UTC
UA_TICKS_PER_SEC = 10_000_000
UA_TICKS_AT_POSIX_EPOCH = 11_644_473_600 * UA_TICKS_PER_SEC


class RawDateTime(datetime):
    """A datetime that is encoded as an arbitrary (raw) OPC UA DateTime value.

    asyncua clamps DateTime values to the valid OPC UA range when encoding.
    To test the client's handling of invalid time stamps (e.g. negative
    values), the encoder is wrapped to send the raw value instead.
    """

    def __new__(cls, ticks: int) -> Self:  # noqa: D102
        self = super().__new__(cls, 2000, 1, 1, tzinfo=UTC)
        self.ticks = ticks
        return self

    def __copy__(self) -> Self:  # noqa: D105
        return self

    def __deepcopy__(self, memo: dict) -> Self:  # noqa: D105
        return self


_datetime_to_win_epoch = ua.datetime_to_win_epoch


def _raw_datetime_to_win_epoch(dt: datetime) -> int:
    if isinstance(dt, RawDateTime):
        return dt.ticks
    return _datetime_to_win_epoch(dt)


ua.datetime_to_win_epoch = _raw_datetime_to_win_epoch

# Variables with invalid or out-of-range source and server time stamps
# (as DateTime ticks).
# Picoseconds can't be tested: asyncua encodes the DataValue fields
# in the wrong order when picoseconds are set.
INVALID_TIMESTAMPS = {
    # 0001-01-01 00:00:00.1234567 (negative DateTime)
    "Sim.TestTsNegative": -504_911_232_000_000_000 + 1_234_567,
    # OPC UA null DateTime (1601-01-01)
    "Sim.TestTsNull": 0,
    # 1980-01-01 (before the EPICS epoch)
    "Sim.TestTsBefore1990": UA_TICKS_AT_POSIX_EPOCH + 315_532_800 * UA_TICKS_PER_SEC,
    # OPC UA MaxDateTime (after the largest EPICS time stamp)
    "Sim.TestTsMax": 2**63 - 1,
}


@dataclass
class ServerSecurity:
    """Security configuration of the test server.

    Without it, the server only offers an endpoint without security
    and accepts any (anonymous) user.
    """

    certificate: Path  # server application instance certificate (DER)
    private_key: Path  # matching private key (PEM)
    application_uri: str  # must match the URI in the server certificate
    # Offered endpoints (message security mode + security policy)
    policies: list[ua.SecurityPolicyType] = field(default_factory=lambda: [
        ua.SecurityPolicyType.Basic256Sha256_Sign,
        ua.SecurityPolicyType.Basic256Sha256_SignAndEncrypt,
        ua.SecurityPolicyType.Aes128Sha256RsaOaep_Sign,
        ua.SecurityPolicyType.Aes128Sha256RsaOaep_SignAndEncrypt,
    ])
    # Directory with trusted client certificates (or CA certificates)
    # (None: accept any client certificate)
    trusted_clients: Path | None = None
    # Directory with revocation lists (files named *.der or *.pem)
    # checked for client certificates (only used with trusted_clients)
    client_crls: Path | None = None
    # Offered user identity token types
    identity_tokens: list[type] = field(default_factory=lambda: [
        ua.AnonymousIdentityToken, ua.UserNameIdentityToken, ua.X509IdentityToken,
    ])
    # Accepted users: username -> password
    users: dict[str, str] = field(default_factory=dict)
    # Accepted X.509 user certificates: DER encoded certificate -> username
    certificate_users: dict[bytes, str] = field(default_factory=dict)


class E2EUserManager(UserManager):
    """Checks user name/password and X.509 user certificates."""

    def __init__(self, security: ServerSecurity) -> None:  # noqa: D107
        self.security = security

    def get_user(self, iserver: Any, username: str | None = None,
                 password: str | None = None, certificate: Any = None) -> User | None:
        if username is not None:
            if self.security.users.get(username) != password:
                return None
            return User(role=UserRole.User, name=username)
        # asyncua passes the X.509 user certificate for X509IdentityTokens,
        # but the client's application certificate for all other tokens
        name = self.security.certificate_users.get(certificate)
        if name is not None:
            return User(role=UserRole.User, name=name)
        if ua.AnonymousIdentityToken in self.security.identity_tokens:
            return User(role=UserRole.User, name="anonymous")
        return None


def method_argument(name: str, vtype: ua.VariantType | int | ua.NodeId, value_rank: int = -1) -> ua.Argument:
    """Definition of a method argument (vtype: VariantType, numeric ns=0 DataType id, or DataType NodeId)."""
    arg = ua.Argument()
    arg.Name = name
    if isinstance(vtype, ua.NodeId):
        arg.DataType = vtype
    else:
        arg.DataType = ua.NodeId(vtype.value if isinstance(vtype, ua.VariantType) else vtype)
    arg.ValueRank = value_rank
    if value_rank > 0:
        arg.ArrayDimensions = [0] * value_rank
    arg.Description = ua.LocalizedText(name)
    return arg


class OpcuaTestServer(Server):
    def __init__( # noqa: D107
        self,
        endpoint: str = "opc.tcp://0.0.0.0:4840",
        server_name: str = "EPICS OPCUA asyncua test server",
        security: ServerSecurity | None = None,
    ) -> None:
        self.security = security
        self.server_name = server_name
        self.fixed_time = datetime(2020, 1, 1, 12, 0, 0, tzinfo=UTC)

        self.loop = None
        self.thread = None
        self.ready = threading.Event()
        self.exception = None
        self.stop_requested = None
        self.idx = None
        self.custom_struct_node = None
        self.custom_struct_paused = threading.Event()
        self.type_dict_builder = None

        super().__init__()
        self.set_endpoint(endpoint)
        self.set_server_name(server_name)

    def __enter__(self) -> Self: # noqa: D105
        self.ready.clear()
        self.exception = None

        self.thread = threading.Thread(
            target=self._thread_main,
            name="asyncua-test-server",
            daemon=True,
        )
        self.thread.start()

        if not self.ready.wait(timeout=20):
            raise TimeoutError("OPC UA test server did not start within 20 seconds")

        if self.exception is not None:
            exc = self.exception
            self.thread.join(timeout=1)
            raise RuntimeError("OPC UA test server failed to start") from exc

        if not self.thread.is_alive():
            raise RuntimeError("OPC UA test server exited during startup")

        return self


    def __exit__( # noqa: D105
        self,
        exc_type: type[BaseException] | None,
        exc_value: BaseException | None,
        traceback: TracebackType | None,
    ) -> None:
        thread = self.thread

        if self.loop is not None and self.stop_requested is not None:
            self.loop.call_soon_threadsafe(self.stop_requested.set)

        if thread is not None:
            thread.join(timeout=20)

            if thread.is_alive():
                raise RuntimeError("OPC UA test server did not stop within 20 seconds")

        self.thread = None
        self.loop = None
        self.stop_requested = None
        self.ready.clear()

    def running(self) -> bool:
        return (
            self.thread is not None
            and self.thread.is_alive()
            and self.exception is None
        )

    async def _disconnect_clients(self) -> None:
        await self.bserver.stop()
        # Simulate a server restart: also drop all client sessions (and their
        # subscriptions), so that clients have to create new sessions.
        # Otherwise asyncua keeps sessions with subscriptions alive for
        # re-activation on a new connection, which does not work reliably
        # (e.g. its Republish responses do not follow the spec).
        sessions = getattr(self.iserver, "_external_sessions", {})
        for session in list(sessions.values()):
            await session.close_session(delete_subs=True)

    async def _reconnect_clients(self) -> None:
        await self.bserver.start()

    def disconnect_from_clients(self) -> None:
        fut = asyncio.run_coroutine_threadsafe(
            self._disconnect_clients(),
            self.loop,
        )
        return fut.result(timeout=10)

    def reconnect_to_clients(self) -> None:
        fut = asyncio.run_coroutine_threadsafe(
            self._reconnect_clients(),
            self.loop,
        )
        return fut.result(timeout=10)

    def client_sessions(self) -> list[dict[str, Any]]:
        """Security settings and user of all activated client sessions."""
        async def _sessions():
            result = []
            for protocol in list(self.bserver.clients):
                processor = protocol.processor
                session = processor.session if processor is not None else None
                if session is None or session.state != SessionState.Activated:
                    continue
                policy = processor._connection.security_policy
                result.append({
                    "policy": policy.URI.rsplit("#", 1)[-1],
                    "mode": policy.Mode,
                    "user": session.user.name if session.user is not None else None,
                })
            return result

        fut = asyncio.run_coroutine_threadsafe(_sessions(), self.loop)
        return fut.result(timeout=10)

    def limit_nodes_per_read(self, limit: int, announce: bool = True) -> list[int]:
        """Reject client read requests for more than limit nodes.

        With announce, the limit is published as MaxNodesPerRead in the server's
        operation limits. Returns a list that collects the sizes (number of
        nodes) of all read requests from clients.
        Only requests for the test variables (with string identifiers) are
        checked: the UA SDK sends requests of its own (for server capabilities
        and type dictionaries) that do not follow the limits set in the IOC.
        """
        sizes: list[int] = []

        async def _check(event: Any, _service: Any) -> None:
            if not event.is_external:
                return
            nodes = event.request_params.NodesToRead
            if not any(isinstance(n.NodeId.Identifier, str) for n in nodes):
                return
            size = len(nodes)
            sizes.append(size)
            if size > limit:
                raise ua.uaerrors.BadTooManyOperations

        async def _set_limit() -> None:
            if announce:
                node = self.get_node(ua.ObjectIds.Server_ServerCapabilities_OperationLimits_MaxNodesPerRead)
                await node.write_value(ua.Variant(limit, ua.VariantType.UInt32))
            self.iserver.callback_service.addListener(CallbackType.PreRead, _check)

        asyncio.run_coroutine_threadsafe(_set_limit(), self.loop).result(timeout=10)
        return sizes

    async def _setup_security(self) -> None:
        sec = self.security
        await self.set_application_uri(sec.application_uri)
        await self.load_certificate(str(sec.certificate))
        await self.load_private_key(str(sec.private_key))
        self.set_security_policy(sec.policies)
        self.set_identity_tokens(sec.identity_tokens)
        self.iserver.set_user_manager(E2EUserManager(sec))
        if sec.trusted_clients is not None:
            trust_store = TrustStore([sec.trusted_clients],
                                     [] if sec.client_crls is None else [sec.client_crls])
            await trust_store.load()
            self.set_certificate_validator(CertificateValidator(
                CertificateValidatorOptions.TRUSTED_VALIDATION
                | CertificateValidatorOptions.PEER_CLIENT,
                trust_store))

    async def _ramp_loop(self) -> None:
        ramp_node = self.get_node(f"ns={self.idx};s=Sim.TestRamp")
        count = 0

        while True:
            count = 0 if count >= RAMP_MAX_VALUE else count + 1

            await ramp_node.write_value(ua.Variant(float(count), ua.VariantType.Double))

            await asyncio.sleep(RAMP_UPDATE_PERIOD_S)

    async def _add_methods(self) -> None:
        """Methods for the method call tests (on object Methods)."""
        idx = self.idx
        obj = await self.nodes.objects.add_object(ua.NodeId("Methods", idx, ua.NodeIdType.String), "Methods")
        counter = await obj.add_variable(ua.NodeId("Methods.Counter", idx, ua.NodeIdType.String),
                                         "Counter", ua.Variant(0, ua.VariantType.Int32))
        double = ua.VariantType.Double

        @uamethod
        def multiply(parent, a, b):
            return ua.Variant(a * b, double)

        @uamethod
        def divide(parent, a, b):
            if b == 0:
                return ua.StatusCode(ua.StatusCodes.BadInvalidArgument)
            return ua.Variant(a / b, double)

        @uamethod
        def concat(parent, first, second):
            result = first + second
            return (ua.Variant(result, ua.VariantType.String),
                    ua.Variant(len(result), ua.VariantType.UInt32))

        @uamethod
        def sum_array(parent, values):
            values = values or []
            return (ua.Variant(float(sum(values)), double),
                    ua.Variant(len(values), ua.VariantType.Int32))

        @uamethod
        def scale_range(parent, rng, factor):
            scaled = ua.Range(Low=rng.Low * factor, High=rng.High * factor)
            return ua.Variant(scaled, ua.VariantType.ExtensionObject)

        @uamethod
        def make_custom(parent, count, factor):
            result = self._custom_struct_value(count)
            result.Value = count * factor
            return ua.Variant(result, ua.VariantType.ExtensionObject)

        @uamethod
        async def set_counter(parent, value):
            await counter.write_value(ua.Variant(value, ua.VariantType.Int32))

        @uamethod
        async def increment_counter(parent):
            value = await counter.read_value() + 1
            await counter.write_value(ua.Variant(value, ua.VariantType.Int32))
            return ua.Variant(value, ua.VariantType.Int32)

        methods = [
            ("Multiply", multiply,
             [method_argument("a", double), method_argument("b", double)],
             [method_argument("product", double)]),
            ("Divide", divide,
             [method_argument("a", double), method_argument("b", double)],
             [method_argument("quotient", double)]),
            ("Concat", concat,
             [method_argument("first", ua.VariantType.String),
              method_argument("second", ua.VariantType.String)],
             [method_argument("result", ua.VariantType.String),
              method_argument("length", ua.VariantType.UInt32)]),
            ("SumArray", sum_array,
             [method_argument("values", double, 1)],
             [method_argument("sum", double), method_argument("count", ua.VariantType.Int32)]),
            ("ScaleRange", scale_range,
             [method_argument("range", ua.ObjectIds.Range), method_argument("factor", double)],
             [method_argument("scaled", ua.ObjectIds.Range)]),
            ("MakeCustom", make_custom,
             [method_argument("count", ua.VariantType.Int32), method_argument("factor", double)],
             [method_argument("result", self.custom_struct_type)]),
            ("SetCounter", set_counter,
             [method_argument("value", ua.VariantType.Int32)],
             []),
            ("IncrementCounter", increment_counter,
             [],
             [method_argument("value", ua.VariantType.Int32)]),
        ]
        for name, func, inputs, outputs in methods:
            await obj.add_method(ua.NodeId(f"Methods.{name}", idx, ua.NodeIdType.String),
                                 name, func, inputs, outputs)

    def _thread_main(self) -> None:
        try:
            self.loop = asyncio.new_event_loop()
            asyncio.set_event_loop(self.loop)
            self.loop.run_until_complete(self._run_server())
        except Exception as exc:  # noqa: BLE001 - propagate server thread failures to __enter__
            self.exception = exc
            self.ready.set()
        finally:
            if self.loop is not None:
                self.loop.close()

    def read_server_value(self, nodeid: str) -> Any:
        async def _read():
            return await self.get_node(nodeid).read_value()

        fut = asyncio.run_coroutine_threadsafe(_read(), self.loop)
        return fut.result(timeout=10)

    def write_server_value(self, nodeid: str, value: Any) -> None:
        async def _write():
            node = self.get_node(nodeid)

            current = await node.read_data_value()
            variant_type = current.Value.VariantType

            await node.write_value(ua.Variant(value, variant_type))

        fut = asyncio.run_coroutine_threadsafe(_write(), self.loop)
        return fut.result(timeout=10)

    async def _run_server(self) -> None:
        logging.basicConfig(level=logging.INFO)
        self.stop_requested = asyncio.Event()
        await self.init()
        if self.security is not None:
            await self._setup_security()

        self.set_force_server_timestamp(False)
        self.idx = await self.register_namespace(NS_URI)
        sim = await self.nodes.objects.add_object(self.idx, "Sim")

        eu = ua.EUInformation()
        eu.NamespaceUri = "http://epics-controls.org/OpcUa"
        eu.UnitId = 42
        eu.DisplayName = ua.LocalizedText("Test struct variable")
        eu.Description = ua.LocalizedText("Test struct description")

        variable_nodes = [
            ("Sim.TestRamp", sim, ua.Variant(0.0, ua.VariantType.Double), False, False),
            (
                "Sim.TestVarBool",
                sim,
                ua.Variant(True, ua.VariantType.Boolean),
                True,
                False,
            ),
            ("Sim.TestVarByte", sim, ua.Variant(255, ua.VariantType.Byte), True, False),
            (
                "Sim.TestVarInt16",
                sim,
                ua.Variant(-32768, ua.VariantType.Int16),
                True,
                False,
            ),
            (
                "Sim.TestVarUInt16",
                sim,
                ua.Variant(65535, ua.VariantType.UInt16),
                True,
                False,
            ),
            (
                "Sim.TestVarSByte",
                sim,
                ua.Variant(-128, ua.VariantType.SByte),
                True,
                False,
            ),
            (
                "Sim.TestVarDouble",
                sim,
                ua.Variant(1.0000000000000002, ua.VariantType.Double),
                True,
                False,
            ),
            (
                "Sim.TestVarFloat",
                sim,
                ua.Variant(-0.0625, ua.VariantType.Float),
                True,
                False,
            ),
            (
                "Sim.TestVarInt32",
                sim,
                ua.Variant(-2147483648, ua.VariantType.Int32),
                True,
                False,
            ),
            (
                "Sim.TestVarInt64",
                sim,
                ua.Variant(-9223372036854775805, ua.VariantType.Int64),
                True,
                False,
            ),
            (
                "Sim.TestVarString",
                sim,
                ua.Variant("TestString01", ua.VariantType.String),
                True,
                False,
            ),
            (
                "Sim.TestVarUInt32",
                sim,
                ua.Variant(4294967295, ua.VariantType.UInt32),
                True,
                False,
            ),
            (
                "Sim.TestVarUInt64",
                sim,
                ua.Variant(9223372036854775809, ua.VariantType.UInt64),
                True,
                False,
            ),
            (
                "Sim.VarCheckInt16NoMonitor",
                sim,
                ua.Variant(-5, ua.VariantType.Int16),
                False,
                False,
            ),
            (
                "Sim.VarCheckInt16Monitor",
                sim,
                ua.Variant(-11, ua.VariantType.Int16),
                False,
                False,
            ),
            (
                "Sim.VarCheckInt16NoBini",
                sim,
                ua.Variant(112, ua.VariantType.Int16),
                False,
                False,
            ),
            (
                "Sim.VarCheckInt16WriteBini",
                sim,
                ua.Variant(-71, ua.VariantType.Int16),
                True,
                False,
            ),
            (
                "Sim.TestVarInt16NoWrite",
                sim,
                ua.Variant(32, ua.VariantType.Int16),
                False,
                False,
            ),
            (
                "Sim.TestVarUInt64Array",
                sim,
                ua.Variant([3, 9, 12], ua.VariantType.UInt64),
                False,
                False,
            ),
            (
                "Sim.TestStaticTimestamp",
                sim,
                ua.Variant(42.0, ua.VariantType.Double),
                False,
                True,
            ),
            (
                "Sim.TestVarEUInformation",
                sim,
                ua.Variant(eu, ua.VariantType.ExtensionObject),
                False,
                False,
            ),
            (
                "Sim.TestVarDateTime",
                sim,
                ua.Variant(datetime(2020, 1, 1, 12, 34, 56, 789000, tzinfo=UTC), ua.VariantType.DateTime),
                False,
                False,
            ),
            (
                "Sim.TestVarGuid",
                sim,
                ua.Variant(uuid.UUID("00000001-0002-0003-0405-060708090a0b"), ua.VariantType.Guid),
                False,
                False,
            ),
            (
                "Sim.TestVarNodeId",
                sim,
                ua.Variant(ua.NodeId('"DB"."var"', self.idx), ua.VariantType.NodeId),
                False,
                False,
            ),
            # Identifies the server instance (for tests with multiple servers)
            (
                "Sim.ServerName",
                sim,
                ua.Variant(self.server_name, ua.VariantType.String),
                False,
                False,
            ),
            (
                "Sim.LastPVLiveCheck",
                sim,
                ua.Variant(42, ua.VariantType.UInt32),
                True,
                False,
            ),
        ]

        for name, parent, value, writable, fixed_time in variable_nodes:
            node_id = ua.NodeId(name, self.idx, ua.NodeIdType.String)
            var = await parent.add_variable(node_id, name, value)
            if writable:
                await var.set_writable()
            if fixed_time:
                await var.write_value(
                    ua.DataValue(
                        Value=value,
                        StatusCode=ua.StatusCode(ua.StatusCodes.Good),
                        SourceTimestamp=self.fixed_time,
                        ServerTimestamp=self.fixed_time,
                    )
                )

        for name, ticks in INVALID_TIMESTAMPS.items():
            node_id = ua.NodeId(name, self.idx, ua.NodeIdType.String)
            value = ua.Variant(42.0, ua.VariantType.Double)
            var = await sim.add_variable(node_id, name, value)
            await var.write_value(
                ua.DataValue(
                    Value=value,
                    StatusCode=ua.StatusCode(ua.StatusCodes.Good),
                    SourceTimestamp=RawDateTime(ticks),
                    ServerTimestamp=RawDateTime(ticks),
                )
            )

        # Nodes for browse path tests: numeric node ids, identified by BrowseName
        browse = await self.nodes.objects.add_object(
            ua.NodeId("BrowseTest", self.idx, ua.NodeIdType.String), f"{self.idx}:BrowseTest")
        unique = await browse.add_variable(
            ua.NodeId(5001, self.idx), f"{self.idx}:Unique", ua.Variant(4711, ua.VariantType.Int32))
        await unique.set_writable()
        await browse.add_variable(
            ua.NodeId(5002, self.idx), f"{self.idx}:Long Name With Spaces/Slash",
            ua.Variant(-42, ua.VariantType.Int32))
        sub = await browse.add_object(ua.NodeId(5003, self.idx), f"{self.idx}:Sub")
        await sub.add_variable(
            ua.NodeId(5004, self.idx), f"{self.idx}:Deep", ua.Variant(3.5, ua.VariantType.Double))
        # Two children with the same BrowseName: not unique
        await browse.add_variable(
            ua.NodeId(5005, self.idx), f"{self.idx}:Dup", ua.Variant(1, ua.VariantType.Int32))
        await browse.add_variable(
            ua.NodeId(5006, self.idx), f"{self.idx}:Dup", ua.Variant(2, ua.VariantType.Int32))

        await self._add_custom_struct()
        await self._add_methods()

        async with self:
            tasks = [
                asyncio.create_task(self._ramp_loop()),
                asyncio.create_task(self._custom_struct_loop()),
            ]

            try:
                self.ready.set()
                await self.stop_requested.wait()
            finally:
                for task in tasks:
                    task.cancel()
                for task in tasks:
                    try:
                        await task
                    except asyncio.CancelledError:
                        pass

    async def _add_custom_struct(self) -> None:
        """Add a variable of a custom (server-defined) structure type.

        The type is described in an OPC Binary type dictionary
        that the client reads at connect.
        """
        builder = DataTypeDictionaryBuilder(self, self.idx, NS_URI, "TestDictionary")
        await builder.init()
        self.type_dict_builder = builder
        inner = await builder.create_data_type("TestInner")
        inner.add_field("Code", ua.VariantType.Int32)
        inner.add_field("Label", ua.VariantType.String)
        struct = await builder.create_data_type("TestStruct")
        struct.add_field("Count", ua.VariantType.Int32)
        struct.add_field("Value", ua.VariantType.Double)
        struct.add_field("Name", ua.VariantType.String)
        struct.add_field("Inner", inner)
        await builder.set_dict_byte_string()
        await self.load_type_definitions()

        name = "Sim.TestVarCustomStruct"
        self.custom_struct_type = struct.data_type
        self.custom_struct_node = await self.nodes.objects.add_variable(
            ua.NodeId(name, self.idx), name, self._custom_struct_value(0), datatype=struct.data_type)

    async def _add_custom_type(self, name: str) -> None:
        struct = await self.type_dict_builder.create_data_type(name)
        struct.add_field("Number", ua.VariantType.Int32)
        await self.type_dict_builder.set_dict_byte_string()

    def add_custom_type(self, name: str) -> None:
        """Add another custom structure type to the type dictionary.

        Simulates a change of the server's types (e.g. a new PLC program);
        clients see it after reconnecting.
        """
        fut = asyncio.run_coroutine_threadsafe(self._add_custom_type(name), self.loop)
        return fut.result(timeout=10)

    @staticmethod
    def _custom_struct_value(count: int) -> Any:
        value = ua.TestStruct()
        value.Count = count
        value.Value = count / 2
        value.Name = CUSTOM_STRUCT_NAME
        value.Inner = ua.TestInner()
        value.Inner.Code = count
        value.Inner.Label = CUSTOM_STRUCT_NAME
        return value

    def pause_custom_struct(self, paused: bool = True) -> None:
        """Pause (or resume) the periodic updates of the custom structure."""
        if paused:
            self.custom_struct_paused.set()
        else:
            self.custom_struct_paused.clear()

    def write_custom_struct(self, count: int) -> None:
        """Write the custom structure once (e.g. while the updates are paused)."""
        fut = asyncio.run_coroutine_threadsafe(
            self.custom_struct_node.write_value(self._custom_struct_value(count)), self.loop)
        return fut.result(timeout=10)

    async def _custom_struct_loop(self) -> None:
        """Update the custom structure frequently, so that data arrives while the client disconnects."""
        count = 0
        while True:
            if not self.custom_struct_paused.is_set():
                count = 0 if count >= RAMP_MAX_VALUE else count + 1
                await self.custom_struct_node.write_value(self._custom_struct_value(count))
            await asyncio.sleep(CUSTOM_STRUCT_UPDATE_PERIOD_S)
