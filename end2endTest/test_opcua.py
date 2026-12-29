import contextlib
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import re
from collections.abc import Generator
from datetime import UTC, datetime
from pathlib import Path
from time import sleep, monotonic

# The test IOC runs on this host: keep Channel Access local (must be set before
# pyepics creates its CA context; broadcasts to localhost are unreliable on Windows)
os.environ.setdefault("EPICS_CA_AUTO_ADDR_LIST", "NO")
os.environ.setdefault("EPICS_CA_ADDR_LIST", "127.0.0.1")

import epics
import pytest
import run_iocsh.ioc
from opcua_test_server import OpcuaTestServer
from epics import caput, get_pv
from run_iocsh import IOC

if sys.platform == "win32":
    # run-iocsh stops a hanging IOC with os.killpg()/SIGKILL, which do not exist
    # on Windows. The test IOC spawns no children, so killing the process is enough.
    def _terminate_process(proc: subprocess.Popen, pgid: int) -> bool:
        if proc.poll() is not None:
            return False
        proc.kill()
        proc.wait()
        return True

    run_iocsh.ioc._terminate_group = _terminate_process


def caget(pv_name, **kwargs):
    """caget that always reads from the IOC.

    pyepics caches PVs (with a monitor) across tests, i.e. across IOC instances,
    so a plain caget() may return a stale value from a previous test's IOC.
    """
    kwargs.setdefault("use_monitor", False)
    return epics.caget(pv_name, **kwargs)


def fresh_ca_context() -> None:
    """Drop all CA channels (and the CA context) of previous tests.

    Channels to the previous test's IOC are disconnected when that IOC exits,
    and CA searches for them with an increasing back-off: a new IOC would
    only be found after several seconds. Fresh channels find it immediately.

    Tests must create PV objects with get_pv() (not PV()): only cached PVs are
    disconnected here, a PV() object outliving its CA context crashes pyepics.
    """
    epics.ca.clear_cache()


def dump_threads(pid: int) -> None:
    """Print backtraces of all threads of a (hanging) process using gdb."""
    gdb = shutil.which("gdb")
    if gdb is None:
        print(f"=== cannot dump threads of IOC (pid {pid}): gdb not found")
        return
    cmd = [gdb, "-p", str(pid), "-batch", "-nx",
           "-ex", "set pagination off", "-ex", "thread apply all bt"]
    # Attaching to a non-child process needs privileges (ptrace_scope)
    attempts = [cmd]
    if hasattr(os, "geteuid") and os.geteuid() != 0 and shutil.which("sudo"):
        attempts.insert(0, ["sudo", "-n", *cmd])
    res = None
    for attempt in attempts:
        try:
            res = subprocess.run(attempt, capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.TimeoutExpired) as exc:
            print(f"=== thread dump with '{attempt[0]}' failed: {exc}")
            continue
        if "Thread" in res.stdout:
            print(f"=== IOC (pid {pid}) is hanging, backtraces of all threads:")
            print(res.stdout)
            return
    print(f"=== cannot dump threads of IOC (pid {pid}):\n{res.stderr if res else ''}")


class DiagIOC(IOC):
    """IOC that dumps its threads if it does not exit in time."""

    def exit(self) -> None:
        watchdog = None
        if self.is_running() and self.exit_timeout:
            # Dump before run-iocsh kills the IOC at exit_timeout
            watchdog = threading.Timer(max(self.exit_timeout - 4.0, 1.0),
                                       lambda pid=self.proc.pid:
                                       self.is_running() and dump_threads(pid))
            watchdog.start()
        try:
            super().exit()
        finally:
            if watchdog is not None:
                watchdog.cancel()
                watchdog.join()


def make_test_ioc(monkeypatch, tmp_path) -> IOC:
    """Set up the environment for and create (but do not start) the test IOC."""
    script = Path(__file__).parent / "ioc" / "st.cmd"
    script = script.resolve()
    REPO_ROOT = Path(__file__).resolve().parents[1]
    host_arch = os.environ["EPICS_HOST_ARCH"]
    exe_suffix = ".exe" if sys.platform == "win32" else ""
    OPCUA_TEST_IOC = REPO_ROOT / "bin" / host_arch / f"opcuaTestIoc{exe_suffix}"
    # iocsh treats backslashes as escapes: use forward slashes (fine on Windows)
    monkeypatch.setenv("OPCUA_TEST_TOP", REPO_ROOT.as_posix())
    # Comment out loading the 64-bit array records on Base < 3.16.1
    monkeypatch.setenv("NO_INT64", "" if base_supports_int64() else "#")
    # Fresh iocsh history file for each IOC (with readline, overwriting an
    # existing history file fails on Windows, and iocsh reports an ERROR)
    monkeypatch.setenv("EPICS_IOCSH_HISTFILE", (tmp_path / "iocsh_history").as_posix())
    # Session debug output (only shown for failing tests)
    monkeypatch.setenv("OPCUA_DEBUG", os.environ.get("OPCUA_DEBUG", "1"))

    fresh_ca_context()
    return DiagIOC(str(script), executable=str(OPCUA_TEST_IOC))


@pytest.fixture
def test_inst(monkeypatch, tmp_path) -> Generator[tuple[OpcuaTestServer, IOC]]:
    ioc = make_test_ioc(monkeypatch, tmp_path)
    try:
        with OpcuaTestServer() as server, ioc:
            ioc.wait_for_output("OPC UA session")
            # LastPVLiveCheck only gets its value through the subscription (bini=ignore),
            # so this also waits for the monitored items to be established
            assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                "IOC not ready: no subscription update for LastPVLiveCheck"
            yield server, ioc
    finally:
        # pytest only shows this for failing tests
        print("=== IOC output:")
        print(ioc.output)

def iocsh(ioc, command: str) -> None:
    """Run an iocsh command in the running IOC."""
    ioc.proc.stdin.write((command + "\n").encode())
    ioc.proc.stdin.flush()

def wait_for_change(pv_name, previous, timeout=2.0):
    deadline = monotonic() + timeout
    while monotonic() < deadline:
        current = caget(pv_name)
        if current != previous:
            return current
        sleep(0.05)
    return previous

def wait_for_value(pv_name, expected, timeout=2.0):
    deadline = monotonic() + timeout
    while monotonic() < deadline:
        value = caget(pv_name)
        if value == expected:
            return True
        sleep(0.05)
    return False

def wait_for_server_value(server, nodeid, expected, timeout=1.0):
    deadline = monotonic() + timeout
    while monotonic() < deadline:
        if server.read_server_value(nodeid) == expected:
            return True
        sleep(0.05)
    return False

def base_supports_int64() -> bool:
    version_h = Path(os.environ["EPICS_BASE"]) / "include" / "epicsVersion.h"
    text = version_h.read_text()

    major = int(re.search(r"#define EPICS_VERSION\s+(\d+)", text).group(1))
    revision = int(re.search(r"#define EPICS_REVISION\s+(\d+)", text).group(1))
    modification = int(
        re.search(r"#define EPICS_MODIFICATION\s+(\d+)", text).group(1)
    )

    return (major, revision, modification) >= (3, 16, 1)

def client_library() -> str:
    """Client library of the module build (CLIENT from cfg/CONFIG_OPCUA)."""
    config = Path(__file__).resolve().parents[1] / "cfg" / "CONFIG_OPCUA"
    match = re.search(r"^CLIENT\s*=\s*(\S+)", config.read_text(), re.MULTILINE) if config.exists() else None
    return match.group(1) if match else "unknown"

class TestConnection:
    def test_connect_disconnect(self, test_inst) -> None:
        server, ioc = test_inst
        assert ioc.is_running()
        ioc.exit()
        assert not ioc.is_running()
        assert server.exception is None

    def test_server_reconnect(self, test_inst) -> None:
        server, ioc = test_inst

        server.disconnect_from_clients()
        assert ioc.is_running()

        # Test using alarm severity.
        # Connection loss detection time depends on the client library
        # (UA SDK only reports it after its watchdog times out), so poll.
        assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
        assert ioc.is_running()

        server.reconnect_to_clients()

        # Allow for reconnect and initial record processing
        assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0)  # NO_ALARM

        # The initial read finishes before the monitored items are re-created.
        # Wait for subscription updates (TstRamp changes every second on the server;
        # the first change might still come from the initial read) so that the
        # session is fully re-established before exiting.
        prev = caget("TstRamp")
        for _ in range(2):
            now = wait_for_change("TstRamp", prev, timeout=10.0)
            assert now != prev, "no subscription updates after reconnect"
            prev = now

        ioc.exit()
        assert not ioc.is_running()
        assert server.exception is None

    def test_exit_during_reconnect(self, test_inst) -> None:
        server, ioc = test_inst

        server.disconnect_from_clients()
        assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID

        server.reconnect_to_clients()

        # Exit as soon as the initial read is done, i.e. while the session
        # is (most likely) still re-creating its monitored items.
        # The IOC must shut down cleanly (no hang, no crash).
        assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0)  # NO_ALARM
        ioc.exit()
        assert not ioc.is_running()
        assert server.exception is None

    def test_server_unavailable_at_startup(self, monkeypatch, tmp_path) -> None:
        warning = r"OPC UA session OPC1: WARNING - cannot connect to .* - will keep trying"
        ioc = make_test_ioc(monkeypatch, tmp_path)
        try:
            with ioc:
                # No server running: a single warning is printed at startup
                ioc.wait_for_output(warning, timeout=20.0)

                # Let the autoconnector retry a few times (5 s interval)
                sleep(12.0)

                # The session connects once the server becomes available
                with OpcuaTestServer() as server:
                    assert wait_for_value("LastPVLiveCheck", 42, timeout=30.0), \
                        "IOC did not connect after the server became available"
                    ioc.exit()
                    assert not ioc.is_running()
                    assert server.exception is None

                assert len(re.findall(warning, ioc.output)) == 1
        finally:
            print("=== IOC output:")
            print(ioc.output)


class TestReadLimit:
    """Read requests must not exceed the server's limit of nodes per request."""

    @pytest.mark.parametrize(("limit", "announce"), [
        pytest.param(10, True, id="server-limit"),
        pytest.param(10, False, id="option"),
        pytest.param(5, False, id="option-odd"),
        pytest.param(1, False, id="option-one"),
    ])
    def test_nodes_per_read(self, test_inst, limit, announce) -> None:
        server, ioc = test_inst
        if announce and client_library() != "OPEN62541":
            pytest.skip("the limit is only read from the server with open62541")

        iocsh(ioc, 'opcuaDisconnect("OPC1")')
        assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
        sizes = server.limit_nodes_per_read(limit, announce)
        if not announce:
            iocsh(ioc, f'opcuaOptions("OPC1", "read-nodes-max={limit}")')
        iocsh(ioc, 'opcuaConnect("OPC1")')

        assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0), \
            f"reading failed (nodes per request: {sizes})"
        assert wait_for_value("VarCheckInt32.SEVR", 0, timeout=20.0)
        prev = caget("TstRamp")
        assert wait_for_change("TstRamp", prev, timeout=10.0) != prev
        assert max(sizes) <= limit
        # The limit is used (type and value are read for each item)
        assert max(sizes) == (limit if limit == 1 else limit // 2 * 2)

        ioc.exit()
        assert not ioc.is_running()
        assert server.exception is None


class TestChannelError:
    """The server reports an error for an established connection.

    E.g., it does not accept the security token of the client anymore.
    """

    BAD_SECURE_CHANNEL_TOKEN_UNKNOWN = 0x80870000

    @pytest.mark.parametrize("disconnect", [False, True],
                             ids=["reconnects", "stays-disconnected"])
    def test_error_message(self, monkeypatch, tmp_path, disconnect) -> None:
        proxy_port, server_port = 4843, 4844
        ioc = make_test_ioc(monkeypatch, tmp_path)
        monkeypatch.setenv("OPCUA_TEST_PORT", str(proxy_port))
        proxy = HoldingProxy(proxy_port, server_port)
        proxy.release()
        try:
            with OpcuaTestServer(endpoint=f"opc.tcp://0.0.0.0:{server_port}") as server, ioc:
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                    "IOC not ready: no subscription update for LastPVLiveCheck"

                # The client may reconnect at once: don't rely on seeing the
                # INVALID severity in between
                proxy.send_error(self.BAD_SECURE_CHANNEL_TOKEN_UNKNOWN)
                deadline = monotonic() + 20.0
                while "OPC UA session OPC1: disconnected" not in ioc.output:
                    assert monotonic() < deadline, "connection loss not detected"
                    sleep(0.1)

                if disconnect:
                    # A manual disconnect while waiting for the reconnect
                    # (or right after it: let a reconnect in progress finish)
                    iocsh(ioc, 'opcuaDisconnect("OPC1")')
                    sleep(3.0)
                    assert not wait_for_value("VarCheckBool.SEVR", 0, timeout=12.0), \
                        "session reconnected after opcuaDisconnect"
                    iocsh(ioc, 'opcuaConnect("OPC1")')

                assert wait_for_value("VarCheckBool.SEVR", 0, timeout=30.0), \
                    "session did not reconnect"
                prev = caget("TstRamp")
                assert wait_for_change("TstRamp", prev, timeout=10.0) != prev, \
                    "no subscription updates after reconnect"

                ioc.exit()
                assert not ioc.is_running()
                assert server.exception is None
        finally:
            proxy.close()
            print("=== IOC output:")
            print(ioc.output)


class TestManualConnection:
    """Sessions with autoconnect=n are connected by opcuaConnect (after iocInit).

    Failed connection attempts are not retried, but an established session
    reconnects after a connection loss.
    """

    @pytest.fixture
    def manual_ioc(self, monkeypatch, tmp_path) -> Generator[IOC]:
        ioc = make_test_ioc(monkeypatch, tmp_path)
        monkeypatch.setenv("OPCUA_AUTOCONNECT", "n")
        try:
            yield ioc
        finally:
            print("=== IOC output:")
            print(ioc.output)

    @staticmethod
    def manual_connect(ioc) -> None:
        """Wait for iocInit to finish, then connect the session with opcuaConnect."""
        ioc.wait_for_output(r"OPC UA session OPC1: autoconnect disabled", timeout=20.0)
        iocsh(ioc, 'opcuaConnect("OPC1")')

    def test_manual_connect(self, manual_ioc) -> None:
        ioc = manual_ioc
        with OpcuaTestServer() as server, ioc:
            self.manual_connect(ioc)
            assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                "manual connect failed: no subscription update for LastPVLiveCheck"
            assert "OPC UA session OPC1: autoconnect disabled" in ioc.output
            ioc.exit()
            assert not ioc.is_running()
            assert server.exception is None

    def test_reconnect_after_server_restart(self, manual_ioc) -> None:
        ioc = manual_ioc
        with contextlib.ExitStack() as first_server:
            first_server.enter_context(OpcuaTestServer())  # started before the IOC
            with ioc:
                self.manual_connect(ioc)
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                    "manual connect failed: no subscription update for LastPVLiveCheck"

                # Server down for a while
                first_server.close()
                assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
                sleep(10.0)

                # An established session reconnects (independent of autoconnect)
                with OpcuaTestServer() as server:
                    assert wait_for_value("VarCheckBool.SEVR", 0, timeout=30.0), \
                        "session did not reconnect after the server restart"
                    ioc.exit()
                    assert not ioc.is_running()
                    assert server.exception is None

    def test_reconnect_after_reset_while_sending(self, manual_ioc, monkeypatch) -> None:
        """The connection is reset while the client is sending requests.

        Depending on whether sending or receiving fails first, the client
        library reports the loss of the session before or after the loss of
        the secure channel.
        """
        if client_library() != "OPEN62541":
            # The session reconnects, but UaSession::disconnect() may then wait
            # forever for the requests that were lost, so that the IOC hangs at exit
            pytest.skip("UA SDK: IOC may hang at exit after losing requests")
        proxy_port, server_port = 4843, 4844
        ioc = manual_ioc
        monkeypatch.setenv("OPCUA_TEST_PORT", str(proxy_port))
        proxy = HoldingProxy(proxy_port, server_port)
        proxy.release()
        try:
            with OpcuaTestServer(endpoint=f"opc.tcp://0.0.0.0:{server_port}") as server, ioc:
                self.manual_connect(ioc)
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                    "manual connect failed: no subscription update for LastPVLiveCheck"

                connected = "OPC UA session OPC1: connected as"
                for n in range(5):
                    previous = ioc.output.count(connected)
                    for i in range(100):
                        caput("VarCheckInt32Out", i)
                        if i == 50:
                            proxy.reset_connection()
                    # The client may reconnect at once: don't rely on seeing
                    # the INVALID severity in between
                    deadline = monotonic() + 30.0
                    while ioc.output.count(connected) == previous:
                        assert monotonic() < deadline, \
                            f"session did not reconnect (reset {n + 1})"
                        sleep(0.1)
                    assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0)

                ioc.exit()
                assert not ioc.is_running()
                assert server.exception is None
        finally:
            proxy.close()

    def test_no_retry_after_failed_connect(self, manual_ioc) -> None:
        ioc = manual_ioc
        with ioc:
            # No server running: the manual connect fails
            self.manual_connect(ioc)
            ioc.wait_for_output(r"OPC UA session OPC1: .*failed", timeout=20.0)

            # The session does not connect when the server becomes available
            with OpcuaTestServer() as server:
                assert not wait_for_value("LastPVLiveCheck", 42, timeout=12.0), \
                    "session with autoconnect=n connected without opcuaConnect"
                ioc.exit()
                assert not ioc.is_running()
                assert server.exception is None
        assert "OPC UA session OPC1: connected" not in ioc.output

    @staticmethod
    def connect_failing(ioc) -> None:
        """Run opcuaConnect (server down) and wait for its failure message."""
        failed = re.compile(r"OPC UA session OPC1: .*failed")
        previous = len(failed.findall(ioc.output))
        iocsh(ioc, 'opcuaConnect("OPC1")')
        deadline = monotonic() + 20.0
        while len(failed.findall(ioc.output)) == previous:
            assert monotonic() < deadline, "no failure message from opcuaConnect"
            sleep(0.1)

    def test_no_retry_after_disconnect_and_failed_connect(self, manual_ioc) -> None:
        ioc = manual_ioc
        with contextlib.ExitStack() as first_server:
            first_server.enter_context(OpcuaTestServer())
            with ioc:
                self.manual_connect(ioc)
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                    "manual connect failed: no subscription update for LastPVLiveCheck"

                # Disconnecting an established session is not a connection loss
                iocsh(ioc, 'opcuaDisconnect("OPC1")')
                assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
                first_server.close()
                self.connect_failing(ioc)

                # The failed connect is not retried
                with OpcuaTestServer() as server:
                    assert not wait_for_value("VarCheckBool.SEVR", 0, timeout=12.0), \
                        "failed opcuaConnect after opcuaDisconnect was retried"
                    ioc.exit()
                    assert not ioc.is_running()
                    assert server.exception is None

    def test_reconnect_after_failed_connect_during_loss(self, manual_ioc) -> None:
        ioc = manual_ioc
        with contextlib.ExitStack() as first_server:
            first_server.enter_context(OpcuaTestServer())
            with ioc:
                self.manual_connect(ioc)
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                    "manual connect failed: no subscription update for LastPVLiveCheck"

                # Connection loss, then a failing opcuaConnect while reconnecting
                first_server.close()
                assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
                self.connect_failing(ioc)

                # The session still reconnects (independent of autoconnect)
                with OpcuaTestServer() as server:
                    assert wait_for_value("VarCheckBool.SEVR", 0, timeout=30.0), \
                        "session did not reconnect after a failed opcuaConnect"
                    ioc.exit()
                    assert not ioc.is_running()
                    assert server.exception is None

    def test_disconnect_during_reconnect_attempt(self, manual_ioc, monkeypatch) -> None:
        """opcuaDisconnect while reconnecting (after a loss) is in progress."""
        proxy_port, server_port = 4843, 4844
        ioc = manual_ioc
        monkeypatch.setenv("OPCUA_TEST_PORT", str(proxy_port))
        proxy = HoldingProxy(proxy_port, server_port)
        proxy.release()
        try:
            with OpcuaTestServer(endpoint=f"opc.tcp://0.0.0.0:{server_port}") as server, ioc:
                self.manual_connect(ioc)
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                    "manual connect failed: no subscription update for LastPVLiveCheck"

                # Connection loss; the failing opcuaConnect leaves the
                # reconnecting to the module's reconnect timer (UA SDK, too)
                proxy.close()
                assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
                self.connect_failing(ioc)

                # The next reconnect attempt hangs in the proxy
                proxy = HoldingProxy(proxy_port, server_port)
                assert proxy.accepted.wait(timeout=20.0), "no reconnect attempt"
                iocsh(ioc, 'opcuaDisconnect("OPC1")')
                sleep(1.0)
                proxy.release()

                # The attempt that was in progress does not connect the session
                assert not wait_for_value("VarCheckBool.SEVR", 0, timeout=12.0), \
                    "session connected after opcuaDisconnect"

                iocsh(ioc, 'opcuaConnect("OPC1")')
                assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0), \
                    "opcuaConnect did not connect the session"

                ioc.exit()
                assert not ioc.is_running()
                assert server.exception is None
        finally:
            proxy.close()


class HoldingProxy:
    """TCP proxy that holds new connections until released.

    Forwards connections from its own port to the server port.
    Each new connection is held (no data forwarded) until release() is called,
    which makes a connection attempt of the IOC hang for a while.
    """

    def __init__(self, port: int, server_port: int) -> None:  # noqa: D107
        self.port = port
        self.server_port = server_port
        self.accepted = threading.Event()
        self.released = threading.Event()
        self.listener = socket.create_server(("127.0.0.1", port))
        self.sockets: list[socket.socket] = [self.listener]
        self.client: socket.socket | None = None  # last connected client
        threading.Thread(target=self._accept, daemon=True).start()

    def release(self) -> None:
        self.released.set()

    def send_error(self, status: int, reason: bytes = b"test") -> None:
        """Send an OPC UA error message (OPC 10000-6, 7.1.2.5) to the client."""
        body = struct.pack("<II", status, len(reason)) + reason
        self.client.sendall(b"ERRF" + struct.pack("<I", 8 + len(body)) + body)

    def reset_connection(self) -> None:
        """Reset the connection of the client (without a regular shutdown)."""
        client = self.client
        client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("hh" if sys.platform == "win32" else "ii", 1, 0))
        # The socket is only closed when the thread blocked in recv() returns
        client.shutdown(socket.SHUT_RD)
        client.close()

    def close(self) -> None:
        self.released.set()
        # (On Linux, closing does not wake up the thread blocked in accept())
        with contextlib.suppress(OSError):
            self.listener.shutdown(socket.SHUT_RDWR)
        for s in self.sockets:
            with contextlib.suppress(OSError):
                s.close()

    def _accept(self) -> None:
        while True:
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            self.sockets.append(client)
            self.client = client
            self.accepted.set()
            threading.Thread(target=self._forward, args=(client,), daemon=True).start()

    def _forward(self, client: socket.socket) -> None:
        self.released.wait()
        try:
            server = socket.create_connection(("127.0.0.1", self.server_port))
        except OSError:
            client.close()
            return
        self.sockets.append(server)
        threading.Thread(target=self._pump, args=(server, client), daemon=True).start()
        self._pump(client, server)

    @staticmethod
    def _pump(source: socket.socket, sink: socket.socket) -> None:
        try:
            while data := source.recv(65536):
                sink.sendall(data)
        except OSError:
            pass
        for s in (source, sink):
            with contextlib.suppress(OSError):
                s.shutdown(socket.SHUT_RDWR)


class TestManualDisconnect:
    """opcuaDisconnect suspends autoconnect until the next opcuaConnect."""

    def test_disconnect_during_connect_attempt(self, monkeypatch, tmp_path) -> None:
        """opcuaDisconnect while an automatic connection attempt is in progress."""
        proxy_port, server_port = 4843, 4844
        ioc = make_test_ioc(monkeypatch, tmp_path)
        monkeypatch.setenv("OPCUA_TEST_PORT", str(proxy_port))
        proxy = None
        try:
            with OpcuaTestServer(endpoint=f"opc.tcp://0.0.0.0:{server_port}") as server, ioc:
                # Nothing on the proxy port yet: autoconnect keeps trying
                ioc.wait_for_output(r"OPC UA session OPC1: WARNING - cannot connect", timeout=20.0)

                # The next automatic attempt hangs in the proxy
                proxy = HoldingProxy(proxy_port, server_port)
                assert proxy.accepted.wait(timeout=20.0), "no automatic connection attempt"
                iocsh(ioc, 'opcuaDisconnect("OPC1")')
                sleep(1.0)
                proxy.release()

                # The attempt that was in progress does not connect the session
                assert not wait_for_value("VarCheckBool.SEVR", 0, timeout=12.0), \
                    "session connected after opcuaDisconnect"

                iocsh(ioc, 'opcuaConnect("OPC1")')
                assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0), \
                    "opcuaConnect did not connect the session"

                ioc.exit()
                assert not ioc.is_running()
                assert server.exception is None
        finally:
            if proxy is not None:
                proxy.close()
            print("=== IOC output:")
            print(ioc.output)

    def test_disconnect_suspends_reconnect(self, test_inst) -> None:
        server, ioc = test_inst

        iocsh(ioc, 'opcuaDisconnect("OPC1")')
        assert wait_for_value("VarCheckBool.SEVR", 3, timeout=20.0)  # INVALID
        # The session stays disconnected
        assert not wait_for_value("VarCheckBool.SEVR", 0, timeout=12.0), \
            "session reconnected after opcuaDisconnect"

        iocsh(ioc, 'opcuaConnect("OPC1")')
        assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0)  # NO_ALARM

        ioc.exit()
        assert not ioc.is_running()
        assert server.exception is None

    def test_disconnect_while_retrying(self, monkeypatch, tmp_path) -> None:
        ioc = make_test_ioc(monkeypatch, tmp_path)
        try:
            with ioc:
                # No server running: autoconnect keeps trying
                ioc.wait_for_output(r"OPC UA session OPC1: WARNING - cannot connect", timeout=20.0)
                iocsh(ioc, 'opcuaDisconnect("OPC1")')

                with OpcuaTestServer() as server:
                    # The session does not connect by itself
                    assert not wait_for_value("LastPVLiveCheck", 42, timeout=12.0), \
                        "session connected after opcuaDisconnect"

                    iocsh(ioc, 'opcuaConnect("OPC1")')
                    assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), \
                        "opcuaConnect did not connect the session"

                    ioc.exit()
                    assert not ioc.is_running()
                    assert server.exception is None
        finally:
            print("=== IOC output:")
            print(ioc.output)


class TestVariable:
    def test_variable_pvramp(self, test_inst) -> None:
        # Variable on the OPCUA server increments by 1 each second
        pv_name = "TstRamp"
        capture_len = 5

        prev = caget(pv_name)
        for _ in range(capture_len):
            now = wait_for_change(pv_name, prev)
            assert now - prev == 1
            prev = now

    @pytest.mark.parametrize(
        "pv_name,expected_val",
        [
            ("VarCheckBool", True),
            ("VarCheckSByte", -128),
            ("VarCheckByte", 255),
            ("VarCheckInt16", -32768),
            ("VarCheckUInt16", 65535),
            ("VarCheckInt32", -2147483648),
            ("VarCheckUInt32", 4294967295),
            ("VarCheckInt64", f"{-9223372036854775805:.16e}"),
            ("VarCheckUInt64", f"{9223372036854775809:.16e}"),
            ("VarCheckFloat", -0.0625),
            ("VarCheckDouble", 1.0000000000000002),
            ("VarCheckString", "TestString01"),
            ("VarCheckStructNodeNamespaceUri", "http://epics-controls.org/OpcUa"),
            ("VarCheckStructNodeUnitId", 42),
        ],
    )
    def test_read_variable(self, test_inst, pv_name, expected_val) -> None:
        res = caget(pv_name)
        # Check 64 bit integers with correct scientific notation
        if pv_name == "VarCheckUInt64" or pv_name == "VarCheckInt64":
            res = "%.16e" % res
        # Compare
        assert res == expected_val

    @pytest.mark.skipif(not base_supports_int64(), reason="64-bit waveform types require EPICS Base >= 3.16.1")
    def test_read_array(self, test_inst) -> None:
        res = caget("VarCheckUInt64Array")
        assert res[0] == 3
        assert res[1] == 9
        assert res[2] == 12

    @pytest.mark.parametrize(
        "pv_name,write_val",
        [
            ("VarCheckBool", False),
            ("VarCheckSByte", 127),
            ("VarCheckByte", 128),
            ("VarCheckInt16", 32767),
            ("VarCheckUInt16", 32768),
            ("VarCheckInt32", 2147483647),
            ("VarCheckUInt32", 2147483648),
            ("VarCheckInt64", 0),
            ("VarCheckUInt64", 0),
            ("VarCheckFloat", -0.03125),
            ("VarCheckDouble", -0.004),
            ("VarCheckString", "ModifiedTestString"),
        ],
    )
    def test_write_variable(self, test_inst, pv_name, write_val) -> None:
        pv_out_name = pv_name + "Out"
        assert caput(pv_out_name, write_val)
        assert wait_for_value(pv_name, write_val)

    def test_timestamps(self, test_inst) -> None:
        server, _ = test_inst
        pv = get_pv("VarCheckStaticTimeStamp")
        pv.get()
        expected_ts = server.fixed_time.timestamp()
        assert pv.timestamp == pytest.approx(expected_ts, abs=1)

    # Time stamps that are invalid or outside the EPICS range are saturated
    # (the IOC used to crash on these, see issue #204)
    EPICS_EPOCH = 631152000.0  # 1990-01-01 (POSIX time)
    EPICS_MAX = EPICS_EPOCH + 0xFFFFFFFF + 0.999999999  # in 2126

    @pytest.mark.parametrize(
        "record, expected_ts",
        [
            ("VarCheckTsNegative", EPICS_EPOCH),
            ("VarCheckTsNegativeServer", EPICS_EPOCH),
            ("VarCheckTsNull", EPICS_EPOCH),
            ("VarCheckTsBefore1990", EPICS_EPOCH),
            ("VarCheckTsMax", EPICS_MAX),
        ],
    )
    def test_invalid_timestamps(self, test_inst, record, expected_ts) -> None:
        _, ioc = test_inst
        pv = get_pv(record)
        assert pv.get(timeout=5.0) == 42.0
        assert pv.severity == 0
        assert pv.timestamp == pytest.approx(expected_ts, abs=1e-3)
        assert ioc.is_running()

    def test_monitor(self, test_inst) -> None:
        server, _ = test_inst
        server.write_server_value(f"ns={server.idx};s=Sim.VarCheckInt16NoMonitor", 17)
        server.write_server_value(f"ns={server.idx};s=Sim.VarCheckInt16Monitor", 18)
        assert wait_for_value("VarCheckInt16OutMonitor", 18)
        assert caget("VarCheckInt16OutNoMonitor") == -5

    def test_element_queue_options(self, test_inst) -> None:
        _, ioc = test_inst
        assert "VarCheckStructNodeDisplayNameQueue : element=DisplayName cqsize=7 discard=new" in ioc.output
        pv = get_pv("VarCheckStructNodeDisplayNameQueue")
        assert pv.get(use_monitor=False) == "Test struct variable"
        assert pv.severity == 0

    def test_bini(self, test_inst) -> None:
        server, _ = test_inst
        assert caget("VarCheckInt16NoBini") == 0
        assert server.read_server_value(f"ns={server.idx};s=Sim.VarCheckInt16NoBini") == 112
        # The bini=write value is written by a separate request after connecting
        # (it may complete after the monitored items are established)
        assert wait_for_server_value(server, f"ns={server.idx};s=Sim.VarCheckInt16WriteBini", 7,
                                     timeout=5.0)

class TestStringConversion:
    """Values of other types read by string records."""

    @pytest.fixture(params=["UTC0", "XST-3"], ids=["utc", "utc+3"])
    def time_zone(self, request, monkeypatch) -> str:
        """Time zone of the IOC (must be set up before the IOC is started)."""
        monkeypatch.setenv("TZ", request.param)
        return request.param

    def test_date_time(self, time_zone, test_inst) -> None:
        # The format depends on the client library, the time must be correct:
        # UTC (marked with Z) or local time with the offset to UTC
        value = caget("VarCheckDateTimeString")
        if value.endswith("Z"):
            assert value == "2020-01-01T12:34:56.789Z"
        else:
            match = re.fullmatch(r"(\S+ \S+) \(UTC([+-]\d{4})\)", value)
            assert match, f"unexpected format: {value}"
            result = datetime.strptime(f"{match[1]} {match[2]}", "%Y-%m-%d %H:%M:%S.%f %z")
            assert result == datetime(2020, 1, 1, 12, 34, 56, 789000, tzinfo=UTC)

    def test_guid(self, test_inst) -> None:
        # (UA SDK adds braces)
        assert caget("VarCheckGuidString").lower().strip("{}") == "00000001-0002-0003-0405-060708090a0b"

    def test_node_id(self, test_inst) -> None:
        # UA SDK only shows the identifier
        prefix = "ns=2;s=" if client_library() == "OPEN62541" else ""
        assert caget("VarCheckNodeIdString") == f'{prefix}"DB"."var"'


class TestNegative:
    def test_bad_var_name(self, test_inst) -> None:
        pv = get_pv("BadVarName")
        pv.get()
        assert pv.severity == 3

    def test_wrong_datatype(self, test_inst) -> None:
        pv = get_pv("VarNotBoolean")
        pv.get()
        assert pv.severity == 3

    def test_write_non_writable(self, test_inst) -> None:
        server, _= test_inst
        assert (server.read_server_value(f"ns={server.idx};s=Sim.TestVarInt16NoWrite") == 32)
        caput("VarCheckInt16OutNoWrite", 221)
        assert not wait_for_server_value(server, f"ns={server.idx};s=Sim.TestVarInt16NoWrite", 221)
        assert caget("VarCheckInt16OutNoWrite", timeout=20) == 221


class TestInvalidLinks:
    """opcuaItem/opcuaMethod records with invalid links report an error and don't crash the IOC."""

    RECORDS = ("BadItemToItem", "BadItemToItemElement", "BadItemUnknown", "BadItemPini",
               "BadMethodToItem")

    @pytest.fixture
    def bad_links_ioc(self, monkeypatch, tmp_path) -> Generator[IOC]:
        # (not an empty string, which would unset the variable on Windows)
        monkeypatch.setenv("BAD_LINKS", " ")
        ioc = make_test_ioc(monkeypatch, tmp_path)
        try:
            with OpcuaTestServer(), ioc:
                assert wait_for_value("LastPVLiveCheck", 42, timeout=20.0), "IOC not ready"
                assert caget("BadItemToItem.NAME") == "BadItemToItem", "test records not loaded"
                yield ioc
        finally:
            print("=== IOC output:")
            print(ioc.output)

    def test_errors_reported(self, bad_links_ioc) -> None:
        for name in ("BadItemToItem", "BadItemToItemElement"):
            bad_links_ioc.wait_for_output(
                f"{name} Error in init_record : invalid link to record 'GoodItem': "
                "opcuaItem records must be linked to a subscription or session")
        bad_links_ioc.wait_for_output(
            "BadMethodToItem Error in init_record : invalid link to record 'GoodItem': "
            "opcuaMethod records must be linked to a subscription or session")
        bad_links_ioc.wait_for_output(
            "BadItemUnknown Error in init_record : unknown subscription/session 'NoSuchRecord'")

    def test_process(self, bad_links_ioc) -> None:
        for name in self.RECORDS:
            caput(f"{name}.PROC", 1, wait=True, timeout=2)
            assert caget("LastPVLiveCheck") == 42, f"IOC died processing {name}"

    @pytest.mark.parametrize("field", ["READ", "WRITE", "WOC"])
    def test_put_special_field(self, bad_links_ioc, field) -> None:
        for name in self.RECORDS:
            if name != "BadMethodToItem":  # has none of these fields
                caput(f"{name}.{field}", 1, wait=True, timeout=2)
                assert caget("LastPVLiveCheck") == 42, f"IOC died writing {name}.{field}"

    def test_linked_item_works(self, bad_links_ioc) -> None:
        """The records linked correctly to the same item are not affected."""
        first = caget("GoodItemElement")
        assert wait_for_change("GoodItemElement", first, timeout=5.0) != first


class TestBrowsePath:
    @pytest.mark.parametrize(
        "pv_name,expected_val",
        [
            ("BrowseUnique", 4711),
            ("BrowseDeep", 3.5),
            ("BrowseInfoItem", -42),
        ],
    )
    def test_read_browse_path(self, test_inst, pv_name, expected_val) -> None:
        pv = get_pv(pv_name)
        assert pv.get(use_monitor=False) == expected_val
        assert pv.severity == 0

    def test_write_browse_path(self, test_inst) -> None:
        server, _ = test_inst
        assert caput("BrowseUniqueOut", 815)
        assert wait_for_server_value(server, f"ns={server.idx};i=5001", 815)
        assert wait_for_value("BrowseUnique", 815)

    @pytest.mark.parametrize("pv_name", ["BrowseDuplicate", "BrowseMissing", "BrowseMissingOut"])
    def test_unresolved_browse_path(self, test_inst, pv_name) -> None:
        pv = get_pv(pv_name)
        pv.get(use_monitor=False)
        assert pv.severity == 3

    def test_unresolved_browse_path_messages(self, test_inst) -> None:
        _, ioc = test_inst
        assert re.search(r"record BrowseDuplicate: browse path .* is not unique \(2 matching nodes\)",
                         ioc.output)
        assert re.search(r"record BrowseMissing: browse path .* not found", ioc.output)

    def test_unresolved_browse_path_write(self, test_inst) -> None:
        caput("BrowseMissingOut", 1, wait=True)
        pv = get_pv("BrowseMissingOut")
        pv.get(use_monitor=False)
        assert pv.severity == 3


class TestCustomStructure:
    """Structure of a custom (server-defined) data type.

    The client reads the type descriptions from the server at connect and
    frees them at disconnect. The data cached in the items refers to these
    descriptions, and must not be used after they were freed (#230).
    """

    @pytest.fixture(autouse=True)
    def perturb_freed_memory(self, monkeypatch) -> None:
        # glibc: overwrite freed memory and don't reuse it immediately,
        # so that accessing it fails more reliably (ignored on other platforms)
        monkeypatch.setenv("MALLOC_PERTURB_", "165")
        monkeypatch.setenv("GLIBC_TUNABLES", "glibc.malloc.tcache_count=0")

    @staticmethod
    def iocsh(ioc, command: str) -> None:
        """Run an iocsh command in the running IOC."""
        ioc.proc.stdin.write((command + "\n").encode())
        ioc.proc.stdin.flush()

    @staticmethod
    def assert_structure_updates() -> None:
        assert wait_for_value("VarCheckCustomStructCount.SEVR", 0, timeout=20.0)  # NO_ALARM
        prev = caget("VarCheckCustomStructCount")
        for _ in range(3):
            now = wait_for_change("VarCheckCustomStructCount", prev, timeout=5.0)
            assert now != prev, "no updates of the custom structure"
            prev = now
        assert caget("VarCheckCustomStructName") == "custom"
        assert caget("VarCheckCustomStructValue.SEVR") == 0

    @staticmethod
    def assert_clean_exit(server, ioc) -> None:
        ioc.exit()
        assert not ioc.is_running()
        assert ioc.proc.returncode == 0, f"IOC exited with status {ioc.proc.returncode}"
        assert server.exception is None

    def test_read(self, test_inst) -> None:
        server, ioc = test_inst
        self.assert_structure_updates()
        self.assert_clean_exit(server, ioc)

    def test_server_reconnect(self, test_inst) -> None:
        server, ioc = test_inst
        self.assert_structure_updates()
        for _ in range(3):
            server.disconnect_from_clients()
            assert wait_for_value("VarCheckCustomStructCount.SEVR", 3, timeout=20.0)  # INVALID
            server.reconnect_to_clients()
            self.assert_structure_updates()
            assert ioc.is_running()
        self.assert_clean_exit(server, ioc)

    def test_server_reconnect_with_new_types(self, test_inst) -> None:
        # The server has more custom types after the reconnect:
        # the client stores the new type descriptions in a different place
        server, ioc = test_inst
        self.assert_structure_updates()
        for n in range(3):
            server.disconnect_from_clients()
            assert wait_for_value("VarCheckCustomStructCount.SEVR", 3, timeout=20.0)  # INVALID
            server.add_custom_type(f"TestNewStruct{n}")
            server.reconnect_to_clients()
            self.assert_structure_updates()
            assert ioc.is_running()
        self.assert_clean_exit(server, ioc)

    def test_queued_value_with_new_types(self, test_inst) -> None:
        # A value of a custom type waits in a record's queue while the client
        # reconnects to the server, which then has more custom types.
        # The queued value must reach the record (and still be readable).
        server, ioc = test_inst
        self.assert_structure_updates()
        server.pause_custom_struct()
        # Trace the values the record reads
        assert caput("VarCheckCustomStructInner.TPRO", 1, wait=True)

        # Block the processing of the record, then send a value
        self.iocsh(ioc, "e2eStall VarCheckCustomStructInner")
        ioc.wait_for_output(r"e2eStall: VarCheckCustomStructInner blocking", timeout=10.0)
        server.write_custom_struct(4711)
        sleep(1.0)

        # Reconnect, with more custom types and a new value on the server
        server.disconnect_from_clients()
        assert wait_for_value("VarCheckCustomStructCount.SEVR", 3, timeout=20.0)  # INVALID
        server.add_custom_type("TestQueuedStruct")
        server.write_custom_struct(4712)
        server.reconnect_to_clients()
        assert wait_for_value("VarCheckCustomStructCount", 4712, timeout=20.0)
        sleep(1.0)

        # Release the record: it processes its queue, starting with the old value
        self.iocsh(ioc, "e2eRelease")
        ioc.wait_for_output(r"e2eStall: VarCheckCustomStructInner released", timeout=10.0)
        ioc.wait_for_output(r"VarCheckCustomStructInner: [^\n]* read readComplete", timeout=10.0)
        assert caput("VarCheckCustomStructInner.TPRO", 0, wait=True)

        reads = ioc.output[ioc.output.index("e2eStall: VarCheckCustomStructInner released"):]
        first = re.search(r"VarCheckCustomStructInner: [^\n]*", reads)
        assert first and " read incomingData " in first.group(0), \
            f"the queued value did not reach the record: {first and first.group(0)}"
        if client_library() == "OPEN62541":
            # (UA SDK can't convert structures to strings)
            assert re.search(r"VarCheckCustomStructInner: [^\n]* read incomingData [^\n]*\{\s*Code:? 4711\b",
                             reads), "wrong queued value"
            assert wait_for_value("VarCheckCustomStructInner.SEVR", 0, timeout=10.0)  # NO_ALARM
            assert "4712" in str(caget("VarCheckCustomStructInner"))
        assert ioc.is_running()
        server.pause_custom_struct(False)
        self.assert_clean_exit(server, ioc)

    def test_method_with_new_types(self, test_inst) -> None:
        # Output argument of a custom type (the output values refer to the
        # custom types) across reconnects to a server that then has more
        # custom types
        server, ioc = test_inst
        for n in range(3):
            assert caput("MethMakeCustomCount", 7 + n, wait=True)
            assert caput("MethMakeCustomFactor", 2.0, wait=True)
            assert caput("MethMakeCustom.PROC", 1, wait=True)
            assert wait_for_value("MethMakeCustomResultCount", 7 + n, timeout=5.0)
            assert wait_for_value("MethMakeCustomResultValue", 2.0 * (7 + n))
            assert caget("MethMakeCustomResultName") == "custom"
            assert caget("MethMakeCustomResultCount.SEVR") == 0

            server.disconnect_from_clients()
            assert wait_for_value("VarCheckCustomStructCount.SEVR", 3, timeout=20.0)  # INVALID
            server.add_custom_type(f"TestMethodStruct{n}")
            server.reconnect_to_clients()
            self.assert_structure_updates()
            assert ioc.is_running()
        self.assert_clean_exit(server, ioc)

    def test_queued_method_output_with_new_types(self, test_inst) -> None:
        # An output value of a custom type waits in a record's queue while the
        # client reconnects to the server, which then has more custom types.
        # The queued value must reach the record (and still be readable).
        server, ioc = test_inst
        self.assert_structure_updates()
        assert caput("MethMakeCustomResultInner.TPRO", 1, wait=True)

        # Block the processing of the record, then call the method
        self.iocsh(ioc, "e2eStall MethMakeCustomResultInner")
        ioc.wait_for_output(r"e2eStall: MethMakeCustomResultInner blocking", timeout=10.0)
        assert caput("MethMakeCustomCount", 4711, wait=True)
        assert caput("MethMakeCustomFactor", 1.0, wait=True)
        assert caput("MethMakeCustom.PROC", 1, wait=True)
        assert wait_for_value("MethMakeCustomResultCount", 4711, timeout=5.0)

        # Reconnect, with more custom types on the server
        # (the other items get new data, releasing the old types)
        server.disconnect_from_clients()
        assert wait_for_value("VarCheckCustomStructCount.SEVR", 3, timeout=20.0)  # INVALID
        server.add_custom_type("TestQueuedMethodStruct")
        server.reconnect_to_clients()
        self.assert_structure_updates()

        # Release the record: it processes its queue, starting with the old value
        self.iocsh(ioc, "e2eRelease")
        ioc.wait_for_output(r"e2eStall: MethMakeCustomResultInner released", timeout=10.0)
        ioc.wait_for_output(r"MethMakeCustomResultInner: [^\n]* connectionLoss", timeout=10.0)
        assert caput("MethMakeCustomResultInner.TPRO", 0, wait=True)

        reads = ioc.output[ioc.output.index("e2eStall: MethMakeCustomResultInner released"):]
        first = re.search(r"MethMakeCustomResultInner: [^\n]*", reads)
        assert first and " read readComplete " in first.group(0), \
            f"the queued value did not reach the record: {first and first.group(0)}"
        if client_library() == "OPEN62541":
            # (UA SDK can't convert structures to strings)
            assert re.search(r"MethMakeCustomResultInner: [^\n]* read readComplete [^\n]*\{\s*Code:? 4711\b",
                             reads), "wrong queued value"
        assert ioc.is_running()
        self.assert_clean_exit(server, ioc)

    def test_disconnect_connect(self, test_inst) -> None:
        server, ioc = test_inst
        self.assert_structure_updates()
        for _ in range(3):
            self.iocsh(ioc, 'opcuaDisconnect("OPC1")')
            assert wait_for_value("VarCheckCustomStructCount.SEVR", 3, timeout=20.0)  # INVALID
            self.iocsh(ioc, 'opcuaConnect("OPC1")')
            self.assert_structure_updates()
            assert ioc.is_running()
        self.assert_clean_exit(server, ioc)
class TestMethod:
    def test_call_scalar(self, test_inst) -> None:
        assert caput("MethMultiplyA", 3.0, wait=True)
        assert caput("MethMultiplyB", 4.5, wait=True)
        assert caput("MethMultiply.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyProduct", 13.5)
        assert caget("MethMultiply.SEVR") == 0
        assert caget("MethMultiply.STATCODE") == 0
        assert caget("MethMultiplyProduct.SEVR") == 0

    def test_arguments_are_kept(self, test_inst) -> None:
        assert caput("MethMultiplyA", 2.0, wait=True)
        assert caput("MethMultiplyB", 5.0, wait=True)
        assert caput("MethMultiply.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyProduct", 10.0)
        # Only change one argument: the other one keeps its value
        assert caput("MethMultiplyA", 3.0, wait=True)
        assert caput("MethMultiply.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyProduct", 15.0)
        # Repeated call with unchanged arguments
        assert caput("MethMultiply.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyProduct", 15.0)

    def test_unset_arguments_are_default(self, test_inst) -> None:
        # Argument b has never been set: defaults to 0
        assert caput("MethMultiplyWoc.WOC", 0, wait=True)  # manual
        assert caput("MethMultiplyWocA", 7.0, wait=True)
        assert caput("MethMultiplyWoc.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyWocProduct", 0.0)
        assert caget("MethMultiplyWoc.SEVR") == 0

    def test_call_on_change(self, test_inst) -> None:
        # Explicitly configured object, call triggered by writing an argument (WOC=immediate)
        prev = caget("MethMultiplyWocProduct")
        assert caput("MethMultiplyWocA", 6.0, wait=True)
        assert wait_for_value("MethMultiplyWoc.SEVR", 0)
        # b defaults to 0, so the product is 0: check that the call happened
        assert wait_for_value("MethMultiplyWocProduct.UDF", 0, timeout=5.0)
        assert caget("MethMultiplyWocProduct") == 0.0 or prev != caget("MethMultiplyWocProduct")

    def test_object_field(self, test_inst) -> None:
        server, _ = test_inst
        # Object configured through the OBJ field
        assert caget("MethMultiplyObj.OBJ") == f"ns={server.idx};s=Methods"
        assert caput("MethMultiplyObjA", 1.5, wait=True)
        assert caput("MethMultiplyObjB", 4.0, wait=True)
        assert caput("MethMultiplyObj.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyObjProduct", 6.0)
        assert caget("MethMultiplyObj.SEVR") == 0
        # Object configured through link options: shown in the OBJ field
        assert caget("MethMultiplyWoc.OBJ") == f"ns={server.idx};s=Methods"
        # Discovered object: OBJ field stays empty
        assert caget("MethMultiply.OBJ") == ""
        # Link options override the OBJ field
        assert caget("MethMultiplyObjBoth.OBJ") == f"ns={server.idx};s=Methods"
        # The OBJ field cannot be changed at runtime
        with pytest.raises(epics.ca.CASeverityException):
            caput("MethMultiplyObj.OBJ", "ns=0;i=85", wait=True)
        assert caget("MethMultiplyObj.OBJ") == f"ns={server.idx};s=Methods"

    def test_call_failure(self, test_inst) -> None:
        assert caput("MethDivideA", 1.0, wait=True)
        assert caput("MethDivideB", 4.0, wait=True)
        assert caput("MethDivide.PROC", 1, wait=True)
        assert wait_for_value("MethDivideQuotient", 0.25)
        assert caget("MethDivide.SEVR") == 0
        # Division by zero: the method returns BadInvalidArgument
        assert caput("MethDivideB", 0.0, wait=True)
        assert caput("MethDivide.PROC", 1, wait=True)
        assert wait_for_value("MethDivide.SEVR", 3)  # INVALID
        assert caget("MethDivide.STAT", as_string=True) == "WRITE"
        assert caget("MethDivide.STATCODE") == 0x80AB0000  # BadInvalidArgument
        assert wait_for_value("MethDivideQuotient.SEVR", 3)  # INVALID
        assert caget("MethDivideQuotient.STAT", as_string=True) == "READ"
        # Recovers with a valid call
        assert caput("MethDivideB", 2.0, wait=True)
        assert caput("MethDivide.PROC", 1, wait=True)
        assert wait_for_value("MethDivideQuotient", 0.5)
        assert caget("MethDivide.SEVR") == 0
        assert caget("MethDivideQuotient.SEVR") == 0

    def test_strings_and_multiple_outputs(self, test_inst) -> None:
        assert caput("MethConcatFirst", "Hello, ", wait=True)
        # FLNK of the second argument record calls the method
        assert caput("MethConcatSecond", "World", wait=True)
        assert wait_for_value("MethConcatResult", "Hello, World")
        assert wait_for_value("MethConcatLength", 12)

    def test_array_argument(self, test_inst) -> None:
        assert caput("MethSumArrayValues", [1.0, 2.0, 3.5], wait=True)
        assert caput("MethSumArray.PROC", 1, wait=True)
        assert wait_for_value("MethSumArraySum", 6.5)
        assert wait_for_value("MethSumArrayCount", 3)

    def test_structured_arguments(self, test_inst) -> None:
        assert caput("MethScaleRangeLow", -1.5, wait=True)
        assert caput("MethScaleRangeHigh", 2.0, wait=True)
        assert caput("MethScaleRangeFactor", 3.0, wait=True)
        assert caput("MethScaleRange.PROC", 1, wait=True)
        assert wait_for_value("MethScaleRangeScaledLow", -4.5)
        assert wait_for_value("MethScaleRangeScaledHigh", 6.0)

    def test_no_output_arguments(self, test_inst) -> None:
        server, _ = test_inst
        assert caput("MethSetCounterValue", 42, wait=True)
        assert caput("MethSetCounter.PROC", 1, wait=True)
        assert wait_for_server_value(server, f"ns={server.idx};s=Methods.Counter", 42, timeout=5.0)
        assert caget("MethSetCounter.SEVR") == 0

    def test_no_input_arguments(self, test_inst) -> None:
        server, _ = test_inst
        server.write_server_value(f"ns={server.idx};s=Methods.Counter", 100)
        assert caput("MethIncrementCounter.PROC", 1, wait=True)
        assert wait_for_value("MethIncrementCounterValue", 101)
        assert caput("MethIncrementCounter.PROC", 1, wait=True)
        assert wait_for_value("MethIncrementCounterValue", 102)
        assert server.read_server_value(f"ns={server.idx};s=Methods.Counter") == 102

    def test_configuration_errors(self, test_inst) -> None:
        _, ioc = test_inst
        output = ioc.output
        assert re.search(r"MethErrNoElement Error in add_record : .*requires an element", output)
        assert re.search(r"MethErrOption Error in init_record : option 'sampling' is not valid", output)
        assert re.search(r"MethErrObj Error in init_record : invalid object node id", output)
        assert re.search(r"MethMultiplyObjBoth Warning: object set through link options .* overrides OBJ field", output)
        assert "MethMultiply: method argument nonexistent not found" in output
        # A record for an unknown argument gets a read failure after a call
        assert caput("MethMultiply.PROC", 1, wait=True)
        assert wait_for_value("MethErrArgName.SEVR", 3)  # INVALID
        assert caget("MethMultiply.SEVR") == 0

    def test_missing_method(self, test_inst) -> None:
        assert caput("MethMissing.PROC", 1, wait=True)
        assert wait_for_value("MethMissing.SEVR", 3)  # INVALID
        assert caget("MethMissing.STAT", as_string=True) == "COMM"

    def test_call_after_reconnect(self, test_inst) -> None:
        server, _ = test_inst
        server.disconnect_from_clients()
        assert wait_for_value("MethMultiplyProduct.SEVR", 3, timeout=20.0)  # INVALID
        server.reconnect_to_clients()
        assert wait_for_value("VarCheckBool.SEVR", 0, timeout=20.0)  # reconnected
        # Wait for subscription updates: the session is fully re-established
        # (the UA SDK may create a new session after first reconnecting)
        prev = caget("TstRamp")
        for _ in range(2):
            now = wait_for_change("TstRamp", prev, timeout=10.0)
            assert now != prev, "no subscription updates after reconnect"
            prev = now
        assert caput("MethMultiplyA", 4.0, wait=True)
        assert caput("MethMultiplyB", 0.25, wait=True)
        assert caput("MethMultiply.PROC", 1, wait=True)
        assert wait_for_value("MethMultiplyProduct", 1.0, timeout=5.0)
        assert caget("MethMultiplyProduct.SEVR") == 0
