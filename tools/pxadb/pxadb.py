#!/usr/bin/env python3
"""PXADB host client for PXA firmware."""

from __future__ import annotations

import argparse
import base64
import contextlib
import errno
import hashlib
import http.server
import ipaddress
import json
import os
import pathlib
import re
import secrets
import socket
import shlex
import struct
import subprocess
import sys
import threading
import time
import unicodedata
import zlib
from dataclasses import dataclass
from typing import Callable, Iterable

# Also support importlib consumers (GUI, Agent Kit and simulator.sh), whose
# sys.path does not necessarily contain this client's directory.
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # pragma: no cover - handled by main for an actionable error
    serial = None
    list_ports = None


PROTOCOL = "PXADB1"
PROTOCOL_BINARY = "PXADB2"
ESPRESSIF_USB_VID = 0x303A
BINARY_HEADER = struct.Struct("!IBBI")
BINARY_COMMAND = 1
BINARY_RESPONSE = 2
BINARY_UPLOAD_DATA = 3
BINARY_MAX_PAYLOAD = 1024 * 1024
PENDING_FRAME_LIMIT = 64


def encode_bulk(data: bytes) -> bytes:
    """COBS body and zero delimiter; at most one overhead byte per 254 bytes."""
    output = bytearray(b"\x00")
    code_index = 0
    code = 1
    for value in data:
        if value:
            output.append(value)
            code += 1
            if code != 255:
                continue
        output[code_index] = code
        code_index = len(output)
        output.append(0)
        code = 1
    output[code_index] = code
    output.append(0)
    return bytes(output)


class PxaDbError(RuntimeError):
    pass


class PxaDbRejectedError(PxaDbError):
    """The peer returned ERR, rather than losing a transport response."""
    pass


class PxaDbAmbiguousError(PxaDbError):
    """Several endpoints answer and the caller must choose one."""


class PxaDbHostUnavailableError(PxaDbError):
    """The device answers PXADB, but PXA itself failed to start."""


def serial_upload_profile(port: str) -> str:
    if list_ports is None:
        return "unknown"
    resolved_port = os.path.realpath(port)
    for candidate in list_ports.comports():
        if os.path.realpath(candidate.device) == resolved_port:
            if candidate.vid == ESPRESSIF_USB_VID:
                return "usb"
            return "uart" if candidate.vid is not None else "unknown"
    return "unknown"


class BinarySocketTransport:
    """PXADB2 length-prefixed transport for local sockets and authenticated TCP."""

    def __init__(self, target: str) -> None:
        if target.startswith("unix:"):
            path = target[len("unix:"):]
            from pxa_local_socket import LocalSocket
            self.socket = LocalSocket()
            address: str | tuple[str, int] = path
        elif target.startswith("tcp:"):
            address_text = target[len("tcp:"):].split("|", 1)[0]
            host, separator, port_text = address_text.rpartition(":")
            if not separator or not host:
                raise PxaDbError("TCP PXADB target must be HOST:PORT")
            try:
                address = (host, int(port_text))
            except ValueError as error:
                raise PxaDbError("TCP PXADB port must be numeric") from error
            self.socket = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        else:
            raise PxaDbError(f"unsupported PXADB2 transport: {target}")
        self.socket.settimeout(0.2)
        self.received = bytearray()
        try:
            self.socket.connect(address)
        except OSError as error:
            self.socket.close()
            raise PxaDbError(
                f"unable to connect to PXADB2 service: {target}; "
                "start it with tools/simulator.sh service start"
            ) from error

    def write_frame(self, kind: int, flags: int, sequence: int, payload: bytes) -> None:
        if len(payload) > BINARY_MAX_PAYLOAD:
            raise PxaDbError("PXADB2 payload exceeds the protocol maximum")
        try:
            self.socket.sendall(BINARY_HEADER.pack(len(payload), kind, flags, sequence) + payload)
        except OSError as error:
            raise PxaDbError(f"PXADB2 write failed: {error}") from error

    def _fill(self, size: int) -> bool:
        """Buffer at least size bytes; False means the poll timed out first.

        Bytes that did arrive stay buffered. Dropping them would make the next
        poll parse the middle of a frame as a new header.
        """
        while len(self.received) < size:
            try:
                chunk = self.socket.recv(max(size - len(self.received), 65536))
            except socket.timeout:
                return False
            except OSError as error:
                raise PxaDbError(f"PXADB2 read failed: {error}") from error
            if not chunk:
                raise PxaDbError("PXADB2 peer disconnected")
            self.received.extend(chunk)
        return True

    def read_frame(self) -> tuple[int, int, int, bytes] | None:
        if not self._fill(BINARY_HEADER.size):
            return None
        payload_size, kind, flags, sequence = BINARY_HEADER.unpack_from(self.received)
        if payload_size > BINARY_MAX_PAYLOAD:
            raise PxaDbError("PXADB2 peer sent an oversized payload")
        end = BINARY_HEADER.size + payload_size
        if not self._fill(end):
            return None
        payload = bytes(self.received[BINARY_HEADER.size:end])
        del self.received[:end]
        return kind, flags, sequence, payload

    def close(self) -> None:
        self.socket.close()


_LAN_SRP_USER = b"PXADB LAN v2"
# RFC 5054 Appendix A, the 3072-bit group used by ESP-IDF's SRP server.
_LAN_SRP_PRIME = bytes.fromhex(
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD129024E088A67CC74020B"
    "BEA63B139B22514A08798E3404DDEF9519B3CD3A431B302B0A6DF25F14374FE135"
    "6D6D51C245E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7EDEE386BF"
    "B5A899FA5AE9F24117C4B1FE649286651ECE45B3DC2007CB8A163BF0598DA4836"
    "1C55D39A69163FA8FD24CF5F83655D23DCA3AD961C62F356208552BB9ED529077"
    "096966D670C354E4ABC9804F1746C08CA18217C32905E462E36CE3BE39E772C18"
    "0E86039B2783A2EC07A28FB5C55DF06F4C52C9DE2BCBF6955817183995497CEA"
    "956AE515D2261898FA051015728E5A8AAAC42DAD33170D04507A33A85521ABDF1"
    "CBA64ECFB850458DBEF0A8AEA71575D060C7DB3970F85A6E1E4C7ABF5AE8CDB09"
    "33D71E8C94E04A25619DCEE3D2261AD2EE6BF12FFA06D98A0864D87602733EC8"
    "6A64521F2B18177B200CBBE117577A615D6C770988C0BAD946E208E24FA074E5"
    "AB3143DB5BFCE0FD108E4B82D120A93AD2CAFFFFFFFFFFFFFFFF"
)


def lan_read_pairing(sock: socket.socket, size: int, deadline: float) -> bytes:
    data = bytearray()
    while len(data) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("Wi-Fi pairing timed out")
        sock.settimeout(remaining)
        part = sock.recv(size - len(data))
        if not part:
            raise OSError("Wi-Fi pairing was rejected")
        data.extend(part)
    return bytes(data)


def lan_pairing_key(sock: socket.socket, pairing: str) -> bytes:
    def digest(*parts: bytes) -> bytes:
        return hashlib.sha512(b"".join(parts)).digest()

    width = len(_LAN_SRP_PRIME)
    modulus = int.from_bytes(_LAN_SRP_PRIME)
    generator = 5
    padded_generator = generator.to_bytes(width)
    multiplier = int.from_bytes(digest(_LAN_SRP_PRIME, padded_generator))
    private = secrets.randbits(256) or 1
    public = pow(generator, private, modulus).to_bytes(width)
    deadline = time.monotonic() + 8
    sock.sendall(b"PXA6" + public)
    hello = lan_read_pairing(sock, 16 + width, deadline)
    salt, peer_public = hello[:16], hello[16:]
    peer_value = int.from_bytes(peer_public)
    scramble = int.from_bytes(digest(public, peer_public))
    if not 0 < peer_value < modulus or not scramble:
        raise OSError("Invalid Wi-Fi pairing server key")
    password = int.from_bytes(digest(salt, digest(_LAN_SRP_USER, b":", pairing.encode("ascii"))))
    base = (peer_value - multiplier * pow(generator, password, modulus)) % modulus
    if not base:
        raise OSError("Invalid Wi-Fi pairing shared key")
    shared = pow(base, private + scramble * password, modulus)
    key = digest(shared.to_bytes(width).lstrip(b"\0"))
    group = bytes(a ^ b for a, b in zip(digest(_LAN_SRP_PRIME), digest(padded_generator)))
    # ESP-IDF uses minimal public-key encodings in the authentication proofs.
    client_public = public.lstrip(b"\0")
    proof = digest(group, digest(_LAN_SRP_USER), salt, client_public, peer_public.lstrip(b"\0"), key)
    sock.sendall(proof)
    if not secrets.compare_digest(lan_read_pairing(sock, 64, deadline), digest(client_public, proof, key)):
        raise OSError("Invalid Wi-Fi pairing server proof")
    return hashlib.sha256(key).digest()


class LanSocketPort:
    """Firmware PXADB over mutually authenticated TLS on Wi-Fi."""

    def __init__(self, target: str, timeout: float) -> None:
        import ssl

        if not getattr(ssl, "HAS_PSK", False):
            raise PxaDbError("Wi-Fi PXADB requires Python 3.13+ with TLS-PSK support")
        endpoint, separator, token_path = target.partition("|")
        host, colon, port = endpoint.rpartition(":")
        if not colon or not host or (separator and not token_path):
            raise PxaDbError("Wi-Fi PXADB requires HOST:PORT")
        if not separator:
            if not sys.stdin.isatty():
                raise PxaDbError("Wi-Fi PXADB requires --token FILE when no terminal is available")
            from getpass import getpass
        try:
            address = (str(ipaddress.IPv4Address(host)), int(port))
            if not 1 <= address[1] <= 65535:
                raise ValueError
            pairing = (pathlib.Path(token_path).read_text(encoding="ascii") if separator else
                       getpass("Wi-Fi PXADB pairing code: ")).strip()
            short_code = re.fullmatch(r"[0-9]{6}", pairing) is not None
            if not short_code and not re.fullmatch(r"[0-9a-fA-F]{32}", pairing):
                raise ValueError
        except (OSError, EOFError, ValueError):
            raise PxaDbError("Invalid Wi-Fi PXADB address or code; enter six digits or a legacy 32-character code") from None
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        # With a short code, authenticate a fresh key via SRP before TLS.
        # Older firmware displays the random TLS key itself.
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE
        context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers("PSK-AES128-GCM-SHA256")
        try:
            with socket.create_connection(address, timeout=max(8.0 if short_code else 3.0, timeout)) as raw:
                key = lan_pairing_key(raw, pairing) if short_code else bytes.fromhex(pairing)
                context.set_psk_client_callback(lambda _hint: ("pxadb", key))
                self.socket = context.wrap_socket(raw)
        except OSError:
            raise PxaDbError("Unable to pair with Wi-Fi PXADB; check the address and current pairing code") from None
        self.socket.settimeout(0.2)

    @property
    def in_waiting(self) -> int:
        import select

        return self.socket.pending() or int(bool(select.select([self.socket], [], [], 0)[0]))

    def read(self, size: int) -> bytes:
        try:
            data = self.socket.recv(max(size, 4096))
        except socket.timeout:
            return b""
        if not data:
            raise PxaDbError("Wi-Fi PXADB peer disconnected")
        return data

    def write(self, data: bytes) -> int:
        self.socket.sendall(data)
        return len(data)

    def close(self) -> None:
        self.socket.close()


class SerialLineReader:
    """Chunked line reader for pyserial ports.

    pyserial inherits ``readline`` from ``io.RawIOBase``, which issues one
    Python ``read(1)`` call per byte. A PXADB screenshot reply carries hundreds
    of ~320-byte frames, so that per-byte cost dominates every large transfer:
    the same capture takes about 14 seconds instead of 0.6 seconds over USB
    Serial/JTAG. This wrapper reads whatever the driver already buffered and
    splits complete lines from an internal buffer, so it can replace
    ``serial.Serial`` without changing the client's call sites.
    """

    def __init__(self, serial_port: "serial.Serial | LanSocketPort", idle_timeout: float = 0.2) -> None:
        self.serial_port = serial_port
        self.idle_timeout = idle_timeout
        self.buffer = bytearray()

    def __getattr__(self, name: str) -> object:
        return getattr(self.serial_port, name)

    @property
    def in_waiting(self) -> int:
        return self.serial_port.in_waiting + len(self.buffer)

    def write(self, data: bytes) -> int:
        if os.name == "posix" and getattr(self.serial_port, "write_timeout", None) == 0:
            # pyserial retries EAGAIN even with write_timeout=0. A stopped CDC
            # endpoint can therefore trap its write loop forever, preventing
            # the client's own command/upload deadline from running.
            try:
                return os.write(self.serial_port.fileno(), data)
            except OSError as error:
                if error.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EALREADY,
                                   errno.EINPROGRESS, errno.EINTR):
                    return 0
                raise serial.SerialException(f"write failed: {error}") from error
        return self.serial_port.write(data)

    def readline(self) -> bytes:
        deadline = time.monotonic() + self.idle_timeout
        while True:
            newline = self.buffer.find(b"\n")
            if newline >= 0:
                line = bytes(self.buffer[:newline + 1])
                del self.buffer[:newline + 1]
                return line
            waiting = self.serial_port.in_waiting
            if waiting <= 0 and time.monotonic() >= deadline:
                # Keep any partial line buffered; a frame is never split.
                return b""
            chunk = self.serial_port.read(waiting if waiting > 0 else 1)
            if chunk:
                self.buffer.extend(chunk)
                deadline = time.monotonic() + self.idle_timeout

    def close(self) -> None:
        self.serial_port.close()


@dataclass(frozen=True)
class Frame:
    sequence: int
    kind: str
    payload: str


@dataclass(frozen=True)
class Device:
    port: str
    description: str
    info: str


def info_properties(value: str) -> dict[str, str]:
    properties: dict[str, str] = {}
    for field in value.split(";"):
        key, separator, item = field.partition("=")
        if separator and key:
            properties[key] = item
    return properties


def file_sha256(source: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with source.open("rb") as input_file:
        while chunk := input_file.read(64 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def file_verification_timeout(size: int) -> float:
    # A mounted SD card can hash much more slowly than UART transfers finish.
    # Allow 128 KiB/s plus setup time, bounded to 15 minutes. Data chunks keep
    # their short ACK deadline; only full-file verification uses this budget.
    return min(900.0, 30.0 + max(0, size) / (128 * 1024))


def decode_payload(value: str) -> str:
    if value == "-":
        return ""
    try:
        return base64.b64decode(value.encode("ascii"), validate=True).decode("utf-8", "replace")
    except (UnicodeError, ValueError) as error:
        raise PxaDbError(f"invalid PXADB payload: {error}") from error


def parse_frame(line: bytes) -> Frame | None:
    try:
        text = line.decode("utf-8", "replace").strip()
    except UnicodeError:
        return None
    fields = text.split(" ", 3)
    if len(fields) != 4 or fields[0] != PROTOCOL:
        return None
    try:
        sequence = int(fields[1])
    except ValueError:
        return None
    try:
        return Frame(sequence, fields[2], decode_payload(fields[3]))
    except PxaDbError:
        # ROM and early boot output share the CDC stream. A coincidental
        # PXADB1-looking text line must not break an otherwise valid session.
        return None


def print_log_frame(frame: Frame) -> None:
    if frame.kind == "LOG":
        timestamp, separator, message = frame.payload.partition("\t")
        print(f"{timestamp:>10} {message}" if separator else frame.payload,
              flush=True)
    elif frame.kind == "DROP":
        print(f"--- PXADB {frame.payload} ---", file=sys.stderr, flush=True)


def print_raw_serial_line(raw: bytes) -> None:
    text = raw.decode("utf-8", "replace").rstrip("\r\n")
    if text:
        print(f"[serial] {text}", file=sys.stderr, flush=True)


def _hold_usb_awake(port: str, *, tty_root: pathlib.Path = pathlib.Path("/sys/class/tty"),
                    usb_root: pathlib.Path = pathlib.Path("/dev/bus/usb")) -> int | None:
    """Best-effort Linux runtime PM guard; no power-policy or interface writes."""
    try:
        device = (tty_root / pathlib.Path(port).resolve().name / "device").resolve(strict=True)
        usb = next((parent for parent in (device, *device.parents)
                    if (parent / "busnum").is_file() and (parent / "devnum").is_file()), None)
        if usb is not None:
            bus, address = int((usb / "busnum").read_text()), int((usb / "devnum").read_text())
            return os.open(usb_root / f"{bus:03}" / f"{address:03}", os.O_RDONLY | os.O_CLOEXEC)
    except (OSError, ValueError):
        pass
    return None


def _open_uart_without_reset(port) -> None:
    """Keep DTR/RTS deasserted together while Linux opens an ESP UART bridge.

    pyserial normally clears DTR and RTS in separate ioctls. The intermediate
    state pulses EN on the GameKit's automatic download circuit.
    """
    backend = getattr(serial, "serialposix", None)
    if not sys.platform.startswith("linux") or backend is None or not isinstance(port, backend.Serial):
        port.open()
        return
    import fcntl
    import termios

    update_dtr, update_rts = port._update_dtr_state, port._update_rts_state

    def deassert_both():
        fcntl.ioctl(port.fd, termios.TIOCMBIC,
                    struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS))

    port._update_dtr_state = port._update_rts_state = deassert_both
    try:
        port.open()
    finally:
        port._update_dtr_state, port._update_rts_state = update_dtr, update_rts


class PxaDbClient:
    # Optional sinks that replace the default stdout/stderr printing. The
    # desktop GUI installs callbacks so device output lands in its log pane.
    log_callback: Callable[[Frame], None] | None = None
    raw_callback: Callable[[bytes], None] | None = None

    def __init__(self, port: str, timeout: float = 2.0, *,
                 baudrate: int | None = None) -> None:
        self._usb_awake_fd: int | None = None
        self.binary_transport: BinarySocketTransport | None = None
        self.tcp_token = ""
        if port.startswith("lan:"):
            self.serial = SerialLineReader(LanSocketPort(port[len("lan:"):], timeout))
            self.upload_profile = "lan"
            self.timeout = timeout
            self.sequence = 0
            self.pending_frames = []
            self.log_subscribed = False
            self.device_info = ""
            return
        if port.startswith(("unix:", "tcp:")):
            self.binary_transport = BinarySocketTransport(port)
            if port.startswith("tcp:") and "|" in port:
                self.tcp_token = port.split("|", 1)[1]
            self.timeout = timeout
            self.sequence = 0
            self.pending_frames: list[Frame] = []
            self.log_subscribed = False
            self.device_info = ""
            return
        if serial is None:
            raise PxaDbError("pyserial is required; install with: pip install -e tools/pxadb")
        try:
            baudrate = int(os.environ.get("PXADB_BAUD", "115200")) if baudrate is None else baudrate
        except ValueError:
            raise PxaDbError("PXADB_BAUD must be an integer baud rate")
        self.upload_profile = serial_upload_profile(port)
        control_profile = os.environ.get("PXADB_SERIAL_PROFILE", "default")
        if control_profile not in ("default", "mz79"):
            raise PxaDbError("PXADB_SERIAL_PROFILE must be default or mz79")
        self._usb_awake_fd = _hold_usb_awake(port)
        serial_port = None
        try:
            serial_port = serial.Serial(
                None if self.upload_profile == "uart" or control_profile == "mz79" else port,
                baudrate=baudrate,
                timeout=0.2,
                # Most PXADB commands fit in one small OS write. In pyserial's finite
                # timeout mode, CDC ACM waits for the endpoint to become writable
                # again even after that complete write, which stalls when firmware
                # has no PXADB reader. Non-blocking mode returns the actual count.
                write_timeout=0,
                exclusive=True,
            )
            if control_profile == "mz79":
                serial_port.dtr = True
                serial_port.rts = False
                serial_port.port = port
                serial_port.open()
                if sys.platform.startswith("linux"):
                    import termios
                    attributes = termios.tcgetattr(serial_port.fileno())
                    attributes[2] &= ~termios.HUPCL
                    termios.tcsetattr(serial_port.fileno(), termios.TCSANOW, attributes)
            elif self.upload_profile == "uart":
                # USB-UART bridges can wire these modem outputs to EN/BOOT.
                # Deassert them before opening so a control session keeps the
                # application running. Native USB retains its DTR behavior.
                serial_port.dtr = False
                serial_port.rts = False
                serial_port.port = port
                _open_uart_without_reset(serial_port)
            self.serial = SerialLineReader(serial_port)
        except BaseException:
            if serial_port is not None:
                with contextlib.suppress(Exception):
                    serial_port.close()
            self._release_usb_awake()
            raise
        self.timeout = timeout
        self.sequence = 0
        self.pending_frames: list[Frame] = []
        self.log_subscribed = False
        self.device_info = ""

    def close(self) -> None:
        # Closing is best-effort: after a device reboot the port can vanish
        # mid-call, and pyserial then raises termios.error (which is not an
        # OSError) from tcflush or close itself.
        if getattr(self, "fast_upload_active", False):
            try:
                self.cancel_fast_upload(timeout=.5)
            except Exception:
                pass
        if self.log_subscribed:
            try:
                self.unsubscribe_logs()
            except Exception:
                pass
        if getattr(self, "_hello_completed", False):
            self._hello_completed = False
            try:
                self.request("BYE", timeout=min(self.timeout, 0.5))
            except Exception:
                pass
        if getattr(self, "binary_transport", None) is not None:
            self.binary_transport.close()
            return
        # Do not let the CDC ACM driver's closing_wait delay a failed HELLO by
        # roughly 30 seconds when bytes remain queued for inactive firmware.
        try:
            self.serial.reset_output_buffer()
        except Exception:
            pass
        try:
            self.serial.close()
        except Exception:
            pass
        self._release_usb_awake()

    def _release_usb_awake(self) -> None:
        descriptor = getattr(self, "_usb_awake_fd", None)
        self._usb_awake_fd = None
        if descriptor is not None:
            os.close(descriptor)

    def __enter__(self) -> "PxaDbClient":
        return self

    def __exit__(self, *_: object) -> None:
        self.close()

    def _keep_pending(self, frame: Frame) -> None:
        """Remember recent replies nobody waited for, for diagnosis only.

        A capture that timed out can still deliver hundreds of DATA frames. A
        long GUI session must not accumulate them.
        """
        self.pending_frames.append(frame)
        del self.pending_frames[:-PENDING_FRAME_LIMIT]

    def _emit_log(self, frame: Frame) -> None:
        if self.log_callback is not None:
            self.log_callback(frame)
        else:
            print_log_frame(frame)

    def _emit_raw(self, raw: bytes) -> None:
        if self.raw_callback is not None:
            self.raw_callback(raw)
        else:
            print_raw_serial_line(raw)

    def pump_logs(self) -> int:
        """Dispatch already-buffered output without sending a command.

        Firmware streams subscribed logs spontaneously, but the request path
        only reads the port while a command is in flight. An idle GUI calls
        this between requests to keep the log view live and to keep raw console
        output from accumulating in the device transmit buffer. Returns the
        number of lines handled.
        """
        if getattr(self, "binary_transport", None) is not None:
            return 0
        handled = 0
        while self.serial.in_waiting:
            raw = self.serial.readline()
            if not raw:
                break
            handled += 1
            frame = parse_frame(raw)
            if frame is None:
                self._emit_raw(raw)
                continue
            if frame.kind in {"LOG", "DROP"}:
                self._emit_log(frame)
                continue
            self._keep_pending(frame)
        return handled

    def _next_sequence(self) -> int:
        self.sequence += 1
        return self.sequence

    def _write_command(self, sequence: int, command: str) -> None:
        if getattr(self, "binary_transport", None) is not None:
            self.binary_transport.write_frame(BINARY_COMMAND, 0, sequence,
                                              command.encode("utf-8"))
            return
        payload = f"{PROTOCOL} {sequence} {command}\n".encode("ascii")
        profile = getattr(self, "upload_profile", "unknown")
        paced = ((command.startswith(("FSDATA ", "FSDATA2 ")) and profile != "usb")
                 or (command.startswith("FSINSTALL ") and profile == "uart"))
        burst_size = len(payload)
        if paced:
            burst_size = 128
        # Non-blocking serial writes can accept only part of a large upload
        # command; keep writing until the whole line left the host.
        offset = 0
        deadline = time.monotonic() + max(self.timeout, 2.0)
        while offset < len(payload):
            burst_end = min(offset + burst_size, len(payload))
            while offset < burst_end:
                written = self.serial.write(payload[offset:burst_end])
                if written:
                    offset += written
                    continue
                if time.monotonic() >= deadline:
                    raise PxaDbError(
                        f"short serial write: expected {len(payload)} bytes, "
                        f"wrote {offset}"
                    )
                time.sleep(0.005)
            if paced and offset < len(payload):
                time.sleep(0.001)

    def request_until(
        self, command: str, terminal_kinds: set[str], timeout: float | None = None
    ) -> list[Frame]:
        if getattr(self, "fast_upload_active", False) and not command.startswith("FSFAST "):
            raise PxaDbError("binary upload owns the connection; finish or cancel it before sending commands")
        request_timeout = self.timeout if timeout is None else timeout
        deadline = time.monotonic() + request_timeout
        while True:
            sequence = self._next_sequence()
            self._write_command(sequence, command)
            try:
                if getattr(self, "binary_transport", None) is not None:
                    return self._collect_binary_frames(sequence, terminal_kinds, command,
                                                       deadline)
                return self._collect_serial_frames(sequence, terminal_kinds, command, deadline)
            except PxaDbRejectedError as error:
                # The firmware rejects this command before dispatch while a
                # previous connection's transfer namespace is being cleaned.
                # A fresh sequence is safe here; never replay a timed-out
                # command or extend the caller's original deadline.
                remaining = deadline - time.monotonic()
                if str(error) != "package_cleanup_pending" or remaining <= 0:
                    raise
                time.sleep(min(.1, remaining))
                if time.monotonic() >= deadline:
                    raise

    def _collect_serial_frames(self, sequence: int, terminal_kinds: set[str],
                               command: str, deadline: float) -> list[Frame]:
        frames: list[Frame] = []
        # ESP32-S31 CDC can leave the final deploy response pending after flash
        # writes until the next OUT packet. Keep the connection active while
        # waiting, preserving the original request's sequence and result.
        install_command = command.startswith(("PACKAGE deploy ", "PACKAGE install-volume ",
                                              "PACKAGE move-volume ", "PACKAGE resume-volume "))
        keepalive = ((install_command or command.startswith("FSCOPY "))
                     and getattr(self, "upload_profile", "unknown") == "usb")
        next_ping = time.monotonic() + 1.0
        ping_sequences: set[int] = set()
        while time.monotonic() < deadline:
            if keepalive and time.monotonic() >= next_ping:
                ping_sequence = self._next_sequence()
                ping_sequences.add(ping_sequence)
                self._write_command(ping_sequence, "PING")
                next_ping = time.monotonic() + 5.0
            raw = self.serial.readline()
            if not raw:
                continue
            frame = parse_frame(raw)
            if frame is None:
                # A reply for this request must never disappear as console
                # noise: a later OK would otherwise accept a partial result.
                if raw.startswith(f"{PROTOCOL} {sequence} ".encode("ascii")):
                    raise PxaDbError("invalid PXADB response frame")
                if self.log_subscribed:
                    self._emit_raw(raw)
                continue
            if self.log_subscribed and frame.kind in {"LOG", "DROP"}:
                self._emit_log(frame)
                continue
            if frame.sequence in ping_sequences:
                continue
            # A malformed binary header can leave the receiver without a
            # chunk sequence. In that case it rejects the sole in-flight chunk
            # using the FSFAST negotiation sequence.
            if (command == "FSFAST" and frame.kind == "ERR" and frame.payload == "invalid_file_chunk"
                    and frame.sequence == getattr(self, "fast_negotiation_sequence", None)):
                raise PxaDbRejectedError(frame.payload)
            if frame.sequence != sequence:
                self._keep_pending(frame)
                continue
            if frame.kind == "ERR":
                raise PxaDbRejectedError(frame.payload or "device rejected the request")
            if frame.kind in terminal_kinds:
                return frames + [frame]
            frames.append(frame)
        if install_command:
            raise PxaDbError(
                "device did not return the installation result; the package "
                "may already be installed; check 'pxadb packages' and device logs"
            )
        operation = command.split(" ", 1)[0]
        raise PxaDbError(
            f"device did not respond to {operation}; verify that PXADB is "
            "enabled and the port is not in use"
        )

    def _collect_binary_frames(self, sequence: int, terminal_kinds: set[str],
                               operation: str, deadline: float) -> list[Frame]:
        assert self.binary_transport is not None
        frames: list[Frame] = []
        while time.monotonic() < deadline:
            raw = self.binary_transport.read_frame()
            if raw is None:
                continue
            kind, _flags, response_sequence, payload = raw
            if kind != BINARY_RESPONSE:
                continue
            response_kind, separator, response_payload = payload.decode(
                "utf-8", "replace").partition("\0")
            if not separator:
                raise PxaDbError("PXADB2 response is malformed")
            frame = Frame(response_sequence, response_kind, response_payload)
            if response_sequence != sequence:
                self._keep_pending(frame)
                continue
            if frame.kind == "ERR":
                raise PxaDbRejectedError(frame.payload or "device rejected the request")
            if frame.kind in terminal_kinds:
                return frames + [frame]
            frames.append(frame)
        raise PxaDbError(f"PXADB2 peer did not respond to {operation.split(' ', 1)[0]}")

    def _write_bulk_bytes(self, payload: bytes) -> None:
        offset = 0
        deadline = time.monotonic() + max(self.timeout, 10.0)
        while offset < len(payload):
            written = self.serial.write(payload[offset:])
            if written:
                offset += written
            elif time.monotonic() >= deadline:
                raise PxaDbError("bulk serial write timed out")
            else:
                time.sleep(0.001)

    def send_bulk_upload(self, offset: int, payload: bytes,
                         timeout: float) -> list[Frame]:
        sequence = self._next_sequence()
        command = f"FSBULK {offset} {len(payload)} {zlib.crc32(payload) & 0xffffffff:08x}"
        self._write_command(sequence, command)
        try:
            accepted = self._collect_serial_frames(sequence, {"CONTINUE"}, command,
                                                   time.monotonic() + 10.0)
            if accepted[-1].payload != str(len(payload)):
                raise PxaDbError("invalid bulk admission size")
            self._write_bulk_bytes(encode_bulk(payload))
            return self._collect_serial_frames(sequence, {"READY", "OK"}, command,
                                               time.monotonic() + timeout)
        except Exception:
            # Terminate a partial COBS body before any text command. Never let
            # recovery commands become file bytes or binary bytes become commands.
            try:
                self._write_bulk_bytes(b"\x00")
            except Exception:
                pass
            raise

    def send_binary_upload(self, offset: int, payload: bytes) -> list[Frame]:
        if self.binary_transport is None:
            raise PxaDbError("binary upload requires a PXADB2 transport")
        sequence = self._next_sequence()
        self.binary_transport.write_frame(
            BINARY_UPLOAD_DATA, 0, sequence, struct.pack("!Q", offset) + payload
        )
        return self._collect_binary_frames(sequence, {"READY", "OK"},
                                           "UPLOAD_DATA", time.monotonic() + 30.0)

    def start_fast_upload(self, requested: int) -> int:
        # Mark before sending: a lost admission ACK may leave the peer in data mode.
        self.fast_upload_active = True
        response = self.request(f"FSFAST {requested}")[-1]
        self.fast_negotiation_sequence = response.sequence
        answer = info_properties(response.payload)
        try:
            chunk = int(answer["chunk"])
            if not 256 <= chunk <= min(requested, 3840) or answer.get("window") != "1":
                raise ValueError()
        except (KeyError, ValueError) as error:
            raise PxaDbError("invalid fast transfer negotiation") from error
        return chunk

    def cancel_fast_upload(self, timeout: float = 40) -> None:
        if not getattr(self, "fast_upload_active", False):
            return
        self.fast_upload_active = False
        # First delimiter terminates a partial frame; second cancels at a frame
        # boundary. FSABORT confirms normal command mode and releases storage.
        self._write_bulk_bytes(b"\x00\x00")
        self.request("FSABORT", timeout=timeout)

    def pause_fast_upload(self, timeout: float = 3) -> None:
        self.fast_upload_active = False
        self._write_bulk_bytes(b"\x00\x00")
        self.request("PING", timeout=timeout)

    def send_fast_upload(self, offset: int, payload: bytes, timeout: float) -> list[Frame]:
        sequence = self._next_sequence()
        raw = struct.pack("<4sIQI", b"PXD1", sequence, offset, len(payload)) + payload
        self._write_bulk_bytes(encode_bulk(raw + struct.pack("<I", zlib.crc32(raw) & 0xffffffff)))
        result = self._collect_serial_frames(sequence, {"READY", "OK"}, "FSFAST",
                                             time.monotonic() + timeout)
        if result[-1].kind == "OK":
            self.fast_upload_active = False
        return result

    def request(self, command: str, timeout: float | None = None) -> list[Frame]:
        return self.request_until(command, {"OK"}, timeout)

    def hello(self, attempts: int = 3) -> str:
        error: PxaDbError | None = None
        deadline = time.monotonic() + self.timeout
        if getattr(self, "upload_profile", "unknown") == "uart" and self.timeout >= 1.0:
            # Some bridges pulse EN while the OS opens the tty, before modem
            # outputs can be deasserted. Allow the application to boot once;
            # ordinary request deadlines and native USB stay unchanged.
            # P4's normal boot with an existing app catalog can exceed seven
            # seconds. Sub-second discovery probes retain their short budget.
            deadline += 10.0
        for attempt in range(attempts):
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            attempt_timeout = remaining / (attempts - attempt)
            try:
                if getattr(self, "binary_transport", None) is not None and self.tcp_token:
                    self.request("AUTH " + self.tcp_token, timeout=attempt_timeout)
                    self.tcp_token = ""
                if getattr(self, "binary_transport", None) is None:
                    # Cancel an interrupted bulk body before restarting the text
                    # session. Legacy firmware ignores the empty/NUL line.
                    self._write_bulk_bytes(b"\x00\n")
                frames = self.request("HELLO", timeout=attempt_timeout)
                self.device_info = frames[-1].payload
                self._hello_completed = True
                return self.device_info
            except PxaDbError as caught:
                error = caught
                if attempt + 1 < attempts:
                    remaining = max(0.0, deadline - time.monotonic())
                    time.sleep(min(0.01, remaining / 2.0))
        assert error is not None
        raise error

    def subscribe_logs(self) -> None:
        if self.log_subscribed:
            return
        self.log_subscribed = True
        try:
            self.request("LOGSUB")
        except Exception:
            self.log_subscribed = False
            raise

    def unsubscribe_logs(self, timeout: float = 0.5) -> None:
        if not self.log_subscribed:
            return
        try:
            self.request("LOGUNSUB", timeout=timeout)
        finally:
            self.log_subscribed = False

    def logcat(self, dump_only: bool) -> int:
        self.subscribe_logs()
        last_ping = time.monotonic()
        try:
            while True:
                if getattr(self, "binary_transport", None) is not None:
                    if dump_only:
                        return 0
                    if time.monotonic() - last_ping >= 10.0:
                        self.request("PING")
                        last_ping = time.monotonic()
                    time.sleep(0.1)
                    continue
                raw = self.serial.readline()
                if not raw:
                    if dump_only:
                        return 0
                    if time.monotonic() - last_ping >= 10.0:
                        self.request("PING")
                        last_ping = time.monotonic()
                    continue
                frame = parse_frame(raw)
                if frame is None:
                    self._emit_raw(raw)
                    continue
                if frame.kind in {"LOG", "DROP"}:
                    self._emit_log(frame)
                if dump_only and not self.serial.in_waiting:
                    return 0
        except KeyboardInterrupt:
            return 0
        finally:
            try:
                self.unsubscribe_logs()
            except (PxaDbError, serial.SerialException):
                pass


def open_client(port: str, timeout: float, stream_logs: bool = False, *,
                baudrate: int | None = None) -> PxaDbClient:
    client = PxaDbClient(port, timeout) if baudrate is None else PxaDbClient(port, timeout, baudrate=baudrate)
    try:
        client.device_info = client.hello()
        if stream_logs:
            client.subscribe_logs()
    except Exception:
        client.close()
        raise
    return client


def candidate_ports():
    if list_ports is None:
        raise PxaDbError("pyserial is required; install with: pip install -e tools/pxadb")
    ports = sorted(list_ports.comports(), key=lambda candidate: candidate.device)
    espressif_ports = [port for port in ports if port.vid == ESPRESSIF_USB_VID]
    other_usb_ports = [port for port in ports
                       if port.vid is not None and port.vid != ESPRESSIF_USB_VID]
    # UART-transport boards sit behind CP210x/CH340 bridges, so probe every USB
    # serial port; ports that do not speak PXADB simply fail the HELLO probe.
    if espressif_ports or other_usb_ports:
        return espressif_ports + other_usb_ports
    return ports


def discover_devices(timeout: float) -> list[Device]:
    devices: list[Device] = []
    for port in candidate_ports():
        try:
            with open_client(port.device, timeout) as client:
                devices.append(Device(port.device, port.description, client.device_info))
        except (PxaDbError, serial.SerialException, OSError):
            continue
    return devices


def discover_simulators(timeout: float) -> list[Device]:
    socket_root = simulator_socket_root()
    if socket_root is None or not socket_root.is_dir():
        return []
    devices: list[Device] = []
    for path in sorted(socket_root.glob("*.sock")):
        profile = path.stem
        try:
            if simulator_socket(profile) != f"unix:{path}":
                continue
            with open_client(f"unix:{path}", timeout) as client:
                properties = info_properties(client.device_info)
                if properties.get("simulator") != "1":
                    continue
                devices.append(Device(f"simulator:{profile}", "desktop simulator",
                                      client.device_info))
        except (argparse.ArgumentTypeError, PxaDbError, OSError):
            continue
    return devices


def resolve_pxadb_port(port: str | None, timeout: float) -> str:
    if port:
        return port

    simulators = discover_simulators(timeout)
    try:
        usb_devices = discover_devices(timeout)
    except PxaDbError:
        usb_devices = []
    endpoints = simulators + usb_devices
    if len(endpoints) == 1:
        endpoint = endpoints[0]
        if endpoint.port.startswith("simulator:"):
            return simulator_socket(endpoint.port.removeprefix("simulator:"))
        return endpoint.port
    if len(endpoints) > 1:
        choices = "\n".join(f"  {device.port}\t{device.info}" for device in endpoints)
        raise PxaDbAmbiguousError(
            "multiple PXADB endpoints found; use --port or --simulator:\n"
            f"{choices}"
        )

    ports = candidate_ports()
    if len(ports) == 1:
        return ports[0].device
    if not ports:
        raise PxaDbError(
            "no PXADB USB device found; connect the device and enable PXADB mode"
        )
    if not usb_devices:
        choices = "\n".join(f"  {candidate.device}\t{candidate.description}" for candidate in ports)
        raise PxaDbError(f"multiple USB devices found; use --port:\n{choices}")
    choices = "\n".join(f"  {device.port}\t{device.info}" for device in usb_devices)
    raise PxaDbError(f"multiple PXADB devices found; use --port:\n{choices}")


def simulator_socket_root() -> pathlib.Path | None:
    if os.name == 'nt':
        from pxa_local_socket import socket_root
        return socket_root()
    override = os.environ.get("PXA_SIMULATOR_SOCKET_ROOT")
    if override:
        return pathlib.Path(override)
    getuid = getattr(os, "getuid", None)
    return pathlib.Path(f"/tmp/pxa-simulator-{getuid()}") if callable(getuid) else None


def simulator_socket(profile: str) -> str:
    profile_name, separator, instance_name = profile.partition("@")
    if (not profile_name or len(profile) > 96 or profile.count("@") > 1 or
            any(character not in "abcdefghijklmnopqrstuvwxyz0123456789-"
                for character in profile_name) or
            (separator and (not instance_name or any(
                character not in "abcdefghijklmnopqrstuvwxyz0123456789-"
                for character in instance_name)))):
        raise argparse.ArgumentTypeError(
            "simulator selector must be PROFILE or PROFILE@INSTANCE; names use lowercase letters, digits or hyphens"
        )
    socket_root = simulator_socket_root()
    if socket_root is None:
        raise argparse.ArgumentTypeError("Local simulator discovery is unavailable on this host; use --port for serial or --connect with --token for a TCP service")
    return f"unix:{socket_root / (profile + '.sock')}"


def command_devices(arguments: argparse.Namespace) -> int:
    devices = discover_simulators(arguments.timeout)
    try:
        devices.extend(discover_devices(arguments.timeout))
    except PxaDbError:
        pass
    print("List of devices attached")
    for device in devices:
        print(f"{device.port}\tdevice\t{device.info}")
    return 0


def command_info(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        frames = client.request("INFO")
        print(frames[-1].payload)
    return 0


def runtime_profile(client: PxaDbClient) -> dict:
    """Only query advertised telemetry; transport failures are never legacy fallback."""
    from package_compatibility import target_name
    properties = info_properties(client.device_info)
    for frame in client.request('INFO'):
        if frame.kind == 'OK':
            properties.update(info_properties(frame.payload))
    def version(value):
        if value is None:
            return None
        if not re.fullmatch(r'[0-9]{1,5}\.[0-9]{1,5}', value):
            raise ValueError('Malformed runtime version')
        pair = list(map(int,value.split('.')))
        if max(pair) > 65535:
            raise ValueError('Runtime version out of range')
        return pair
    result = {'source':'legacy-info','board':properties.get('board'),
              'firmware_release':properties.get('pxa_version'),
              'ready':properties.get('pxa'),'target':target_name(properties.get('target')),
              'core':version(properties.get('pxa_core')),'services':[], 'services_complete':False}
    versions = []
    if properties.get('package_stream') == '2':
        versions.append([0,2])
    if properties.get('package_legacy') == '1':
        versions.append([0,1])
    result.update(container_versions=versions if versions or 'package_legacy' in properties else None,
                  codecs=list(map(int,properties['package_codecs'].split(','))) if 'package_codecs' in properties else None,
                  max_block=int(properties['package_max_block']) if 'package_max_block' in properties else None)
    if 'runtime-info' not in properties.get('capabilities','').split(','):
        return result
    frames = client.request('RUNTIME INFO')
    def runtime_fields(payload):
        values = {}
        for field in payload.split(';'):
            if not field:
                continue
            key,separator,value = field.partition('=')
            if not separator or not key or not value or key in values:
                raise ValueError('Malformed or duplicate runtime capability field')
            values[key] = value
        return values
    terminal = runtime_fields(frames[-1].payload)
    if terminal.get('schema') == '0':
        result['runtime_details_unavailable'] = terminal.get('reason','unreported')
        return result
    if terminal.get('schema') != '1':
        raise ValueError('Unsupported runtime capability schema')
    def integer(value, maximum=0xffffffffffffffff):
        value = int(value,0)
        if not 0 <= value <= maximum:
            raise ValueError('Runtime capability out of range')
        return value
    services, seen = [], set()
    for frame in frames:
        if frame.kind != 'DATA':
            continue
        values = runtime_fields(frame.payload)
        identity = integer(values['id'],65535)
        if not identity or identity in seen or len(services) >= 64:
            raise ValueError('Invalid or duplicate runtime service')
        seen.add(identity)
        services.append({'id':identity,'version':version(values['version']),
                         'features':None if values['features'] == 'unknown' else integer(values['features'])})
    if integer(terminal['service_count'],64) != len(services):
        raise ValueError('Incomplete runtime service inventory')
    core = version(terminal['core'])
    if result['core'] is not None and result['core'] != core:
        raise ValueError('Runtime and INFO report different Core versions')
    target = terminal['target']
    if result['target'] is not None and result['target'] != target:
        raise ValueError('Runtime and INFO report different execution targets')
    for name in ('target','engine','engine_abi'):
        if not re.fullmatch(r'[A-Za-z0-9._-]{1,80}',terminal[name]):
            raise ValueError('Malformed runtime '+name)
    result.update(source='runtime-info-1',core=core,target=target,
                  engine=terminal['engine'],engine_abi=terminal['engine_abi'],
                  memory_model=integer(terminal['memory_model'],255),
                  artifact_kinds=[integer(value,255) for value in terminal['artifact_kinds'].split(',')],
                  artifact_features=integer(terminal['artifact_features']),
                  execution_models=integer(terminal['execution_models'],0xffffffff),
                  manifest_max=version(terminal['manifest_max']),services=services,services_complete=True)
    return result


def interaction_profile(client: PxaDbClient) -> dict:
    from interaction_contract import MAX_DEVICE_BYTES, decode, validate_device, descriptor_hash
    if 'interaction-info' not in device_capabilities(client.device_info):
        return {'status': 'unknown', 'reason': 'legacy_firmware', 'descriptor': None, 'verified': False}
    frames = client.request('INTERACTION INFO')
    if not frames or frames[-1].kind != 'OK':
        raise ValueError('Incomplete interaction response')
    end = {}
    for field in frames[-1].payload.split(';'):
        if '=' not in field:
            raise ValueError('Invalid interaction response field')
        key, value = field.split('=', 1)
        if key in end:
            raise ValueError('Duplicate interaction response field')
        end[key] = value
    chunks = [frame.payload for frame in frames if frame.kind == 'DATA']
    if end.get('schema') == '0' and not chunks:
        return {'status': 'unknown', 'reason': 'device_description_missing', 'descriptor': None, 'verified': False}
    if end.get('schema') != '1' or not end.get('bytes', '').isdecimal() or len(chunks) > 64:
        raise ValueError('Invalid interaction response schema/size')
    size = int(end['bytes'])
    if not 1 <= size <= MAX_DEVICE_BYTES or any(not re.fullmatch(r'hex=(?:[0-9a-f]{2}){1,128}', item) for item in chunks):
        raise ValueError('Invalid interaction response chunk')
    data = b''.join(bytes.fromhex(item[4:]) for item in chunks)
    if len(data) != size:
        raise ValueError('Truncated interaction descriptor')
    value = validate_device(decode(data, MAX_DEVICE_BYTES))
    return {'status': 'declared', 'descriptor': value, 'profile_hash': descriptor_hash(value), 'verified': False}


def command_interaction_info(arguments):
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout), arguments.timeout) as client:
        try:
            result = interaction_profile(client)
        except (ValueError, KeyError, TypeError) as error:
            raise PxaDbError('Invalid interaction descriptor: ' + str(error)) from error
    print(json.dumps(result, ensure_ascii=False, sort_keys=True))
    return 0


def package_compatibility(client: PxaDbClient, source: pathlib.Path) -> dict:
    from package_compatibility import requirements, evaluate
    try:
        container = None
        if source.is_file():
            with source.open('rb') as stream:
                header = stream.read(64)
            if len(header) != 64 or header[:4] != b'PXAC':
                raise ValueError('Invalid container header')
            major,minor = struct.unpack_from('<HH',header,4)
            container = {'version':[major,minor]}
            if (major,minor) == (0,2):
                codec,bits = struct.unpack_from('<HH',header,12)
                if bits not in (12,14,15):
                    raise ValueError('Invalid container block size')
                container.update(codec=codec,block_bytes=1 << bits)
        package = requirements(read_package_manifest(source), container)
        result = evaluate(package, runtime_profile(client))
        from interaction_contract import evaluate as evaluate_interaction
        interaction = evaluate_interaction(package.get('interaction'), interaction_profile(client)['descriptor'])
        result['interaction'] = interaction
        result['checks'].append({'subject': 'interaction', 'status': interaction['status'],
                                 'message': 'Complete physical operation profile: ' + interaction['reason']})
        states = [item['status'] for item in result['checks']]
        result['status'] = 'incompatible' if 'incompatible' in states else 'unknown' if 'unknown' in states else 'compatible'
        return result
    except (ValueError,KeyError,TypeError) as error:
        raise PxaDbError('Invalid package/runtime compatibility data: '+str(error)) from error


def compatibility_admission(report, *, strict=False):
    problems = [item for item in report['checks'] if item['status'] != 'compatible']
    detail = '; '.join(item['subject']+': '+item['message']+
        (' (required='+json.dumps(item['required'])+', actual='+json.dumps(item['actual'])+')'
         if 'required' in item else '') for item in problems)
    if report['status'] == 'incompatible' or strict and report['status'] == 'unknown':
        raise PxaDbError('Package compatibility '+report['status']+': '+detail+
            '. No package was uploaded. Use a compatible app/SDK, or explicitly update the correct board firmware; do not delete the project lock.')
    if report['status'] == 'unknown':
        print('Compatibility unknown: '+detail+'. Unreported checks remain device-side; --strict-compatibility blocks unknowns.',file=sys.stderr)


def command_runtime_info(arguments):
    with open_client(resolve_pxadb_port(arguments.port,arguments.timeout),arguments.timeout) as client:
        try:
            result = runtime_profile(client)
        except (ValueError,KeyError,TypeError) as error:
            raise PxaDbError('Invalid runtime capability data: '+str(error)) from error
    print(json.dumps(result,sort_keys=True))
    return 0


def command_compatibility(arguments):
    source,_ = package_source(arguments.package,None)
    with open_client(resolve_pxadb_port(arguments.port,arguments.timeout),arguments.timeout) as client:
        result = package_compatibility(client,source)
    print(json.dumps(result,sort_keys=True))
    return 0 if arguments.report_only else (2 if result['status'] == 'incompatible' else
            3 if arguments.strict_compatibility and result['status'] == 'unknown' else 0)


def read_s31_counters(client, action: str) -> dict:
    """Take one board-wide snapshot. START resets the four L1 counters."""
    if action not in ("start", "read", "stop"):
        raise ValueError("invalid counter action")
    frames = client.request("PERF COUNTERS " + action.upper())
    try:
        summary = info_properties(frames[-1].payload)
        result = {key: int(summary[key]) for key in
                  ("us", "cycles0", "inst0", "cycles1", "inst1", "running")}
        units = {}
        for frame in frames[:-1]:
            if frame.kind != "DATA":
                continue
            fields = info_properties(frame.payload)
            name = fields["unit"]
            if not name or name in units:
                raise ValueError("invalid cache unit")
            units[name] = {key: int(fields[key]) for key in
                           ("mask", "accesses", "fills", "stall_events", "conflicts", "writebacks")}
        if len(units) != 4 or result["running"] != int(action != "stop"):
            raise ValueError("incomplete counter snapshot")
        if (result["us"] < 0 or
                any(not 0 <= value <= 0xffffffff for key, value in result.items() if key != "us") or
                any(not 0 <= value <= 0xffffffff for unit in units.values() for value in unit.values())):
            raise ValueError("counter out of range")
        return {**result, "units": units}
    except (ValueError, KeyError, IndexError) as error:
        raise PxaDbError("device returned malformed S31 counters") from error


def command_perf(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        if getattr(arguments, "counters", None):
            print(json.dumps(read_s31_counters(client, arguments.counters), sort_keys=True))
            return 0
        frames = client.request("PERF FPS")
    try:
        fps_x10 = int(info_properties(frames[-1].payload)["presentation_fps_x10"])
        if fps_x10 < 0 or fps_x10 > 0xFFFFFFFF:
            raise ValueError("out of range")
    except (ValueError, KeyError, IndexError) as error:
        raise PxaDbError("device returned malformed presentation FPS") from error
    print(json.dumps({"presentation_fps_x10": fps_x10,
                      "presentation_fps": fps_x10 / 10}, sort_keys=True))
    return 0


def command_memory(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout) as client:
        frames = client.request("MEMORY")
    values: dict[str, object] = {"kinds": {}}
    for frame in frames:
        if frame.kind != "DATA":
            continue
        properties = info_properties(frame.payload)
        scope = properties.pop("scope", "")
        name = properties.pop("name", "")
        try:
            numeric = {key: int(value) for key, value in properties.items()}
        except ValueError as error:
            raise PxaDbError("device returned malformed memory statistics") from error
        if scope in ("heap", "budget", "surface"):
            if scope in values:
                raise PxaDbError("device returned duplicate memory scope")
            values[scope] = numeric
        elif scope == "kind" and name:
            kinds = values["kinds"]
            assert isinstance(kinds, dict)
            if name in kinds:
                raise PxaDbError("device returned duplicate memory kind")
            kinds[name] = numeric
        else:
            raise PxaDbError("device returned unknown memory scope")
    if "heap" not in values:
        raise PxaDbError("device returned no heap memory statistics")
    print(json.dumps(values, sort_keys=True))
    return 0


def command_ui(arguments: argparse.Namespace) -> int:
    from ui_query import (UiQueryError, decode_snapshot, expect, tap_target,
                          validate_selector, validate_expectation)
    action = arguments.ui_action
    selector = {key: getattr(arguments, name) for key, name in
                [('id', 'node_id'), ('surface', 'surface'), ('type', 'node_type'), ('text', 'text')]
                if getattr(arguments, name, None) is not None}
    expected = {key: getattr(arguments, key) for key in ('visible', 'enabled', 'value', 'count', 'within')
                if getattr(arguments, key, None) is not None}
    try:
        if action != 'inspect':
            validate_selector(selector)
            validate_expectation(expected)
        timeout_ms = getattr(arguments, 'timeout_ms', 0)
        if not 0 <= timeout_ms <= 60000:
            raise UiQueryError('UI wait timeout must be 0..60000 ms')
        deadline = time.monotonic() + timeout_ms / 1000
        with open_client(resolve_pxadb_port(arguments.port, arguments.timeout), arguments.timeout) as client:
            while True:
                tree = decode_snapshot(client.request('UI INSPECT'))
                if action == 'inspect':
                    result = tree
                    break
                if action == 'tap':
                    result = tap_target(tree, selector)
                    frames = client.request(f"INPUT TAP {result['x']} {result['y']}")
                    if any('status=rejected' in frame.payload for frame in frames):
                        raise PxaDbError('UI tap rejected by Host')
                    result['input_ack'] = frames[-1].payload
                    break
                try:
                    result = expect(tree, selector, expected)
                    break
                except UiQueryError:
                    if action != 'wait-for' or time.monotonic() >= deadline:
                        raise
                    time.sleep(min(0.1, max(0, deadline - time.monotonic())))
        encoded = json.dumps(result, ensure_ascii=False, indent=2)
        destination = getattr(arguments, 'output', None)
        if destination:
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.write_text(encoded + '\n', encoding='utf-8')
        else:
            print(encoded)
    except UiQueryError as error:
        raise PxaDbError(str(error)) from error
    return 0


def command_doctor(arguments: argparse.Namespace) -> int:
    port = resolve_pxadb_port(arguments.port, arguments.timeout)
    with open_client(port, arguments.timeout) as client:
        info = client.request("INFO")[-1].payload
        hello = client.device_info
    properties = info_properties(hello)
    print(f"port={port}")
    print(f"hello={hello}")
    print(f"info={info}")
    print(f"upload_resume={'yes' if properties.get('fs_offset') == '1' else 'no'}")
    print(f"max_chunk={properties.get('max_chunk', 'legacy=192')}")
    return 0


def command_logcat(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout), arguments.timeout) as client:
        return client.logcat(arguments.dump)


def command_package_list(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        frames = client.request("PACKAGES")
    packages = [frame.payload.split("\t", 3) for frame in frames if frame.kind == "PKG"]
    if not packages:
        print("No PXA packages")
        return 0
    print("ID\tNAME\tVERSION\tSTATE")
    for package in packages:
        print("\t".join(package))
    return 0


def command_package_action(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        # Recursive NAND/SD deletion can outlast an ordinary control request.
        # Keep discovery/HELLO short and give only the one mutation a bounded
        # completion budget. Never resend a destructive command after timeout.
        timeout = arguments.timeout
        if arguments.package_action in {"archive", "uninstall", "clear-data"}:
            timeout = max(timeout, 120.0)
        client.request(f"PACKAGE {arguments.package_action} {arguments.identity}",
                       timeout=timeout)
    print(f"{arguments.package_action}: {arguments.identity}")
    return 0


def read_package_manifest(source: pathlib.Path) -> bytes:
    """Read bounded metadata without decompressing package contents."""
    if source.is_dir():
        with (source / "manifest.pxm").open("rb") as stream:
            manifest = stream.read(1024 * 1024 + 1)
    else:
        with source.open("rb") as stream:
            header = stream.read(64)
            if len(header) != 64 or header[:4] != b"PXAC" or \
                    struct.unpack_from("<H", header, 8)[0] != 64:
                raise PxaDbError("invalid PXA container header")
            size = struct.unpack_from("<I", header, 16)[0]
            if size < 12 or size > 1024 * 1024:
                raise PxaDbError("invalid PXA container manifest size")
            manifest = stream.read(size)
    if not 12 <= len(manifest) <= 1024 * 1024 or manifest[:4] != b"PXAM" or \
            struct.unpack_from("<I", manifest, 8)[0] != len(manifest) - 12:
        raise PxaDbError("invalid PXA package manifest")
    return manifest


def manifest_records(data: bytes) -> Iterable[tuple[int, bytes]]:
    offset = 0
    while offset < len(data):
        if len(data) - offset < 4:
            raise PxaDbError("truncated PXA package manifest")
        tag, size = struct.unpack_from("<HH", data, offset)
        offset += 4
        if size > len(data) - offset:
            raise PxaDbError("truncated PXA package manifest")
        yield tag & 0x7FFF, data[offset:offset + size]
        offset += size


def package_verification_timeout(source: pathlib.Path) -> float:
    """Budget decoded-file verification, even for a tiny compressed archive."""
    total = 0
    for tag, value in manifest_records(read_package_manifest(source)[12:]):
        if tag != 17:
            continue
        size = None
        for field, data in manifest_records(value):
            if field == 2:
                if size is not None or len(data) != 8:
                    raise PxaDbError("invalid file size in package manifest")
                size = struct.unpack("<Q", data)[0]
        if size is None:
            raise PxaDbError("missing file size in package manifest")
        total += size
    return max(60.0, file_verification_timeout(total))


def package_manifest_identity(source: pathlib.Path) -> str:
    """Read the package ID from bounded manifest metadata, before uploading."""
    identity = None
    for tag, value in manifest_records(read_package_manifest(source)[12:]):
        if tag == 2:
            if identity is not None:
                raise PxaDbError("duplicate package identity in manifest")
            try:
                identity = value.decode("ascii")
            except UnicodeDecodeError as error:
                raise PxaDbError("non-ASCII package identity") from error
    if identity is None:
        raise PxaDbError("package identity missing from manifest")
    return identity


def package_source(package: str, identity_override: str | None) -> tuple[pathlib.Path, str]:
    source = pathlib.Path(package).resolve()
    is_directory_package = (
        source.is_dir()
        and (source / "manifest.pxm").is_file()
        and (source / "signature.pxs").is_file()
    )
    is_container = source.is_file() and source.suffix == ".pxa"
    if not is_directory_package and not is_container:
        raise PxaDbError("package must be a .pxa file or a signed Package directory")
    identity = package_manifest_identity(source)
    if identity_override is not None and identity_override != identity:
        raise PxaDbError("--identity must match the signed package manifest ID")
    if not re.fullmatch(r"[a-z][a-z0-9._-]{0,63}", identity):
        raise PxaDbError(
            "package identity must start with a lowercase ASCII letter and contain at most 64 "
            "lowercase ASCII letters, digits, '.', '_' or '-'"
        )
    return source, identity


class NormalFsClient:
    def __init__(self, client: PxaDbClient) -> None:
        self.client = client

    def close(self) -> None:
        self.client.close()

    def list(self, remote_path: str) -> list[tuple[str, int, str]]:
        frames = self.client.request(f"FSLIST {client_encode_path(remote_path)}", timeout=10.0)
        entries: list[tuple[str, int, str]] = []
        for frame in frames:
            if frame.kind != "ENTRY":
                continue
            kind, size, name = frame.payload.split("\t", 2)
            entries.append((kind, int(size), name))
        return entries

    def _expected_digest(self, remote_path: str,
                         expected_size: int | None = None) -> tuple[str | None, int | None]:
        properties = info_properties(self.client.device_info)
        if properties.get("fs_sha256") != "1":
            return None, None
        timeout = max(60.0, getattr(self.client, "timeout", 0.0))
        if expected_size is not None:
            timeout = max(timeout, file_verification_timeout(expected_size))
        # A peer that advertises digests must provide one. A link timeout is
        # not permission to publish an unverified backup of a package/save.
        frames = self.client.request(
            f"FSSHA {client_encode_path(remote_path)}", timeout=timeout
        )
        digest = info_properties(frames[-1].payload)
        sha = digest.get("sha256", "")
        try:
            size = int(digest["bytes"])
            if size < 0 or re.fullmatch(r"[0-9a-fA-F]{64}", sha) is None:
                raise ValueError()
        except (KeyError, ValueError) as error:
            raise PxaDbError("invalid file digest from device") from error
        return sha.lower(), size

    def _append_data_frame(self, frame: Frame, output: bytearray,
                           require_offset: bool = True) -> bool:
        """Append one DATA frame; False means the frame must be re-requested.

        Firmware with paced reads tags every frame with its byte offset and a
        CRC32; older firmware streams bare base64 chunks without either.
        """
        offset_text, separator, rest = frame.payload.partition("\t")
        if not separator:
            if require_offset:
                return False
            try:
                output.extend(
                    base64.b64decode(frame.payload.encode("ascii"), validate=True)
                )
            except ValueError:
                return False
            return True
        crc_text, crc_separator, encoded = rest.partition("\t")
        if not crc_separator:
            crc_text = None
            encoded = rest
        try:
            offset = int(offset_text)
        except ValueError:
            return False
        if offset < len(output):
            return True
        if offset > len(output):
            return False
        try:
            chunk = base64.b64decode(encoded.encode("ascii"), validate=True)
        except ValueError:
            return False
        if crc_text is not None:
            try:
                expected_crc = int(crc_text, 16)
            except ValueError:
                return False
            if zlib.crc32(chunk) & 0xFFFFFFFF != expected_crc:
                return False
        output.extend(chunk)
        return True

    def _download_windowed(self, remote_path: str,
                           expected_size: int | None,
                           progress: Callable[[int, int | None], None] | None = None
                           ) -> bytearray:
        # One FSREAD carries a bounded window of offset tagged DATA frames.
        # The host truncates to the first gap and re-requests that offset, so
        # a lossy link costs one window instead of the whole file.
        encoded_path = client_encode_path(remote_path)
        output = bytearray()
        failures = 0
        while True:
            try:
                frames = self.client.request(
                    f"FSREAD {encoded_path} {len(output)}", timeout=3.0
                )
            except PxaDbError as error:
                # Device-level rejections are permanent; only link-level stalls
                # are worth retrying.
                if str(error) in {"unknown_command", "file_not_found",
                                  "invalid_path", "file_open_failed",
                                  "invalid_offset", "file_read_failed",
                                  "seek_failed"}:
                    raise
                failures += 1
                if failures > 20:
                    raise PxaDbError(
                        f"file read stalled after {failures} retries: {error}"
                    ) from error
                continue
            progressed = False
            truncated = False
            for frame in frames:
                if frame.kind != "DATA":
                    continue
                before = len(output)
                if not self._append_data_frame(frame, output):
                    del output[before:]
                    truncated = True
                    break
                progressed = progressed or len(output) > before
            if progressed and progress is not None:
                progress(len(output), expected_size)
            if expected_size is not None and len(output) > expected_size:
                raise PxaDbError(
                    f"file size mismatch: expected {expected_size}, got {len(output)}"
                )
            if expected_size is not None and len(output) == expected_size:
                break
            status = frames[-1].payload if frames else ""
            if status == "eof" and not truncated:
                if expected_size is not None and len(output) != expected_size:
                    raise PxaDbError(
                        f"file size mismatch: expected {expected_size}, got {len(output)}"
                    )
                break
            if not progressed:
                failures += 1
                if failures > 20:
                    raise PxaDbError(
                        "file read stalled; the link keeps losing frames"
                    )
                continue
            failures = 0
        return output

    def _download_burst(self, remote_path: str, expected_size: int | None,
                        progress: Callable[[int, int | None], None] | None = None
                        ) -> bytearray:
        """Legacy FSGET burst used when the device has no FSREAD command."""
        frames = self.client.request(
            f"FSGET {client_encode_path(remote_path)}", timeout=120.0
        )
        output = bytearray()
        for frame in frames:
            if frame.kind != "DATA":
                continue
            if not self._append_data_frame(frame, output, require_offset=False):
                raise PxaDbError("file chunk stream is not contiguous")
        if expected_size is not None and len(output) != expected_size:
            raise PxaDbError(
                f"file size mismatch: expected {expected_size}, got {len(output)}"
            )
        if progress is not None:
            progress(len(output), expected_size)
        return output

    def get(self, remote_path: str, destination: pathlib.Path,
            progress: Callable[[int, int | None], None] | None = None) -> None:
        expected_sha, expected_size = self._expected_digest(remote_path)
        attempts = 3 if expected_sha is not None else 1
        last_error: PxaDbError | None = None
        for attempt in range(1, attempts + 1):
            try:
                data = self._download_windowed(remote_path, expected_size,
                                               progress)
            except PxaDbError as error:
                if "unknown_command" not in str(error):
                    last_error = error
                    # Repeating a request cannot change an explicit rejection
                    # such as invalid_path; only the link is worth retrying.
                    if attempt == attempts or isinstance(error, PxaDbRejectedError):
                        raise
                    print(
                        f"file read interrupted ({error}); retrying "
                        f"({attempt}/{attempts})",
                        file=sys.stderr,
                        flush=True,
                    )
                    continue
                # Device firmware predates the paced read command.
                data = self._download_burst(remote_path, expected_size, progress)
            if expected_sha is None:
                destination.write_bytes(data)
                return
            actual = hashlib.sha256(data).hexdigest()
            if actual == expected_sha:
                destination.write_bytes(data)
                return
            last_error = PxaDbError(
                "file transfer checksum mismatch "
                f"(expected {expected_sha}, got {actual})"
            )
            if attempt < attempts:
                print(
                    f"{last_error}; retrying ({attempt}/{attempts})",
                    file=sys.stderr,
                    flush=True,
                )
        assert last_error is not None
        raise last_error

    def put(self, source: pathlib.Path, remote_path: str,
            progress: Callable[[int, int], None] | None = None, *, stream_install: bool = False,
            stream_volume: int | None = None) -> None:
        try:
            self._put(source, remote_path, progress, stream_install=stream_install, stream_volume=stream_volume)
        except PxaDbRejectedError as error:
            if str(error) == "insufficient_memory":
                raise PxaDbError("insufficient installation memory; close other apps or rebuild with --chunk-size 4096") from error
            raise
        finally:
            if getattr(self.client, "fast_upload_active", False):
                pending_error = sys.exc_info()[0] is not None
                try:
                    self.client.cancel_fast_upload()
                except Exception:
                    if not pending_error:
                        raise

    def _put(self, source: pathlib.Path, remote_path: str,
             progress: Callable[[int, int], None] | None = None, *, stream_install: bool = False,
             stream_volume: int | None = None) -> None:
        if stream_volume is not None and (not stream_install or stream_volume <= 0):
            raise PxaDbError("stream volume requires a positive mount epoch and streamed installation")
        total = source.stat().st_size
        digest = file_sha256(source)
        properties = info_properties(self.client.device_info)
        if stream_install:
            check_container_features(self.client, source)
        offset_transfer = properties.get("fs_offset") == "1"
        chunk_crc32 = offset_transfer and properties.get("fs_chunk_crc32") == "1"
        binary_transfer = getattr(self.client, "binary_transport", None) is not None
        bulk_transfer = (not binary_transfer and properties.get("fs_bulk_cobs") == "1"
                         and os.environ.get("PXADB_BULK", "1") != "0")
        fast_transfer = (bulk_transfer and properties.get("fs_fast") == "1"
                         and os.environ.get("PXADB_FAST", "1") != "0")
        resumable_fast = properties.get("fs_fast_resume") == "1"
        try:
            offered_fast = min(3840, int(properties.get("max_fast", "2048")))
            # Leave room in the UART receive ring while streaming writes to
            # flash. A lost full-size frame otherwise costs a 10 s timeout.
            default_fast = offered_fast
            if stream_install and properties.get("transport") == "uart":
                default_fast = min(offered_fast, 1920)
            requested_fast = int(os.environ.get("PXADB_TRANSFER_CHUNK", str(default_fast)))
            if not 256 <= requested_fast <= 3840 or offered_fast < 256:
                raise ValueError()
            requested_fast = min(offered_fast, requested_fast)
        except ValueError as error:
            raise PxaDbError("PXADB_TRANSFER_CHUNK must be between 256 and 3840") from error
        try:
            chunk_size = int(properties.get("max_chunk", "192"))
        except ValueError:
            chunk_size = 192
        text_chunk_limit = chunk_size if chunk_size > 0 else 192
        if bulk_transfer:
            try:
                chunk_size = min(16 * 1024, int(properties.get("max_bulk", "0")))
            except ValueError:
                chunk_size = 0
            if chunk_size <= 0:
                raise PxaDbError("invalid bulk transfer capability")
        elif binary_transfer:
            chunk_size = min(64 * 1024, chunk_size)
        else:
            upload_profile = getattr(self.client, "upload_profile", "unknown")
            default_chunk = {"usb": 256, "uart": 512}.get(upload_profile, 64)
            try:
                requested_chunk = int(os.environ.get("PXADB_UART_UPLOAD_CHUNK",
                                                     str(default_chunk)))
            except ValueError as error:
                raise PxaDbError("PXADB_UART_UPLOAD_CHUNK must be a positive integer") from error
            if requested_chunk <= 0:
                raise PxaDbError("PXADB_UART_UPLOAD_CHUNK must be a positive integer")
            chunk_size = min(chunk_size, requested_chunk)
        if chunk_size <= 0:
            chunk_size = 192
        last_progress = -1
        recoveries = 0
        last_recovery_offset = 0
        fast_retry_available = True
        # FSPUT can validate an already-present file; the final data reply
        # follows the device's full SHA-256 pass. Budget that pass for large
        # removable-media files without relaxing ordinary data acknowledgements.
        verify_timeout = max(getattr(self.client, "timeout", 0.0),
                             file_verification_timeout(total))
        upload_command = (stream_upload_command(self.client, source, remote_path, total, digest, stream_volume)
                          if stream_install else f"FSPUT {client_encode_path(remote_path)} {total} {digest}")

        def report_progress(done: int) -> None:
            nonlocal last_progress
            if progress is not None:
                progress(done, total)
                return
            percent = 100 if total == 0 else done * 100 // total
            percent = min(100, (percent // 10) * 10)
            if percent > last_progress:
                print(f"upload {percent}%", file=sys.stderr, flush=True)
                last_progress = percent

        def begin_upload() -> Frame:
            nonlocal recoveries
            while True:
                try:
                    frames = begin_file_upload(self.client, upload_command, timeout=verify_timeout)
                    return frames[-1]
                except PxaDbRejectedError:
                    raise
                except PxaDbError:
                    recoveries += 1
                    if recoveries >= 3:
                        raise
                    time.sleep(0.1)

        if progress is None:
            print(f"uploading {source} -> PXA storage/{remote_path} ({total} bytes)",
                  file=sys.stderr, flush=True)
        terminal = begin_upload()
        if fast_transfer and terminal.kind == "READY":
            try:
                chunk_size = self.client.start_fast_upload(requested_fast)
                print(f"binary transfer: {properties.get('transport', 'serial')}, chunk={chunk_size}, window=1",
                      file=sys.stderr, flush=True)
            except PxaDbRejectedError as error:
                if str(error) != "bulk_no_memory":
                    raise
                self.client.fast_upload_active = False
                fast_transfer = bulk_transfer = False
                chunk_size = min(256, text_chunk_limit)
        with source.open("rb") as input_file:
            while terminal.kind == "READY":
                try:
                    remaining = int(terminal.payload)
                except ValueError as error:
                    raise PxaDbError("invalid upload state from device") from error
                if remaining < 0 or remaining > total:
                    raise PxaDbError("device reported an invalid upload offset")
                offset = total - remaining
                input_file.seek(offset)
                chunk = input_file.read(min(chunk_size, remaining))
                if not chunk:
                    raise PxaDbError("device requested more data than the source contains")
                try:
                    if fast_transfer:
                        frames = self.client.send_fast_upload(offset, chunk,
                            verify_timeout if len(chunk) == remaining else 10.0)
                    elif bulk_transfer:
                        frames = self.client.send_bulk_upload(offset, chunk,
                            verify_timeout if len(chunk) == remaining else 10.0)
                    elif binary_transfer:
                        frames = self.client.send_binary_upload(offset, chunk)
                    else:
                        encoded = base64.b64encode(chunk).decode("ascii")
                        if chunk_crc32:
                            checksum = zlib.crc32(chunk) & 0xffffffff
                            command = f"FSDATA2 {offset} {checksum:08x} {encoded}"
                        else:
                            command = (f"FSDATA {offset} {encoded}" if offset_transfer
                                       else f"FSDATA {encoded}")
                        frames = self.client.request_until(
                            command, {"READY", "OK"},
                            timeout=verify_timeout if len(chunk) == remaining else 10.0
                        )
                    terminal = frames[-1]
                except PxaDbError as error:
                    reason = str(error)
                    recoverable = not isinstance(error, PxaDbRejectedError) or reason in {
                        "invalid_offset", "offset_mismatch", "invalid_file_chunk",
                        "chunk_checksum_mismatch", "invalid_chunk_checksum", "bulk_timeout", "bulk_no_memory"
                    }
                    retry_fast = (fast_transfer and offset_transfer and fast_retry_available
                                  and chunk_size > 256 and reason != "bulk_no_memory")
                    if fast_transfer:
                        if resumable_fast and recoverable:
                            self.client.pause_fast_upload()
                        else:
                            self.client.cancel_fast_upload()
                        fast_transfer = False
                    if not recoverable:
                        raise
                    # Count failures without meaningful confirmed progress.
                    # An isolated lost UART reply every few MiB must not make
                    # a large resumable transfer exhaust a file-wide budget.
                    if offset_transfer and offset >= last_recovery_offset + 64 * 1024:
                        recoveries = 0
                    last_recovery_offset = offset
                    recoveries += 1
                    if recoveries >= 3:
                        raise
                    if retry_fast:
                        # One isolated lost reply must not force the rest of a
                        # large file through tiny base64 commands. Confirm the
                        # receiver's offset before renegotiating a smaller buffer.
                        # This opportunity is file-wide, independent of the
                        # progress-based retry budget below.
                        fast_retry_available = False
                        chunk_size = max(256, chunk_size // 2)
                    elif bulk_transfer:
                        # A noisy UART or constrained device keeps the legacy
                        # checked path as a bounded recovery option.
                        bulk_transfer = False
                        chunk_size = min(256, text_chunk_limit)
                    if not retry_fast and not binary_transfer and (reason == "invalid_file_chunk" or
                                                not isinstance(error, PxaDbRejectedError)):
                        # Corrupted lines or lost replies suggest smaller UART
                        # bursts. Resume at the confirmed offset; the full file
                        # digest still gates acceptance of every retry.
                        chunk_size = max(1, chunk_size // 2)
                    print(f"upload recovery {recoveries}/2: {reason}; "
                          f"sent_offset={offset}; confirming offset, "
                          f"{'binary retry ' if retry_fast else ''}chunk={chunk_size}",
                          file=sys.stderr, flush=True)
                    # The digest identifies an upload. A new device resumes at
                    # its confirmed offset; legacy firmware restarts safely.
                    terminal = begin_upload()
                    if retry_fast and terminal.kind == "READY":
                        try:
                            chunk_size = self.client.start_fast_upload(chunk_size)
                            fast_transfer = True
                            print(f"binary transfer resumed: remaining={terminal.payload}, "
                                  f"chunk={chunk_size}, window=1", file=sys.stderr, flush=True)
                        except PxaDbError as negotiation_error:
                            if (isinstance(negotiation_error, PxaDbRejectedError)
                                    and str(negotiation_error) != "bulk_no_memory"):
                                raise
                            # A missing negotiation ACK can leave the peer in
                            # binary mode. Cancel and reconfirm its offset before
                            # falling back; never send text into an uncertain mode.
                            if resumable_fast:
                                self.client.pause_fast_upload()
                            else:
                                self.client.cancel_fast_upload()
                            bulk_transfer = False
                            chunk_size = min(128, text_chunk_limit)
                            print(f"binary retry unavailable: {negotiation_error}; "
                                  f"confirming offset, text chunk={chunk_size}",
                                  file=sys.stderr, flush=True)
                            terminal = begin_upload()
                    continue
                report_progress(offset + len(chunk))
        if terminal.kind != "OK":
            raise PxaDbError("file upload did not complete")
        if progress is not None:
            progress(total, total)
        elif last_progress < 100:
            print("upload 100%", file=sys.stderr, flush=True)

    def mkdir(self, remote_path: str) -> None:
        self.client.request(f"FSMKDIR {client_encode_path(remote_path)}", timeout=10.0)

    def move(self, source: str, destination: str) -> None:
        self.client.request(
            f"FSMOVE {client_encode_path(source)} {client_encode_path(destination)}",
            timeout=10.0,
        )

    def remove(self, remote_path: str) -> None:
        self.client.request(f"FSRM {client_encode_path(remote_path)}", timeout=30.0)


def open_file_client(port: str | None, timeout: float,
                     stream_logs: bool = False):
    return NormalFsClient(open_client(resolve_pxadb_port(port, timeout), timeout,
                                      stream_logs))


def fs_mkdir(client: NormalFsClient, remote_path: str) -> None:
    client.mkdir(remote_path)


def fs_remove(client: NormalFsClient, remote_path: str, timeout: float) -> None:
    client.remove(remote_path)


def command_fs(arguments: argparse.Namespace) -> int:
    client = open_file_client(arguments.port, arguments.timeout,
                              arguments.logcat)
    try:
        if arguments.fs_action == "ls":
            for kind, size, name in client.list(arguments.path):
                print(f"{kind}\t{size}\t{name}")
        elif arguments.fs_action == "push":
            source = pathlib.Path(arguments.local)
            if arguments.recursive:
                print(f"pushed {fs_push_tree(client, source, arguments.remote)} files")
            elif source.is_dir():
                raise PxaDbError(f"{source} is a directory; use --recursive")
            else:
                client.put(source, arguments.remote)
        elif arguments.fs_action == "pull":
            if arguments.recursive:
                count = fs_pull_tree(client, arguments.remote, pathlib.Path(arguments.local))
                print(f"pulled {count} files")
            else:
                client.get(arguments.remote,
                           fs_pull_destination(arguments.remote, arguments.local))
        elif arguments.fs_action == "rm":
            fs_remove(client, arguments.remote, arguments.timeout)
        elif arguments.fs_action == "rmtree":
            # A large tree takes the device far longer than one short request.
            fs_remove_tree(client, arguments.remote, max(arguments.timeout, 60.0),
                           strict=True)
        elif arguments.fs_action == "mkdir":
            fs_mkdir(client, arguments.remote)
        elif arguments.fs_action == "move":
            client.move(arguments.source, arguments.destination)
        elif arguments.fs_action == "unlock":
            frames = client.client.request(
                f"FSUNLOCK {arguments.minutes}", timeout=10.0
            )
            print(f"unlocked: {frames[-1].payload}")
        elif arguments.fs_action == "lock":
            frames = client.client.request("FSLOCK", timeout=10.0)
            print(f"locked: {frames[-1].payload}")
    finally:
        client.close()
    return 0


def client_encode_path(path: str) -> str:
    normalized = path.strip("/") or "."
    if ".." in normalized.split("/"):
        raise PxaDbError("path must remain inside PXA storage")
    return base64.b64encode(normalized.encode("utf-8")).decode("ascii")


def iter_package_files(directory: pathlib.Path) -> Iterable[pathlib.Path]:
    for path in sorted(directory.rglob("*")):
        if path.is_file():
            yield path


def fs_remove_tree(client: NormalFsClient, path: str, timeout: float, *,
                   strict: bool = False) -> None:
    """Remove a staged tree. The device command removes it in one transaction;
    older firmware falls back to a recursive entry-by-entry removal.

    Install cleanup is best effort. An explicit user request passes strict so
    a rejected or incomplete removal is reported instead of looking successful.
    """
    try:
        client.client.request(f"FSRMTREE {client_encode_path(path)}",
                              timeout=timeout)
        return
    except PxaDbError as error:
        if "unknown_command" not in str(error):
            if strict:
                raise
            return
    try:
        entries = client.list(path)
    except Exception:
        if strict:
            raise
        return
    for kind, _size, name in entries:
        child = f"{path.rstrip('/')}/{name}"
        if kind == "D":
            fs_remove_tree(client, child, timeout, strict=strict)
        else:
            try:
                fs_remove(client, child, timeout)
            except Exception:
                if strict:
                    raise
    try:
        fs_remove(client, path, timeout)
    except Exception:
        if strict:
            raise


def fs_push_tree(client: NormalFsClient, source: pathlib.Path, remote_path: str) -> int:
    """Copy the contents of a local directory into remote_path."""
    if not source.is_dir():
        raise PxaDbError(f"not a directory: {source}")
    root = remote_path.rstrip("/")
    entries = sorted(source.rglob("*"))
    # A link can point outside the tree or back into it; ask for real files.
    for entry in entries:
        if entry.is_symlink() or not (entry.is_dir() or entry.is_file()):
            raise PxaDbError(f"only regular files and directories can be pushed: {entry}")
    if root:
        client.mkdir(root)
    count = 0
    for entry in entries:
        relative = entry.relative_to(source).as_posix()
        remote = f"{root}/{relative}" if root else relative
        if entry.is_dir():
            client.mkdir(remote)
        else:
            client.put(entry, remote)
            count += 1
    return count


def safe_local_name(name: str) -> bool:
    """True if a name reported by the device is one component on this system."""
    return (name not in {"", ".", ".."} and "\0" not in name and
            pathlib.PurePath(name).name == name and
            not (os.name == "nt" and ":" in name))


def fs_pull_tree(client: NormalFsClient, remote_path: str, destination: pathlib.Path) -> int:
    """Copy the contents of remote_path into a local directory."""
    root = remote_path.rstrip("/")
    entries = client.list(root or ".")
    destination.mkdir(parents=True, exist_ok=True)
    count = 0
    for kind, _size, name in entries:
        if not safe_local_name(name):
            raise PxaDbError(f"device reported an unsafe file name: {name!r}")
        remote = f"{root}/{name}" if root and root != "." else name
        if kind == "D":
            count += fs_pull_tree(client, remote, destination / name)
        else:
            print(f"downloading {remote}", file=sys.stderr, flush=True)
            client.get(remote, destination / name)
            count += 1
    return count


def fs_pull_destination(remote_path: str, local: str) -> pathlib.Path:
    """Resolve a pull target before the transfer, like cp does."""
    destination = pathlib.Path(local)
    if destination.is_dir():
        name = remote_path.rstrip("/").rpartition("/")[2]
        if not safe_local_name(name):
            raise PxaDbError("name the local file to write")
        destination /= name
    if not destination.parent.is_dir():
        raise PxaDbError(f"local directory does not exist: {destination.parent}")
    return destination


def stream_container_prefix(source: pathlib.Path) -> int:
    if not source.is_file():
        return 0
    with source.open("rb") as stream:
        header = stream.read(64)
    if len(header) != 64 or header[:4] != b"PXAC" or struct.unpack_from("<H", header, 6)[0] != 2:
        return 0
    return 64 + struct.unpack_from("<I", header, 16)[0] + 216 + struct.unpack_from("<I", header, 56)[0]


def begin_file_upload(client: PxaDbClient, command: str, timeout: float) -> list[Frame]:
    """Wait for deferred cleanup to release its namespace before creating one."""
    return client.request_until(command, {"READY", "OK"}, timeout=max(timeout, 30))


def install_label_arguments(client: PxaDbClient, source: pathlib.Path) -> str:
    if info_properties(client.device_info).get("package_install_meta") != "1":
        return ""

    def encode(text: bytes, limit: int) -> str:
        clean = "".join(character if not unicodedata.category(character).startswith("C") else " "
                        for character in text.decode("utf-8", "replace"))
        bounded = " ".join(clean.split()).encode("utf-8")[:limit].decode("utf-8", "ignore")
        return base64.b64encode(bounded.encode("utf-8")).decode("ascii") or "-"

    fields = dict(manifest_records(read_package_manifest(source)[12:]))
    return f" {encode(fields.get(4) or fields.get(2, b''), 128)} {encode(fields.get(3, b''), 64)}"


def stream_upload_command(client: PxaDbClient, source: pathlib.Path,
                          remote: str, total: int, digest: str, epoch: int | None) -> str:
    command = f"FSINSTALL {client_encode_path(remote)} {total} {digest}"
    metadata = install_label_arguments(client, source)
    if epoch is not None or metadata:
        command += f" {epoch if epoch is not None else '-'}"
    return command + metadata


def check_container_features(client: PxaDbClient, source: pathlib.Path) -> None:
    if not source.is_file():
        return
    with source.open("rb") as file:
        header = file.read(64)
    if len(header) != 64 or header[:4] != b"PXAC":
        return
    properties = info_properties(client.device_info)
    minor = struct.unpack_from("<H", header, 6)[0]
    if minor == 1 and properties.get("package_legacy", "1") == "0":
        raise PxaDbError("legacy Container 0.1 support is disabled on this firmware; rebuild the app with the current SDK or enable CONFIG_PXA_ENABLE_LEGACY_CONTAINER")
    if minor != 2:
        return
    codec, bits = struct.unpack_from("<HH", header, 12)
    if properties.get("package_stream") != "2":
        raise PxaDbError("Container 0.2 requires newer firmware; update firmware or rebuild with --legacy (PXA_CONTAINER_STREAM=0)")
    codecs = properties.get("package_codecs", "0,1").split(",")
    if str(codec) not in codecs:
        raise PxaDbError(f"device does not support package codec {codec}; update firmware or rebuild with --codec lz4")
    if bits not in (12, 14, 15) or (1 << bits) > int(properties.get("package_max_block", "32768")):
        raise PxaDbError("package block exceeds device limit; rebuild with --chunk-size 4096")


def package_storage_required(source: pathlib.Path) -> tuple[int, int]:
    """Estimate peak LittleFS usage: staged input plus a new installed tree.

    Mirror the firmware install-space budget (4096-byte blocks, CTZ pointers,
    file metadata, unique directory pairs and 128 KiB commit headroom).
    Existing app files remain live until commit, including during upgrades.
    This is an admission estimate; device signature verification stays final.
    """
    block, payload = 4096, 4096 - 64

    def file_bytes(size: int) -> int:
        return ((size + payload - 1) // payload + 1) * block

    manifest = read_package_manifest(source)
    install = 128 * 1024 + len(manifest) + 4 * block
    directories: set[bytes] = set()
    for tag, value in manifest_records(manifest[12:]):
        if tag != 17:
            continue
        path, size = None, None
        for field, content in manifest_records(value):
            if field == 1:
                if path is not None:
                    raise PxaDbError("duplicate file path in package manifest")
                path = content
            elif field == 2:
                if size is not None or len(content) != 8:
                    raise PxaDbError("invalid file size in package manifest")
                size = struct.unpack("<Q", content)[0]
        if not path or size is None:
            raise PxaDbError("missing file path or size in package manifest")
        install += file_bytes(size)
        directories.update(path[:i] for i, byte in enumerate(path) if byte == ord("/"))
    install += len(directories) * 2 * block
    if source.is_file():
        upload = file_bytes(source.stat().st_size) + 4 * block
    else:
        files = list(iter_package_files(source))
        staged_directories = {parent for file in files
                              for parent in file.relative_to(source).parents
                              if parent != pathlib.Path(".")}
        upload = sum(file_bytes(file.stat().st_size) for file in files)
        upload += (len(staged_directories) + 2) * 2 * block
    return upload, install


def check_package_storage(client: NormalFsClient, source: pathlib.Path) -> dict[str, str]:
    # Format/codec checks also apply to hosts without storage telemetry, and
    # must run before creating or deleting any receiving candidate.
    check_container_features(client.client, source)
    frames = client.client.request("INFO")
    properties = {}
    for frame in frames:
        if frame.kind == "OK":
            properties.update(info_properties(frame.payload))
    # Older firmware and desktop simulators do not expose LittleFS metrics.
    if "storage_free" not in properties:
        return properties
    try:
        free = int(properties["storage_free"])
        if free < 0:
            raise ValueError
    except ValueError as error:
        raise PxaDbError("invalid device storage information") from error
    upload, install = package_storage_required(source)
    stream_prefix = stream_container_prefix(source)
    if stream_prefix:
        if info_properties(client.client.device_info).get("package_stream") != "2":
            raise PxaDbError("this device needs newer firmware for streamable PXA packages; use a legacy package")
        upload = ((stream_prefix + 4031) // 4032 + 3) * 4096
    if source.is_dir() and properties.get("package_directory_adopt") == "1":
        # Firmware adopts an inbox directory by rename. Its decoded payload
        # is already included in upload; only commit/compaction headroom is
        # needed afterwards. Legacy firmware still requires the second copy.
        install = 128 * 1024
    required = upload + install
    if required > free:
        mib = 1024 * 1024
        raise PxaDbError(
            f"insufficient device storage: free={free / mib:.2f} MiB; "
            f"upload needs about {upload / mib:.2f} MiB and installation "
            f"another {install / mib:.2f} MiB "
            f"(peak={required / mib:.2f} MiB). "
            f"Free at least {(required - free) / mib:.2f} MiB by uninstalling "
            "apps you no longer need, then retry. Upload has not started."
        )
    return properties


def stage_package_files(client: "NormalFsClient", source: pathlib.Path,
                        identity: str, timeout: float, *, publish: bool = True,
                        compatibility_checked: bool = False) -> None:
    """Receive into an invisible candidate on capable hosts.

    Explicit staging publishes a fully verified offline package. Installers can
    defer publication until PACKAGE deploy on this same connection, so losing
    the connection also discards a complete but uncommitted upload.
    """
    check_container_features(client.client,source)
    if not compatibility_checked:
        compatibility_admission(package_compatibility(client.client, source))
    properties = check_package_storage(client, source)
    receiving = properties.get("package_receive") == "1"
    try:
        if not publish and info_properties(client.client.device_info).get("package_install_ui") == "1":
            total = sum(path.stat().st_size for path in iter_package_files(source)) if source.is_dir() else source.stat().st_size
            if total:
                client.client.request(f"PACKAGE receive-progress {total}"
                                      + install_label_arguments(client.client, source))
        _stage_package_files(client, source, identity, timeout, receiving)
        if receiving and publish:
            client.client.request(f"PACKAGE publish {identity}",
                                  timeout=max(timeout, package_verification_timeout(source)))
    except BaseException:
        # Also handles Ctrl-C. A disconnected capable host removes its reserved
        # candidates on session timeout/cold start; cleanup here is best-effort.
        try:
            client.client.request("FSABORT", timeout=5.0)
        except Exception:
            pass
        root = f"pxa-state/inbox/{'.receiving-' if receiving else ''}{identity}"
        try:
            fs_remove_tree(client, root, timeout)
        except Exception:
            pass
        try:
            fs_remove(client, root + ".pxa", timeout)
        except Exception:
            pass
        raise


def _stage_package_files(client: "NormalFsClient", source: pathlib.Path,
                         identity: str, timeout: float, receiving: bool) -> None:
    """Stage one package through an already open file client.

    The GUI owns the only connection to a device, so package installation
    stages through the client it already holds instead of opening a second one.
    """
    inbox = "pxa-state/inbox"
    root = f"{inbox}/{'.receiving-' if receiving else ''}{identity}"
    for directory in ("pxa-state", inbox):
        try:
            fs_mkdir(client, directory)
        except Exception:
            pass
    if source.is_file():
        remote = f"{root}.pxa"
        # A stale directory with the same identity must go too: the inbox
        # scanner would otherwise keep whichever source it reads first.
        fs_remove_tree(client, root, timeout)
        try:
            fs_remove(client, remote, timeout)
        except Exception:
            pass
        streaming = receiving and stream_container_prefix(source) and info_properties(client.client.device_info).get("package_stream") == "2"
        if streaming:
            client.put(source, root, stream_install=True)
        else:
            client.put(source, remote)
        return
    # A prior single-file upload uses the same identity with a .pxa
    # suffix. Remove it before publishing a directory package so inbox
    # scanning cannot select the stale source first.
    try:
        fs_remove(client, f"{root}.pxa", timeout)
    except Exception:
        pass
    fs_remove_tree(client, root, timeout)
    current = ""
    for segment in root.split("/"):
        current = segment if not current else f"{current}/{segment}"
        try:
            fs_mkdir(client, current)
        except Exception:
            pass
    directories = sorted({parent for path in iter_package_files(source)
                          for parent in path.relative_to(source).parents
                          if parent != pathlib.Path(".")})
    for directory in directories:
        relative = directory.as_posix()
        try:
            fs_mkdir(client, f"{root}/{relative}")
        except Exception:
            pass
    for path in iter_package_files(source):
        relative = path.relative_to(source).as_posix()
        client.put(path, f"{root}/{relative}")


def stage_package(source: pathlib.Path, identity: str, port: str | None,
                  timeout: float, stream_logs: bool = False) -> None:
    client = open_file_client(port, timeout, stream_logs)
    try:
        stage_package_files(client, source, identity, timeout)
    finally:
        client.close()


@contextlib.contextmanager
def package_http_source(source: pathlib.Path, device_ip: str):
    """Expose one file to one device for this transfer, with a random URL.

    Bind only the interface routing to the device. No directory listing or
    arbitrary path access, and close active responses when cancelled.
    """
    address = ipaddress.IPv4Address(device_ip)
    if address.is_unspecified or address.is_multicast:
        raise PxaDbError("invalid device network address")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((str(address), 9))  # Route lookup; sends no datagram.
        local_ip = route.getsockname()[0]
    endpoint = "/" + secrets.token_urlsafe(24) + ".pxa"
    active: set[socket.socket] = set()
    lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def setup(self):
            super().setup()
            self.connection.settimeout(15)
            with lock:
                active.add(self.connection)

        def finish(self):
            try:
                super().finish()
            finally:
                with lock:
                    active.discard(self.connection)

        def log_message(self, *_args):
            pass  # Do not log the capability URL.

        def do_GET(self):
            if self.client_address[0] != str(address) or self.path != endpoint:
                self.send_error(404)
                return
            try:
                with source.open("rb") as file:
                    remaining = os.fstat(file.fileno()).st_size
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Length", str(remaining))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    while remaining:
                        data = file.read(min(65536, remaining))
                        if not data:
                            break
                        self.wfile.write(data)
                        remaining -= len(data)
            except OSError:
                pass  # Disconnect/cancellation is reported by the device.
            finally:
                self.close_connection = True

    server = http.server.ThreadingHTTPServer((local_ip, 0), Handler)
    worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": .05}, daemon=True)
    worker.start()
    try:
        yield f"http://{local_ip}:{server.server_address[1]}{endpoint}"
    finally:
        server.shutdown()
        with lock:
            for connection in active:
                try:
                    connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
        server.server_close()
        worker.join(timeout=2)


def fetch_package_stream(client: PxaDbClient, source: pathlib.Path, remote: str,
                         epoch: int, via: str) -> bool:
    properties = info_properties(client.device_info)
    native_usb = properties.get("transport") in {"usb-cdc", "usb-jtag"}
    if via == "usb" and not native_usb:
        raise PxaDbError("selected device uses a USB-to-UART bridge; native USB transfer is unavailable")
    if via in {"serial", "usb"} or (via == "auto" and
            (properties.get("transport") == "lan" or (native_usb and properties.get("fs_fast") == "1"))):
        return False
    if info_properties(client.device_info).get("stream_fetch") != "1":
        if via == "wifi":
            raise PxaDbError("device firmware does not support Wi-Fi package transfer")
        return False
    begun = False
    try:
        network = info_properties(client.request("NETINFO")[-1].payload)
        with package_http_source(source, network["ipv4"]) as url:
            total = source.stat().st_size
            command = stream_upload_command(client, source, remote, total, file_sha256(source), epoch)
            frames = begin_file_upload(client, command, timeout=max(client.timeout, 30))
            begun = True
            if frames[-1].kind != "OK":
                print("transferring package over local Wi-Fi", file=sys.stderr, flush=True)
                client.request("FSFETCH " + client_encode_path(url),
                               timeout=max(120, client.timeout, file_verification_timeout(total),
                                           package_verification_timeout(source)))
        return True
    except (PxaDbError, OSError, ValueError, KeyError) as error:
        if begun:
            # The HTTP source is closed before resynchronizing the serial
            # control channel. Never start a second writer over a live fetch.
            client.request("FSABORT", timeout=40)
        if isinstance(error, PxaDbRejectedError) and str(error) == "insufficient_memory":
            raise PxaDbError("insufficient installation memory; close other apps or rebuild with --chunk-size 4096") from error
        if via == "wifi":
            raise PxaDbError(f"Wi-Fi package transfer failed: {error}") from error
        print(f"Wi-Fi transfer unavailable ({error}); using serial", file=sys.stderr, flush=True)
        return False


def device_volumes(client: PxaDbClient) -> list[dict[str, str]]:
    return [info_properties(frame.payload) for frame in client.request("VOLUMES") if frame.kind == "DATA"]


def installable_volume(volume: dict[str, str]) -> bool:
    caps = int(volume.get("capabilities", "0"))
    return (caps & 67 == 67 and volume.get("state") == "2"
            and volume.get("ambiguous") == "0" and bool(volume.get("relative")))


def select_install_volume(client: PxaDbClient, selector: str) -> dict[str, str]:
    candidates = []
    for volume in device_volumes(client):
        if not installable_volume(volume):
            continue
        caps = int(volume["capabilities"])
        if (selector == "sd" and caps & 4) or (selector == "internal" and not caps & 4) or selector == volume["epoch"]:
            candidates.append(volume)
    if len(candidates) != 1:
        raise PxaDbError("select exactly one writable install volume using 'pxadb volumes' and --volume EPOCH")
    return candidates[0]


def streamed_install_space(source: pathlib.Path, prefix: int, volume: dict[str, str]) -> int:
    unit = max(4096, int(volume.get("unit", "4096")))
    # The signed index is removed before commit. A native private volume
    # needs no separately allocated private image. Its 128 KiB working
    # margin already covers the prepared-tree commit reserve.
    index_bytes = ((prefix + unit - 1) // unit + 1) * unit
    commit_bytes = 18 * unit
    margin = 128 * 1024
    native_private = bool(int(volume["capabilities"]) & 128)
    manifest = read_package_manifest(source)
    if native_private:
        required = max(index_bytes + 4 * unit, commit_bytes, margin)
        # The unpacked manifest and signature coexist with the signed index.
        required += ((len(manifest) + unit - 1) // unit + 2) * unit
    else:
        required = max(index_bytes, commit_bytes) + margin + int(volume.get("private_bytes", "0"))
    parents = set()
    for tag, value in manifest_records(manifest[12:]):
        if tag == 17:
            for field, data in manifest_records(value):
                if field == 2 and len(data) == 8:
                    required += ((struct.unpack("<Q", data)[0] + unit - 1) // unit + 1) * unit
                elif field == 1:
                    parents.update(data[:index] for index, byte in enumerate(data) if byte == ord("/"))
    required += len(parents) * unit
    return required


def choose_fresh_install_volume(client: PxaDbClient, source: pathlib.Path) -> str | None:
    properties = info_properties(client.device_info)
    if properties.get("package_location") != "1" or properties.get("package_stream_volume") != "1":
        return None
    prefix = stream_container_prefix(source)
    if not prefix or package_publisher_root(source) is None:
        return None
    candidates = [volume for volume in device_volumes(client) if installable_volume(volume)]
    candidates.sort(key=lambda volume: bool(int(volume["capabilities"]) & 4))
    for volume in candidates:
        if (int(volume.get("known", "0")) & 2 and
                int(volume["free"]) >= streamed_install_space(source, prefix, volume)):
            return volume["epoch"]
    return None


def stage_package_on_volume(client: PxaDbClient, source: pathlib.Path, selector: str,
                            via: str = "auto", *,
                            compatibility_checked: bool = False,
                            progress: Callable[[int, int], None] | None = None) -> tuple[int, str, str]:
    prefix = stream_container_prefix(source)
    if not prefix:
        raise PxaDbError("direct volume installation requires a streamable PXA 0.2 file (PXA_CONTAINER_STREAM=1)")
    if info_properties(client.device_info).get("package_stream_volume") != "1":
        raise PxaDbError("direct volume installation requires newer device firmware")
    check_container_features(client, source)
    if not compatibility_checked:
        compatibility_admission(package_compatibility(client, source))
    volume = select_install_volume(client, selector)
    epoch = int(volume["epoch"])
    required = streamed_install_space(source, prefix, volume)
    if int(volume.get("known", "0")) & 2 and int(volume["free"]) < required:
        raise PxaDbError(f"insufficient device storage on selected volume: needs about {required} bytes")
    relative = volume["relative"]
    remote = ("" if relative == "." else relative + "/") + "PXA/cache/store/.stream-" + secrets.token_hex(4)
    try:
        fetched = fetch_package_stream(client, source, remote, epoch, via)
        if not fetched:
            NormalFsClient(client).put(source, remote, progress=progress,
                                       stream_install=True, stream_volume=epoch)
        native = info_properties(client.device_info).get("transport", "").startswith("usb-")
        return epoch, remote, "wifi" if fetched else "usb" if native else "serial"
    except BaseException:
        try:
            client.request("FSABORT", timeout=40)
        except Exception:
            pass
        raise


def command_volumes(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        for volume in device_volumes(client):
            print(f"{volume['epoch']}\t{volume.get('name', '')}\t{volume.get('path', '')}\tfree={volume.get('free', '?')}")
    return 0


def command_package_stage(arguments: argparse.Namespace) -> int:
    source, identity = package_source(arguments.directory, arguments.identity)
    stage_package(source, identity, arguments.port, arguments.timeout,
                  arguments.logcat)
    print(f"staged {identity}; run: pxadb package install {identity}")
    return 0


def clear_staged_source(client: PxaDbClient, identity: str) -> None:
    """Drop the staged inbox copy after a successful commit.

    The inbox scanner re-verifies every staged container with a full signature
    check after each mutation and at boot, so leaving installed containers in
    the inbox makes every later install and boot progressively slower.
    """
    fs = NormalFsClient(client)
    for name in (identity, ".receiving-" + identity):
        try:
            fs_remove(fs, f"pxa-state/inbox/{name}.pxa", 10.0)
        except Exception:
            pass
        try:
            fs_remove_tree(fs, f"pxa-state/inbox/{name}", 10.0)
        except Exception:
            pass


def package_publisher_root(source: pathlib.Path) -> bytes | None:
    """Read stable publisher metadata; callers still verify the signature."""
    fields = {}
    for tag, value in manifest_records(read_package_manifest(source)[12:]):
        if tag in {1, 10}:
            if tag in fields:
                raise PxaDbError("duplicate publisher metadata in manifest")
            fields[tag] = value
    root = fields.get(1)
    if root is None:
        return None
    if len(root) != 32:
        raise PxaDbError("invalid publisher key in manifest")
    lineage = fields.get(10)
    if lineage is not None:
        # The first link carries the stable root. Metadata alone is not proof
        # of key ownership: verify the complete package before using it to stop
        # an installed application or to authorize an update.
        if (len(lineage) < 96 or lineage[:8] != b"PXKL\x00\x00\x01\x00"
                or struct.unpack_from("<H", lineage, 8)[0] != 16
                or struct.unpack_from("<H", lineage, 10)[0] == 0
                or struct.unpack_from("<I", lineage, 12)[0] != len(lineage) - 16):
            raise PxaDbError("invalid publisher lineage in manifest")
        root = lineage[24:56]
    return root


def package_composite_identity(source: pathlib.Path) -> str:
    root = package_publisher_root(source)
    app_id = package_manifest_identity(source)
    if root is None or not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,63}", app_id):
        raise PxaDbError("package has no valid publisher/application identity")
    return root.hex() + ":" + app_id


def existing_package_volume(client: PxaDbClient, source: pathlib.Path,
                            app_id: str) -> str | None:
    """Return the installed epoch, including '0' for a legacy installation."""
    if info_properties(client.device_info).get("package_location") != "1":
        return None
    root = package_publisher_root(source)
    if root is None:
        return None
    identity = root.hex() + ":" + app_id
    for frame in client.request("PACKAGES"):
        if frame.kind != "PKG":
            continue
        columns = frame.payload.split("\t")
        if len(columns) != 4 or columns[0] != identity:
            continue
        state = info_properties(columns[3])
        if state.get("ambiguous") == "1":
            raise PxaDbError("multiple installations of this identity; select the original --volume explicitly")
        if state.get("installed") != "1" and state.get("archived") != "1":
            continue
        epoch = state.get("volume", "0")
        if not epoch.isdecimal() or int(epoch) >= 1 << 64:
            raise PxaDbError("invalid installed volume returned by device")
        return str(int(epoch))
    return None


def command_package_install(arguments: argparse.Namespace,
                            connection: PxaDbClient | None = None, *,
                            quiet: bool = False,
                            progress: Callable[[int, int], None] | None = None) -> int:
    """Install once, optionally borrowing a caller-owned live connection.

    Borrowing keeps UART bridge reset circuits out of multi-step workflows.
    The caller remains responsible for closing the connection.
    """
    def approve_replacement(client: PxaDbClient, identity: str) -> None:
        if arguments.yes:
            return
        packages = client.request("PACKAGES")
        installed = any(
            frame.kind == "PKG"
            and frame.payload.split("\t", 1)[0].rsplit(":", 1)[-1] == identity
            and "installed=1" in frame.payload.rsplit("\t", 1)[-1].split(";")
            for frame in packages
        )
        if installed:
            if not sys.stdin.isatty():
                raise PxaDbError(
                    "replacing an installed package requires --yes; the file may be a downgrade"
                )
            answer = input(
                "This may downgrade the app or roll back its signer; newer private data may be incompatible. Continue? [y/N] "
            )
            if answer.strip().lower() not in {"y", "yes"}:
                raise PxaDbError("installation cancelled")

    def deploy(client: PxaDbClient, identity: str, timeout: float = 60.0) -> None:
        approve_replacement(client, identity)
        client.request(f"PACKAGE deploy {identity}",
                       timeout=max(arguments.timeout, timeout))

    source = pathlib.Path(arguments.package)
    if arguments.via in {"wifi", "usb"} and not arguments.volume:
        raise PxaDbError(f"--via {arguments.via} requires --volume sd, internal, or a mount epoch")
    if arguments.volume and not source.is_file():
        raise PxaDbError("--volume requires a local streamable .pxa file")
    if source.is_dir() or source.is_file():
        local_package, identity = package_source(arguments.package, arguments.identity)
        deploy_timeout = max(arguments.timeout, package_verification_timeout(local_package))
        # A slow SD verification must not extend device discovery or ordinary
        # control requests. Only the commit receives the decoded-size budget.
        control_timeout = max(arguments.timeout, 60.0)
        with (contextlib.nullcontext(connection) if connection is not None else
              open_client(resolve_pxadb_port(arguments.port, control_timeout),
                          control_timeout, arguments.logcat)) as client:
            compatibility_admission(package_compatibility(client, local_package),
                                    strict=getattr(arguments, "strict_compatibility", False))
            volume = arguments.volume
            if not volume and local_package.is_file():
                volume = existing_package_volume(client, local_package, identity)
                if volume == "0":
                    volume = None
                elif volume:
                    print("updating on the existing installation volume", file=sys.stderr, flush=True)
                else:
                    volume = choose_fresh_install_volume(client, local_package)
                    if volume:
                        print(f"installing directly on volume {volume}", file=sys.stderr, flush=True)
            if volume:
                approve_replacement(client, identity)
                received = False
                try:
                    print(f"receiving and unpacking: {identity}", file=sys.stderr, flush=True)
                    epoch, remote, _ = stage_package_on_volume(
                        client, local_package, volume, arguments.via,
                        compatibility_checked=True, progress=progress)
                    received = True
                    print(f"verifying and installing: {identity}", file=sys.stderr, flush=True)
                    client.request(f"PACKAGE install-volume {epoch} {client_encode_path(remote)}",
                                   timeout=deploy_timeout)
                finally:
                    # Release the candidate and its volume lease on every exit,
                    # including cancellation before the installation commit.
                    if received:
                        try:
                            client.request("FSABORT", timeout=40)
                        except Exception:
                            pass
                if not quiet:
                    print(f"installed: {identity}")
                return 0
            staged = False
            try:
                approve_replacement(client, identity)
                print(f"staging: {identity}", file=sys.stderr, flush=True)
                stage_package_files(NormalFsClient(client), local_package, identity,
                                    arguments.timeout, publish=False, compatibility_checked=True)
                staged = True
                print(f"verifying and installing: {identity}", file=sys.stderr, flush=True)
                client.request(f"PACKAGE deploy {identity}", timeout=deploy_timeout)
            finally:
                if staged:
                    clear_staged_source(client, identity)
        if not quiet:
            print(f"installed: {identity}")
        return 0

    if arguments.identity:
        raise PxaDbError("--identity is only valid when installing a local package")
    if getattr(arguments,'strict_compatibility',False):
        raise PxaDbError('Strict compatibility requires the local package manifest; supply a .pxa file or signed package directory. No device changes were made.')
    with (contextlib.nullcontext(connection) if connection is not None else
          open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                      arguments.timeout, arguments.logcat)) as client:
        deploy(client, arguments.package)
    if not quiet:
        print(f"install: {arguments.package}")
    return 0


def command_package_run(arguments: argparse.Namespace) -> int:
    port = resolve_pxadb_port(arguments.port, arguments.timeout)
    simulator_script = pathlib.Path(__file__).resolve().parents[1] / "simulator.sh"
    live_simulator = port.startswith("unix:") and pathlib.Path(port.removeprefix("unix:")).exists()
    if not port.startswith("unix:") or live_simulator or not simulator_script.is_file():
        try:
            with open_client(port, arguments.timeout, arguments.logcat) as client:
                client.request(f"PACKAGE run {arguments.identity}")
            print(f"run: {arguments.identity}")
            return 0
        except PxaDbError as error:
            if not port.startswith("unix:") or str(error) != "unsupported_simulator_command":
                raise
    socket_path = pathlib.Path(port.removeprefix("unix:"))
    selector = socket_path.stem
    if simulator_socket(selector) != port:
        raise PxaDbError("package run requires a simulator socket selected with --simulator")
    profile, separator, instance = selector.partition("@")
    if not simulator_script.is_file():
        raise PxaDbError(f"simulator launcher is unavailable: {simulator_script}")
    command = [str(simulator_script), "product", "run", "--profile", profile]
    if separator:
        command.extend(["--instance", instance])
    command.extend(["--installed", arguments.identity])
    return subprocess.run(command, check=False).returncode


def command_package_stop(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        client.request(f"PACKAGE stop {arguments.identity}")
    print(f"stop: {arguments.identity}")
    return 0


def wait_for_device(port: str | None, timeout: float, wait_seconds: float,
                    serial_number: str = "") -> str:
    """Return INFO once the device answers and its PXA Host finished starting.

    With serial_number, only that device counts and it may come back under a
    different serial port name.
    """
    if port and port.startswith("lan:") and "|" not in port:
        raise PxaDbError("waiting over Wi-Fi needs the pairing code from --token FILE")
    connection_errors: tuple[type[BaseException], ...] = (PxaDbError, OSError)
    if serial is not None:
        connection_errors += (serial.SerialException,)
    named_port = bool(port) and port.startswith(("unix:", "tcp:", "lan:"))
    deadline = time.monotonic() + wait_seconds
    reason = "no PXADB device answered"
    while True:
        try:
            endpoint = resolve_pxadb_port(port, min(timeout, 0.6))
            with open_client(endpoint, timeout) as client:
                found = info_properties(client.device_info).get("serial", "")
                if serial_number and found != serial_number:
                    raise PxaDbError(f"{endpoint} is device {found or 'unknown'}")
                while True:
                    payload = client.request("INFO")[-1].payload
                    state = info_properties(payload).get("pxa", "ready")
                    if state == "unavailable":
                        raise PxaDbHostUnavailableError(
                            "the device answered, but its PXA Host could not start")
                    if state != "starting":
                        return payload
                    reason = "the PXA Host is still starting"
                    if time.monotonic() >= deadline:
                        break
                    time.sleep(0.25)
        except (PxaDbHostUnavailableError, PxaDbAmbiguousError):
            raise
        except connection_errors as error:
            reason = str(error)
            if port and serial_number and not named_port:
                # USB re-enumeration can assign a new name, such as ttyACM1.
                match = next((device.port for device in discover_devices(0.6)
                              if info_properties(device.info).get("serial") == serial_number),
                             None)
                if match is not None and match != port:
                    port = match
                    continue
        if time.monotonic() >= deadline:
            raise PxaDbError(f"device was not ready within {wait_seconds:g} s: {reason}")
        time.sleep(0.25)


def command_wait_for_device(arguments: argparse.Namespace) -> int:
    print(wait_for_device(arguments.port, arguments.timeout, arguments.wait_seconds))
    return 0


def command_reboot(arguments: argparse.Namespace) -> int:
    port = resolve_pxadb_port(arguments.port, arguments.timeout)
    wait_seconds = arguments.wait
    if wait_seconds is not None and port.startswith("lan:") and "|" not in port:
        raise PxaDbError("waiting over Wi-Fi needs the pairing code from --token FILE")
    with open_client(port, arguments.timeout, arguments.logcat) as client:
        serial_number = info_properties(client.device_info).get("serial", "")
        client.request("REBOOT")
    if wait_seconds is not None:
        # The device restarts shortly after its reply. Do not mistake the old
        # firmware instance for the restarted one.
        time.sleep(1.0)
        print(wait_for_device(port, arguments.timeout, wait_seconds, serial_number))
    return 0


def command_poweroff(arguments: argparse.Namespace) -> int:
    try:
        with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                         arguments.timeout, arguments.logcat) as client:
            client.request("POWEROFF")
    except PxaDbError as error:
        if str(error) == "poweroff_not_supported":
            raise PxaDbError(
                "this board does not support software power-off; use pxadb reboot "
                "or turn the device off with its hardware control"
            ) from error
        raise
    return 0


def print_input_ack(frames: list[Frame]) -> None:
    terminal = next((frame for frame in reversed(frames) if frame.kind == "OK"), None)
    if terminal is not None and terminal.payload:
        print(terminal.payload)


def command_input_capabilities(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        print_input_ack(client.request("INPUT CAPABILITIES"))
    return 0


def command_input_pointer(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        frames = client.request(
            f"INPUT POINTER {arguments.action.upper()} {arguments.x} "
            f"{arguments.y} {arguments.pointer_id}"
        )
        print_input_ack(frames)
    return 0


def command_input_tap(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        print_input_ack(client.request(f"INPUT TAP {arguments.x} {arguments.y}"))
    return 0


def command_input_swipe(arguments: argparse.Namespace) -> int:
    request_timeout = max(arguments.timeout, arguments.duration_ms / 1000.0 + 2.0)
    with open_client(resolve_pxadb_port(arguments.port, request_timeout),
                     request_timeout, arguments.logcat) as client:
        frames = client.request(
            f"INPUT SWIPE {arguments.x1} {arguments.y1} {arguments.x2} "
            f"{arguments.y2} {arguments.duration_ms} {arguments.steps}",
            timeout=request_timeout,
        )
        print_input_ack(frames)
    return 0


def command_input_key(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        print_input_ack(client.request(f"INPUT KEY {arguments.key.upper()}"))
    return 0


def command_input_controller(arguments: argparse.Namespace) -> int:
    if not 0 <= arguments.buttons <= 0xfff or not 0 <= arguments.hold_ms <= 60000:
        raise PxaDbError("controller buttons must be 0..4095 and hold-ms 0..60000")
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        try:
            end = time.monotonic() + arguments.hold_ms / 1000
            while True:
                frames = client.request(f"INPUT CONTROLLER 0 1 {arguments.buttons}")
                if any("status=rejected" in frame.payload for frame in frames):
                    raise PxaDbError("controller injection rejected by board")
                remaining = end - time.monotonic()
                if remaining <= 0:
                    print_input_ack(frames)
                    break
                time.sleep(min(remaining, 0.2))
        finally:
            client.request("INPUT CANCEL")
    return 0


def command_input_control(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        print_input_ack(client.request(f"INPUT {arguments.input_action.upper()}"))
    return 0


def command_sync(arguments: argparse.Namespace) -> int:
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        print_input_ack(client.request("INPUT SYNC"))
    return 0


@dataclass(frozen=True)
class Screenshot:
    data: bytes
    metadata: dict[str, str]


def screenshot_capture(frames: list[Frame]) -> Screenshot:
    metadata: dict[str, str] = {}
    output = bytearray()
    for frame in frames:
        if frame.kind == "META":
            metadata = info_properties(frame.payload)
            continue
        if frame.kind != "DATA":
            continue
        encoded = frame.payload
        offset_text, separator, chunk = frame.payload.partition("\t")
        if separator:
            try:
                offset = int(offset_text)
            except ValueError as error:
                raise PxaDbError("invalid screenshot chunk offset") from error
            if offset != len(output):
                raise PxaDbError(
                    f"screenshot chunk offset mismatch: expected {len(output)}, got {offset}"
                )
            encoded = chunk
        try:
            output.extend(base64.b64decode(encoded.encode("ascii"), validate=True))
        except ValueError as error:
            raise PxaDbError(f"invalid screenshot data from device: {error}") from error
    if not output:
        raise PxaDbError("device returned an empty screenshot")
    expected_size = metadata.get("bytes")
    if expected_size is not None:
        try:
            parsed_size = int(expected_size)
        except ValueError as error:
            raise PxaDbError("invalid screenshot size metadata") from error
        if parsed_size != len(output):
            raise PxaDbError(
                f"screenshot size mismatch: expected {expected_size}, got {len(output)}"
            )
    expected_hash = metadata.get("sha256")
    actual = hashlib.sha256(output).hexdigest()
    if expected_hash is not None and expected_hash.lower() != actual:
        raise PxaDbError("screenshot SHA-256 mismatch")
    return Screenshot(bytes(output), metadata)


def screenshot_bytes(frames: list[Frame]) -> bytes:
    return screenshot_capture(frames).data


# Integrity failures mean the link dropped or corrupted a DATA line. The
# screenshot burst has no per-offset retransmission, so the host re-requests
# the whole frame instead of surfacing a transient loss to the user.
RETRYABLE_SCREENSHOT_ERRORS = (
    "chunk offset mismatch", "invalid screenshot chunk offset",
    "invalid screenshot data", "screenshot size mismatch",
    "screenshot SHA-256 mismatch", "empty screenshot",
    "invalid PXADB response frame",
)


def screenshot_retryable(error: BaseException) -> bool:
    message = str(error)
    return any(fragment in message for fragment in RETRYABLE_SCREENSHOT_ERRORS)


def png_chunk(kind: bytes, data: bytes) -> bytes:
    return (struct.pack(">I", len(data)) + kind + data +
            struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF))


RGB565_RED = bytes((v & 0xF8) | (v >> 5) for v in range(256))
RGB565_BLUE = bytes(((v & 0x1F) << 3) | ((v & 0x1F) >> 2) for v in range(256))
RGB565_GREEN_HIGH = bytes(((v & 7) << 5) | ((v & 7) >> 1) for v in range(256))
RGB565_GREEN_LOW = bytes((v >> 5) << 2 for v in range(256))


def rgb565le_to_png(data: bytes, width: int, height: int, stride: int) -> bytes:
    if width <= 0 or height <= 0 or stride < width * 2 or len(data) < stride * height:
        raise PxaDbError("invalid RGB565 screenshot dimensions")
    # Convert whole rows with byte tables. Red depends on the high byte only and
    # blue on the low byte only; the two green halves occupy separate bits.
    scanlines = bytearray(height * (1 + width * 3))
    for y in range(height):
        row = data[y * stride:y * stride + width * 2]
        low, high = row[0::2], row[1::2]
        green = (int.from_bytes(high.translate(RGB565_GREEN_HIGH), "little") |
                 int.from_bytes(low.translate(RGB565_GREEN_LOW), "little"))
        start = y * (1 + width * 3) + 1
        end = start + width * 3
        scanlines[start:end:3] = high.translate(RGB565_RED)
        scanlines[start + 1:end:3] = green.to_bytes(width, "little")
        scanlines[start + 2:end:3] = low.translate(RGB565_BLUE)
    signature = b"\x89PNG\r\n\x1a\n"
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (signature + png_chunk(b"IHDR", header) +
            png_chunk(b"IDAT", zlib.compress(bytes(scanlines), 6)) +
            png_chunk(b"IEND", b""))


def gray4_rle_to_gray8(capture: Screenshot) -> bytes:
    """Decode bounded (run, packed gray4 byte) pairs; even x is the low nibble."""
    try:
        width = int(capture.metadata["width"])
        height = int(capture.metadata["height"])
        stride = int(capture.metadata["stride"])
    except (KeyError, ValueError) as error:
        raise PxaDbError("incomplete gray4 screenshot metadata") from error
    expected = stride * height
    if (width <= 0 or height <= 0 or stride < (width + 1) // 2 or
            expected > 32 * 1024 * 1024 or len(capture.data) % 2):
        raise PxaDbError("invalid gray4 screenshot dimensions or runs")
    packed = bytearray()
    for offset in range(0, len(capture.data), 2):
        count, value = capture.data[offset:offset + 2]
        if not count or len(packed) + count > expected:
            raise PxaDbError("invalid gray4 screenshot run length")
        packed.extend(bytes((value,)) * count)
    if len(packed) != expected:
        raise PxaDbError("incomplete gray4 screenshot pixels")
    table = [bytes(((value & 15) * 17, (value >> 4) * 17)) for value in range(256)]
    return b"".join(b"".join(table[value] for value in
                             packed[y * stride:y * stride + (width + 1) // 2])[:width]
                    for y in range(height))


def write_screenshot(capture: Screenshot, destination: pathlib.Path,
                     raw: bool = False) -> None:
    pixel_format = capture.metadata.get("format", "jpeg")
    if pixel_format == "gray4-rle" and not raw:
        pixels = gray4_rle_to_gray8(capture)
        width, height = int(capture.metadata["width"]), int(capture.metadata["height"])
        rows = b"".join(b"\0" + pixels[y * width:(y + 1) * width] for y in range(height))
        header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
        destination.write_bytes(b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", header) +
                                png_chunk(b"IDAT", zlib.compress(rows, 6)) + png_chunk(b"IEND", b""))
        return
    if pixel_format == "rgb565le" and not raw:
        try:
            width = int(capture.metadata["width"])
            height = int(capture.metadata["height"])
            stride = int(capture.metadata.get("stride", width * 2))
        except (KeyError, ValueError) as error:
            raise PxaDbError("incomplete RGB565 screenshot metadata") from error
        destination.write_bytes(rgb565le_to_png(capture.data, width, height, stride))
    else:
        destination.write_bytes(capture.data)


def device_capabilities(device_info: str) -> set[str]:
    """Parse the comma-separated capability list from a HELLO payload."""
    capabilities = info_properties(device_info).get("capabilities", "")
    return {name for name in capabilities.split(",") if name}


def command_screenshot(arguments: argparse.Namespace) -> int:
    request = "SCREENSHOT"
    if arguments.jpeg:
        request += " JPEG"
    elif getattr(arguments, "gray4", False):
        request += " GRAY4"
    if arguments.after_present:
        request += " AFTER_PRESENT"
    output = arguments.output
    if output is None:
        output = "screenshot.jpg" if arguments.jpeg else "screenshot.png"
    destination = pathlib.Path(output)
    if not destination.parent.is_dir():
        raise PxaDbError(f"output directory does not exist: {destination.parent}")
    attempts = 3
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        for attempt in range(1, attempts + 1):
            try:
                frames = client.request(request,
                                        timeout=max(arguments.timeout, 600.0))
                capture = screenshot_capture(frames)
                break
            except PxaDbError as error:
                if attempt == attempts or not screenshot_retryable(error):
                    raise
                print(f"screenshot incomplete ({error}); retrying "
                      f"({attempt}/{attempts})", file=sys.stderr, flush=True)
                # Respect the device's minimum capture interval.
                time.sleep(0.3)
    write_screenshot(capture, destination, arguments.raw)
    details = ";".join(
        f"{key}={value}" for key, value in capture.metadata.items()
        if key in {"width", "height", "frame_id", "device_us", "source"}
    )
    print(f"saved screenshot: {destination}" + (f" ({details})" if details else ""))
    return 0


def run_device_scenario(client: PxaDbClient, script: pathlib.Path) -> None:
    for line_number, source_line in enumerate(script.read_text().splitlines(), 1):
        try:
            arguments = shlex.split(source_line, comments=True)
        except ValueError as error:
            raise PxaDbError(f"{script}:{line_number}: {error}") from error
        if not arguments:
            continue
        command = arguments[0].lower()
        try:
            if command == "wait" and len(arguments) == 2:
                time.sleep(int(arguments[1]) / 1000.0)
            elif command == "tap" and len(arguments) == 3:
                client.request(f"INPUT TAP {arguments[1]} {arguments[2]}")
            elif command == "swipe" and len(arguments) == 6:
                duration = int(arguments[5])
                client.request(
                    "INPUT SWIPE " + " ".join(arguments[1:]) + " 12",
                    timeout=max(client.timeout, duration / 1000.0 + 2.0),
                )
            elif command == "pointer" and len(arguments) == 4:
                client.request(
                    f"INPUT POINTER {arguments[1].upper()} "
                    f"{arguments[2]} {arguments[3]} 0"
                )
            elif command == "key" and len(arguments) == 2:
                client.request(f"INPUT KEY {arguments[1].upper()}")
            elif command == "sync" and len(arguments) == 1:
                client.request("INPUT SYNC")
            elif command == "screenshot" and len(arguments) == 2:
                capture = screenshot_capture(
                    client.request(
                        "SCREENSHOT",
                        timeout=max(client.timeout, 600.0),
                    )
                )
                destination = pathlib.Path(arguments[1])
                write_screenshot(capture, destination,
                                 destination.suffix.lower() == ".rgb565")
            else:
                raise ValueError("unsupported command or argument count")
        except (PxaDbError, OSError, ValueError) as error:
            try:
                client.request("INPUT CANCEL", timeout=1.0)
            except (PxaDbError, OSError):
                pass
            raise PxaDbError(f"{script}:{line_number}: {error}") from error


def end_control_session(client: PxaDbClient) -> None:
    for command in ("INPUT CANCEL", "BYE"):
        try:
            client.request(command, timeout=1.0)
        except (PxaDbError, OSError):
            pass


def command_run(arguments: argparse.Namespace) -> int:
    script = pathlib.Path(arguments.script).resolve()
    if not script.is_file():
        raise PxaDbError(f"scenario does not exist: {script}")
    with open_client(resolve_pxadb_port(arguments.port, arguments.timeout),
                     arguments.timeout, arguments.logcat) as client:
        try:
            run_device_scenario(client, script)
        finally:
            end_control_session(client)
    return 0


def positive_seconds(value: str) -> float:
    seconds = float(value)
    if not 0 < seconds <= 86400:
        raise argparse.ArgumentTypeError("use a positive number of seconds")
    return seconds


def add_connection_arguments(parser: argparse.ArgumentParser,
                             allow_logcat: bool = True) -> None:
    try:
        default_baud = int(os.environ.get("PXADB_BAUD", "115200"))
    except ValueError:
        default_baud = 115200
    parser.add_argument(
        "--port",
        default=os.environ.get("PXADB_PORT"),
        help="USB Serial/JTAG port; auto-detects one PXADB device when omitted",
    )
    parser.add_argument(
        "--baud", type=int, default=default_baud,
        help="serial baud rate for UART transports (default 115200, "
             "override with PXADB_BAUD); ignored by USB Serial/JTAG",
    )
    parser.add_argument(
        "--simulator", dest="port", type=simulator_socket, metavar="PROFILE[@INSTANCE]",
        help="connect to the local simulator PXADB service for PROFILE or PROFILE@INSTANCE",
    )
    parser.add_argument("--connect", metavar="HOST:PORT",
                        help="connect to an authenticated PXADB2 TCP service")
    parser.add_argument("--connect-lan", metavar="HOST:PORT",
                        help="connect to Wi-Fi PXADB and prompt for its pairing code unless --token is provided")
    parser.add_argument("--token", metavar="FILE",
                        help="read the TCP authentication token or Wi-Fi pairing code from FILE")
    parser.add_argument("--serial-profile", choices=("default", "mz79"),
                        help="explicit product control-line policy; mz79 keeps DTR set and RTS clear")
    parser.add_argument("--timeout", type=float, default=2.0, help="request timeout in seconds")
    if allow_logcat:
        parser.add_argument(
            "--logcat", action="store_true",
            help="stream structured device logs while the operation runs",
        )
    else:
        parser.set_defaults(logcat=False)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="pxadb", description="PXADB development client")
    subcommands = parser.add_subparsers(dest="command", required=True)

    devices = subcommands.add_parser("devices", help="list PXADB devices")
    devices.add_argument("--timeout", type=float, default=0.6, help="probe timeout in seconds")
    devices.set_defaults(handler=command_devices)

    info = subcommands.add_parser("info", help="print device information")
    add_connection_arguments(info)
    info.set_defaults(handler=command_info)
    runtime = subcommands.add_parser('runtime-info', help='read actual Host ABI/service/engine capabilities; legacy omissions stay unknown')
    add_connection_arguments(runtime)
    runtime.set_defaults(handler=command_runtime_info)
    interaction = subcommands.add_parser('interaction-info', help='read product-declared physical controls and system reservations')
    add_connection_arguments(interaction)
    interaction.set_defaults(handler=command_interaction_info)
    compatibility = subcommands.add_parser('compatibility', help='compare a local signed package with the device without uploading')
    add_connection_arguments(compatibility)
    compatibility.add_argument('package')
    compatibility.add_argument('--report-only',action='store_true',help='return JSON for incompatible results with exit 0')
    compatibility.add_argument('--strict-compatibility',action='store_true',help='also fail for unreported requirements')
    compatibility.set_defaults(handler=command_compatibility)

    volumes = subcommands.add_parser("volumes", help="list device installation volumes and mount epochs")
    add_connection_arguments(volumes)
    volumes.set_defaults(handler=command_volumes)

    perf = subcommands.add_parser("perf", help="read presentation FPS without scanning storage")
    add_connection_arguments(perf)
    perf.add_argument("--counters", choices=("start", "read", "stop"),
                      help="S31 local test control only. Sample every 2 s, finish with stop")
    perf.set_defaults(handler=command_perf)

    memory = subcommands.add_parser("memory", help="read ESP heap and PXA resource memory statistics")
    add_connection_arguments(memory, allow_logcat=False)
    memory.set_defaults(handler=command_memory)

    ui = subcommands.add_parser('ui', help='inspect the real Guest UI and assert visible state')
    ui_commands = ui.add_subparsers(dest='ui_action', required=True)
    for action in ('inspect', 'expect', 'wait-for', 'tap'):
        cmd = ui_commands.add_parser(action)
        add_connection_arguments(cmd, allow_logcat=False)
        cmd.set_defaults(handler=command_ui)
        if action == 'inspect':
            cmd.add_argument('--output', type=pathlib.Path)
            continue
        cmd.add_argument('--node', dest='node_id', type=int)
        cmd.add_argument('--surface', type=int)
        cmd.add_argument('--type', dest='node_type')
        cmd.add_argument('--text', help='exact UTF-8 label, no substring or OCR matching')
        if action != 'tap':
            def boolean(value):
                if value not in ('true', 'false'):
                    raise argparse.ArgumentTypeError('use true or false')
                return value == 'true'
            cmd.add_argument('--visible', type=boolean, metavar='{true,false}')
            cmd.add_argument('--enabled', type=boolean, metavar='{true,false}')
            cmd.add_argument('--value', type=int)
            cmd.add_argument('--count', type=int)
            cmd.add_argument('--within', type=int, nargs=4, metavar=('X', 'Y', 'W', 'H'))
        if action == 'wait-for':
            cmd.add_argument('--timeout-ms', type=int, default=5000)

    doctor = subcommands.add_parser("doctor", help="diagnose a PXADB connection")
    add_connection_arguments(doctor, allow_logcat=False)
    doctor.set_defaults(handler=command_doctor)

    logcat = subcommands.add_parser("logcat", help="stream structured ESP logs")
    add_connection_arguments(logcat, allow_logcat=False)
    logcat.add_argument("--dump", action="store_true", help="drain currently buffered logs and exit")
    logcat.set_defaults(handler=command_logcat)

    reboot = subcommands.add_parser("reboot", help="restart normal firmware")
    add_connection_arguments(reboot)
    reboot.add_argument("--wait", type=positive_seconds, nargs="?", const=60.0, metavar="SECONDS",
                        help="wait until the device is ready again (default 60 seconds)")
    reboot.set_defaults(handler=command_reboot)

    wait = subcommands.add_parser(
        "wait-for-device", help="wait until a device answers and its PXA Host is ready")
    add_connection_arguments(wait, allow_logcat=False)
    wait.add_argument("--wait-seconds", type=positive_seconds, default=60.0,
                      help="give up after this many seconds (default 60)")
    wait.set_defaults(handler=command_wait_for_device)

    poweroff = subcommands.add_parser(
        "poweroff", help="request a board-supported software power-off"
    )
    add_connection_arguments(poweroff)
    poweroff.set_defaults(handler=command_poweroff)

    sync = subcommands.add_parser(
        "sync", help="wait until all earlier injected input entered the router"
    )
    add_connection_arguments(sync)
    sync.set_defaults(handler=command_sync)

    run = subcommands.add_parser("run", help="run one .pxauto scenario on a device")
    add_connection_arguments(run)
    run.add_argument("script")
    run.set_defaults(handler=command_run)

    screenshot = subcommands.add_parser(
        "screenshot", help="capture the final visible display frame"
    )
    add_connection_arguments(screenshot)
    screenshot.add_argument(
        "output", nargs="?",
        help="output path (default screenshot.png, or .jpg with --jpeg)",
    )
    screenshot_format = screenshot.add_mutually_exclusive_group()
    screenshot_format.add_argument(
        "--jpeg", action="store_true",
        help="request a device-encoded JPEG instead of RGB565",
    )
    screenshot_format.add_argument(
        "--gray4", action="store_true",
        help="request lossless gray4 RLE on supported e-paper boards",
    )
    screenshot.add_argument(
        "--after-present", action="store_true",
        help="wait for a frame completed after the request",
    )
    screenshot.add_argument(
        "--raw", action="store_true",
        help="write wire-format pixel bytes instead of PNG",
    )
    screenshot.set_defaults(handler=command_screenshot)

    input_command = subcommands.add_parser(
        "input", help="inject logical input through the system router"
    )
    input_commands = input_command.add_subparsers(dest="input_action", required=True)
    input_capabilities = input_commands.add_parser(
        "capabilities", help="show supported coordinates, pointers and keys"
    )
    add_connection_arguments(input_capabilities)
    input_capabilities.set_defaults(handler=command_input_capabilities)
    input_pointer = input_commands.add_parser(
        "pointer", aliases=["touch"], help="inject one pointer edge/sample"
    )
    add_connection_arguments(input_pointer)
    input_pointer.add_argument("action", choices=("down", "move", "up", "cancel"))
    input_pointer.add_argument("x", type=int)
    input_pointer.add_argument("y", type=int)
    input_pointer.add_argument("--id", dest="pointer_id", type=int, default=0)
    input_pointer.set_defaults(handler=command_input_pointer)
    input_tap = input_commands.add_parser("tap", help="perform a device-timed tap")
    add_connection_arguments(input_tap)
    input_tap.add_argument("x", type=int)
    input_tap.add_argument("y", type=int)
    input_tap.set_defaults(handler=command_input_tap)
    input_swipe = input_commands.add_parser(
        "swipe", help="perform a device-timed swipe"
    )
    add_connection_arguments(input_swipe)
    input_swipe.add_argument("x1", type=int)
    input_swipe.add_argument("y1", type=int)
    input_swipe.add_argument("x2", type=int)
    input_swipe.add_argument("y2", type=int)
    input_swipe.add_argument("--duration-ms", type=int, default=300)
    input_swipe.add_argument("--steps", type=int, default=12)
    input_swipe.set_defaults(handler=command_input_swipe)
    input_key = input_commands.add_parser("key", help="inject a system key")
    add_connection_arguments(input_key)
    input_key.add_argument(
        "key", choices=("back", "home", "volume-up", "volume-down")
    )
    input_key.set_defaults(handler=command_input_key)
    input_controller = input_commands.add_parser(
        "controller", help="hold controller-0 buttons, then release (GameKit)")
    add_connection_arguments(input_controller)
    input_controller.add_argument("buttons", type=lambda value: int(value, 0))
    input_controller.add_argument("--hold-ms", type=int, default=200)
    input_controller.set_defaults(handler=command_input_controller)
    for action in ("cancel", "sync"):
        input_control = input_commands.add_parser(action)
        add_connection_arguments(input_control)
        input_control.set_defaults(handler=command_input_control)

    package = subcommands.add_parser("package", help="manage signed PXA packages")
    package_commands = package.add_subparsers(dest="package_command", required=True)
    package_list = package_commands.add_parser("list", help="list package state")
    add_connection_arguments(package_list)
    package_list.set_defaults(handler=command_package_list)
    install = package_commands.add_parser(
        "install", help="install a staged package ID or a local .pxa Package"
    )
    add_connection_arguments(install)
    install.add_argument(
        "package", help="package ID, .pxa file, or signed Package directory"
    )
    install.add_argument(
        "--identity", help="expected PXA app ID; must match the package manifest"
    )
    install.add_argument(
        "--yes", action="store_true",
        help="confirm replacement or downgrade without an interactive prompt"
    )
    install.add_argument("--volume", help="receive directly on sd, internal, or a mount epoch (PXA 0.2)")
    install.add_argument('--strict-compatibility',action='store_true',help='block unknown requirements as well as known incompatibility before upload')
    install.add_argument("--via", choices=("auto", "serial", "usb", "wifi"), default="auto",
                         help="data transport with --volume; auto prefers native USB, otherwise Wi-Fi then cable")
    install.set_defaults(handler=command_package_install)
    package_run = package_commands.add_parser(
        "run", help="launch an installed package on a device or product simulator"
    )
    add_connection_arguments(package_run)
    package_run.add_argument("identity", help="installed PXA app ID")
    package_run.set_defaults(handler=command_package_run)
    package_stop = package_commands.add_parser(
        "stop", help="stop a running package on a device"
    )
    add_connection_arguments(package_stop)
    package_stop.add_argument("identity", help="installed PXA app ID")
    package_stop.set_defaults(handler=command_package_stop)
    for action in ("uninstall", "enable", "disable", "clear-data"):
        action_parser = package_commands.add_parser(action, help=f"{action} a PXA package")
        add_connection_arguments(action_parser)
        action_parser.add_argument("identity")
        action_parser.set_defaults(handler=command_package_action, package_action=action)
    stage = package_commands.add_parser("stage", help="stage a signed package through PXADB")
    add_connection_arguments(stage)
    stage.add_argument("directory", help=".pxa file or signed Package directory")
    stage.add_argument("--identity", help="expected PXA app ID; defaults to the package manifest")
    stage.set_defaults(handler=command_package_stage)

    filesystem = subcommands.add_parser("fs", help="manage files through PXADB")
    fs_commands = filesystem.add_subparsers(dest="fs_action", required=True)
    fs_ls = fs_commands.add_parser("ls")
    add_connection_arguments(fs_ls)
    fs_ls.add_argument("path", nargs="?", default=".")
    fs_ls.set_defaults(handler=command_fs)
    fs_push = fs_commands.add_parser("push")
    add_connection_arguments(fs_push)
    fs_push.add_argument("local")
    fs_push.add_argument("remote")
    fs_push.add_argument("-r", "--recursive", action="store_true",
                         help="copy the contents of a local directory into REMOTE")
    fs_push.set_defaults(handler=command_fs)
    fs_pull = fs_commands.add_parser("pull")
    add_connection_arguments(fs_pull)
    fs_pull.add_argument("remote")
    fs_pull.add_argument("local", help="local file, or an existing directory to keep the device's file name")
    fs_pull.add_argument("-r", "--recursive", action="store_true",
                         help="copy the contents of a device directory into LOCAL")
    fs_pull.set_defaults(handler=command_fs)
    fs_rm = fs_commands.add_parser("rm")
    add_connection_arguments(fs_rm)
    fs_rm.add_argument("remote")
    fs_rm.set_defaults(handler=command_fs)
    fs_rmtree = fs_commands.add_parser(
        "rmtree", help="remove a file or directory tree")
    add_connection_arguments(fs_rmtree)
    fs_rmtree.add_argument("remote")
    fs_rmtree.set_defaults(handler=command_fs)
    fs_unlock = fs_commands.add_parser(
        "unlock", help="allow writes under the read-only system tree")
    add_connection_arguments(fs_unlock)
    fs_unlock.add_argument(
        "--minutes", type=int, default=10,
        help="unlock duration in minutes (default 10, maximum 1440)")
    fs_unlock.set_defaults(handler=command_fs)
    fs_lock = fs_commands.add_parser("lock", help="drop a system unlock")
    add_connection_arguments(fs_lock)
    fs_lock.set_defaults(handler=command_fs)
    fs_mkdir = fs_commands.add_parser("mkdir")
    add_connection_arguments(fs_mkdir)
    fs_mkdir.add_argument("remote")
    fs_mkdir.set_defaults(handler=command_fs)
    fs_move = fs_commands.add_parser(
        "move", help="move a regular file within one external volume, without replacing a destination")
    add_connection_arguments(fs_move)
    fs_move.add_argument("source")
    fs_move.add_argument("destination")
    fs_move.set_defaults(handler=command_fs)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    arguments = parser.parse_args(argv)
    baud = getattr(arguments, "baud", None)
    if baud is not None:
        if baud <= 0:
            parser.error("--baud must be a positive integer")
        # PxaDbClient reads PXADB_BAUD; keep a single source of truth.
        os.environ["PXADB_BAUD"] = str(baud)
    if getattr(arguments, "serial_profile", None):
        os.environ["PXADB_SERIAL_PROFILE"] = arguments.serial_profile
    connect = getattr(arguments, "connect", None)
    connect_lan = getattr(arguments, "connect_lan", None)
    token_file = getattr(arguments, "token", None)
    if connect_lan:
        if connect:
            parser.error("--connect-lan cannot be used with --connect")
        arguments.port = f"lan:{connect_lan}|{token_file}" if token_file else f"lan:{connect_lan}"
    elif connect:
        if not token_file:
            parser.error("--connect requires --token FILE")
        try:
            token = pathlib.Path(token_file).read_text(encoding="ascii").strip()
        except OSError as error:
            parser.error(f"unable to read PXADB2 token: {error}")
        if not token or any(character.isspace() for character in token):
            parser.error("PXADB2 token is invalid")
        arguments.port = f"tcp:{connect}|{token}"
    elif token_file:
        parser.error("--token is only valid with --connect or --connect-lan")
    try:
        return arguments.handler(arguments)
    except (PxaDbError, OSError, serial.SerialException if serial is not None else RuntimeError) as error:
        print(f"pxadb: error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
