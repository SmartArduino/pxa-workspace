import base64
import contextlib
import hashlib
import io
import json
import os
import pathlib
import secrets
import socket
import ssl
import struct
import sys
import tempfile
import threading
import unittest
from types import SimpleNamespace
from unittest import mock
import zlib

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import pxadb


@unittest.skipUnless(getattr(ssl, "HAS_PSK", False), "OpenSSL PSK callbacks unavailable")
class WiFiPxaDbTest(unittest.TestCase):
    def test_short_code_preserves_leading_zeroes_and_can_be_entered_at_the_prompt(self):
        with mock.patch.object(sys.stdin, "isatty", return_value=True), \
             mock.patch("getpass.getpass", return_value="000123") as prompt, \
             mock.patch.object(pxadb.socket, "create_connection"), \
             mock.patch.object(pxadb, "lan_pairing_key", side_effect=OSError) as pair:
            with self.assertRaisesRegex(pxadb.PxaDbError, "Unable to pair"):
                pxadb.LanSocketPort("127.0.0.1:47012", 3)
        prompt.assert_called_once()
        self.assertEqual(pair.call_args.args[1], "000123")

    def test_only_the_pairing_code_opens_the_encrypted_command_session(self):
        key = secrets.token_bytes(16)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers("PSK-AES128-GCM-SHA256")
        context.set_psk_server_callback(lambda identity: key if identity == "pxadb" else b"")
        commands = []
        rejected = []

        def serve(listener):
            for _ in range(2):
                raw, _ = listener.accept()
                with raw:
                    raw.settimeout(3)
                    try:
                        with context.wrap_socket(raw, server_side=True) as tls, tls.makefile("rb") as lines:
                            for line in lines:
                                if not line.startswith(b"PXADB1 "):
                                    continue
                                protocol, sequence, command = line.strip().split(b" ", 2)
                                commands.append(command)
                                payload = b"transport=lan" if command == b"HELLO" else b"bye"
                                tls.sendall(b"\n" + b" ".join(
                                    (protocol, sequence, b"OK", base64.b64encode(payload))) + b"\n")
                                if command == b"BYE":
                                    break
                    except ssl.SSLError:
                        rejected.append(True)

        with tempfile.TemporaryDirectory() as directory, socket.socket() as listener:
            pair_file = pathlib.Path(directory) / "pair"
            listener.settimeout(4)
            listener.bind(("127.0.0.1", 0))
            listener.listen(2)
            target = f"lan:127.0.0.1:{listener.getsockname()[1]}|{pair_file}"
            worker = threading.Thread(target=serve, args=(listener,), daemon=True)
            worker.start()
            try:
                pair_file.write_text(secrets.token_hex(16))
                with self.assertRaisesRegex(pxadb.PxaDbError, "Unable to pair"):
                    pxadb.open_client(target, 3)
                pair_file.write_text(key.hex())
                with pxadb.open_client(target, 3) as client:
                    self.assertEqual(client.device_info, "transport=lan")
            finally:
                worker.join(5)
            self.assertFalse(worker.is_alive())
        self.assertEqual(rejected, [True])
        self.assertEqual(commands, [b"HELLO", b"BYE"])


class BulkUploadTest(unittest.TestCase):
    def run_recovery(self, failures, *, negotiation_error=None, max_chunk=192,
                     offset_support=True, stream=False, size=20000,
                     reset_on_abort=False, fast_cap=3840, resumable_fast=False, transport="usb-jtag"):
        """Model lost data/ACKs and receiver-confirmed offsets independently."""
        payload = bytes(range(256)) * (size // 256) + bytes(range(size % 256))
        client = fake_client([])
        client.device_info = (f"fs_fast=1;max_fast=3840;fs_bulk_cobs=1;max_bulk=2048;"
                              f"max_chunk={max_chunk};fs_chunk_crc32=1;fs_offset={int(offset_support)};"
                              f"fs_fast_resume={int(resumable_fast)};transport={transport}")
        received = bytearray()
        starts, negotiations, sends, text_sizes = [], [], [], []
        peer_fast = False

        def reply(sequence=1):
            return [pxadb.Frame(sequence, "OK", "") if len(received) == size else
                    pxadb.Frame(sequence, "READY", str(size - len(received)))]

        def collect(sequence, kinds, command, deadline):
            nonlocal peer_fast
            if command.startswith(("FSPUT ", "FSINSTALL ")):
                self.assertFalse(peer_fast, "resume command must follow a confirmed cancel")
                self.assertEqual(command.split()[3], hashlib.sha256(payload).hexdigest())
                starts.append(command)
                if not offset_support:
                    received.clear()
                return reply(sequence)
            if command.startswith("FSFAST "):
                negotiations.append(int(command.split()[1]))
                peer_fast = True
                if len(negotiations) == 2 and negotiation_error is not None:
                    raise negotiation_error
                return [pxadb.Frame(sequence, "OK",
                                   f"chunk={min(fast_cap, negotiations[-1])};window=1")]
            if command in {"FSABORT", "PING"}:
                self.assertEqual(command, "PING" if resumable_fast else "FSABORT")
                self.assertEqual(client.serial.writes[-2], b"\0\0")
                peer_fast = False
                if reset_on_abort and command == "FSABORT":
                    received.clear()
                return [pxadb.Frame(sequence, "OK", "pong" if resumable_fast else "aborted")]
            self.assertFalse(peer_fast, "text data cannot enter binary mode")
            fields = command.split()
            if fields[0] == "FSDATA2":
                self.assertEqual(int(fields[1]), len(received))
                chunk = base64.b64decode(fields[3])
                self.assertEqual(int(fields[2], 16), zlib.crc32(chunk))
            else:
                self.assertEqual(fields[0], "FSDATA")
                chunk = base64.b64decode(fields[-1])
            self.assertLessEqual(len(chunk), max_chunk)
            self.assertEqual(chunk, payload[len(received):len(received) + len(chunk)])
            text_sizes.append(len(chunk))
            received.extend(chunk)
            return reply(sequence)

        def send(offset, chunk, timeout):
            self.assertTrue(peer_fast)
            self.assertEqual(offset, len(received))
            self.assertEqual(chunk, payload[offset:offset + len(chunk)])
            sends.append((offset, len(chunk)))
            accepted, error = failures.get(len(sends), (True, None))
            if accepted:
                received.extend(chunk)
            if error is not None:
                raise error
            if len(received) == size:
                client.fast_upload_active = False
            return reply()

        with tempfile.TemporaryDirectory() as folder:
            source = pathlib.Path(folder) / "data"; source.write_bytes(payload)
            with mock.patch.dict(os.environ, {}, clear=True), \
                 mock.patch.object(client, "_collect_serial_frames", side_effect=collect), \
                 mock.patch.object(client, "send_fast_upload", side_effect=send):
                pxadb.NormalFsClient(client).put(source, "data", progress=lambda *_: None,
                                               stream_install=stream)
        self.assertEqual(bytes(received), payload)
        self.assertFalse(client.fast_upload_active)
        self.assertTrue(all(command == starts[0] for command in starts))
        return negotiations, sends, text_sizes, starts

    def test_uart_stream_starts_with_smaller_binary_frames(self):
        for transport, stream, expected in (("uart", True, 1920),
                                             ("uart", False, 3840),
                                             ("usb-jtag", True, 3840)):
            with self.subTest(transport=transport, stream=stream):
                modes, sends, _, _ = self.run_recovery({}, stream=stream, transport=transport)
                self.assertEqual(modes, [expected])
                self.assertEqual(sends[0], (0, expected))

    def test_fast_recovery_confirms_lost_data_or_ack_before_smaller_binary_retry(self):
        for accepted in (False, True):
            for stream in (False, True):
                with self.subTest(accepted=accepted, stream=stream):
                    modes, sends, text, starts = self.run_recovery(
                        {2: (accepted, pxadb.PxaDbError("lost ACK"))}, stream=stream)
                    self.assertEqual(modes, [3840, 1920])
                    self.assertEqual(sends[2][0], 7680 if accepted else 3840)
                    self.assertEqual(text, [])
                    self.assertEqual(len(starts), 2)

    def test_second_fast_failure_falls_back_with_device_text_limit(self):
        modes, _, text, _ = self.run_recovery({
            1: (False, pxadb.PxaDbError("lost ACK")),
            2: (False, pxadb.PxaDbError("lost ACK")),
        }, max_chunk=64)
        self.assertEqual(modes, [3840, 1920])
        self.assertTrue(text)
        self.assertLessEqual(max(text), 64)

    def test_stream_recovery_uses_receiver_rewind_after_abort(self):
        modes, sends, text, _ = self.run_recovery(
            {2: (True, pxadb.PxaDbError("lost ACK"))},
            stream=True, reset_on_abort=True)
        self.assertEqual(modes, [3840, 1920])
        self.assertEqual(sends[2], (0, 1920))
        self.assertEqual(text, [])

    def test_resumable_fast_transfer_keeps_accepted_bytes_on_lost_ack(self):
        modes, sends, text, _ = self.run_recovery(
            {2: (True, pxadb.PxaDbError("lost ACK"))}, stream=True,
            reset_on_abort=True, resumable_fast=True)
        self.assertEqual(modes, [3840, 1920])
        self.assertEqual(sends[2], (7680, 1920))
        self.assertEqual(text, [])

    def test_fast_recovery_respects_smaller_memory_negotiation(self):
        modes, sends, text, _ = self.run_recovery(
            {2: (False, pxadb.PxaDbError("lost ACK"))}, fast_cap=512)
        self.assertEqual(modes, [3840, 256])
        self.assertEqual(sends[2], (512, 256))
        self.assertEqual(text, [])

    def test_progress_does_not_reenable_fast_retry_for_same_file(self):
        modes, _, text, _ = self.run_recovery({
            2: (True, pxadb.PxaDbError("lost ACK")),
            40: (True, pxadb.PxaDbError("lost ACK")),
        }, size=100000)
        self.assertEqual(modes, [3840, 1920])
        self.assertTrue(text)

    def test_failed_fast_renegotiation_cancels_before_text_fallback(self):
        for error in (pxadb.PxaDbError("lost negotiation ACK"),
                      pxadb.PxaDbRejectedError("bulk_no_memory")):
            with self.subTest(error=error):
                modes, _, text, starts = self.run_recovery(
                    {1: (True, pxadb.PxaDbError("lost ACK"))},
                    negotiation_error=error, max_chunk=64)
                self.assertEqual(modes, [3840, 1920])
                self.assertTrue(text)
                self.assertEqual(len(starts), 3)

    def test_lost_final_fast_ack_confirms_completion_without_renegotiation(self):
        modes, _, text, starts = self.run_recovery(
            {1: (True, pxadb.PxaDbError("lost final ACK"))}, size=2000)
        self.assertEqual(modes, [3840])
        self.assertEqual(text, [])
        self.assertEqual(len(starts), 2)

    def test_fast_fatal_write_error_is_not_retried(self):
        with self.assertRaisesRegex(pxadb.PxaDbRejectedError, "file_write_failed"):
            self.run_recovery({1: (False, pxadb.PxaDbRejectedError("file_write_failed"))})

    def test_fast_retry_requires_offset_support(self):
        modes, _, text, _ = self.run_recovery(
            {2: (True, pxadb.PxaDbError("lost ACK"))}, offset_support=False)
        self.assertEqual(modes, [3840])
        self.assertTrue(text)

    def test_progress_callback_cannot_insert_text_into_binary_data(self):
        client = fake_client([])
        client.fast_upload_active = True
        with self.assertRaisesRegex(pxadb.PxaDbError, "owns the connection"):
            client.request("INFO")
        self.assertEqual(client.serial.writes, [])

    def test_fast_negotiation_and_single_frame_ack(self):
        client = fake_client([encoded_frame(1, "OK", "chunk=512;timeout_ms=10000;window=1"),
                              encoded_frame(2, "OK", "")])
        self.assertEqual(client.start_fast_upload(2048), 512)
        self.assertEqual(client.send_fast_upload(17, b"a\0b", 2)[-1].kind, "OK")
        raw = struct.pack("<4sIQI", b"PXD1", 2, 17, 3) + b"a\0b"
        self.assertEqual(client.serial.writes[1], pxadb.encode_bulk(raw + struct.pack("<I", zlib.crc32(raw))))
        self.assertFalse(client.fast_upload_active)
        client.cancel_fast_upload()
        self.assertEqual(len(client.serial.writes), 2)

    def test_malformed_fast_header_can_be_rejected_with_negotiation_sequence(self):
        client = fake_client([encoded_frame(1, "OK", "chunk=512;timeout_ms=10000;window=1"),
                              encoded_frame(99, "ERR", "invalid_file_chunk"),
                              encoded_frame(1, "ERR", "invalid_file_chunk")])
        self.assertEqual(client.start_fast_upload(2048), 512)
        with self.assertRaisesRegex(pxadb.PxaDbRejectedError, "invalid_file_chunk"):
            client.send_fast_upload(0, b"abc", 2)
        self.assertEqual([frame.sequence for frame in client.pending_frames], [99])

    def test_fast_negotiation_failure_can_cancel_uncertain_peer_state(self):
        client = fake_client([encoded_frame(1, "OK", "chunk=4096;window=1"),
                              encoded_frame(2, "OK", "aborted")])
        with self.assertRaisesRegex(pxadb.PxaDbError, "negotiation"):
            client.start_fast_upload(2048)
        client.cancel_fast_upload()
        self.assertEqual(client.serial.writes[1], b"\0\0")
        self.assertIn(b"FSABORT", client.serial.writes[2])

    def test_interrupted_fast_put_restores_command_mode(self):
        client = fake_client([encoded_frame(1, "READY", "512"),
                              encoded_frame(2, "OK", "chunk=256;window=1"),
                              encoded_frame(3, "OK", "aborted")])
        client.device_info = "fs_fast=1;fs_bulk_cobs=1;max_bulk=2048;fs_offset=1"
        with tempfile.TemporaryDirectory() as folder:
            source = pathlib.Path(folder) / "data"; source.write_bytes(bytes(512))
            with mock.patch.object(client, "send_fast_upload", side_effect=KeyboardInterrupt):
                with self.assertRaises(KeyboardInterrupt):
                    pxadb.NormalFsClient(client).put(source, "data", progress=lambda *_: None)
        self.assertIn(b"\0\0", client.serial.writes)
        self.assertIn(b"FSABORT", client.serial.writes[-1])

    def test_encoding_known_vectors_and_all_byte_values(self):
        for raw, encoded in [(b"", b"\x01\x00"), (b"\x00", b"\x01\x01\x00"),
                             (b"abc", b"\x04abc\x00"), (b"a\x00b", b"\x02a\x02b\x00")]:
            self.assertEqual(pxadb.encode_bulk(raw), encoded)
        for raw in [bytes(range(256)) * 64, b"a" * 254, b"a" * 255, b"\0" * 16384]:
            encoded = pxadb.encode_bulk(raw)
            self.assertEqual(encoded[-1], 0)
            self.assertNotIn(0, encoded[:-1])
            decoded = bytearray(); at = 0
            while at < len(encoded) - 1:
                code = encoded[at]; at += 1
                decoded.extend(encoded[at:at + code - 1]); at += code - 1
                if code < 255 and at < len(encoded) - 1: decoded.append(0)
            self.assertEqual(bytes(decoded), raw)
            self.assertLessEqual(len(encoded), len(raw) + len(raw) // 254 + 2)

    def test_admission_precedes_raw_bytes_and_completion_keeps_sequence(self):
        client = fake_client([encoded_frame(1, "CONTINUE", "4"),
                              encoded_frame(98, "OK", "unrelated"), encoded_frame(1, "READY", "7")])
        self.assertEqual(client.send_bulk_upload(3, b"a\0b\n", 2)[-1].payload, "7")
        self.assertTrue(client.serial.writes[0].startswith(b"PXADB1 1 FSBULK 3 4 "))
        self.assertEqual(client.serial.writes[1], pxadb.encode_bulk(b"a\0b\n"))
        self.assertEqual(client.pending_frames[0].sequence, 98)

    def test_rejected_admission_sends_no_file_bytes(self):
        client = fake_client([encoded_frame(1, "ERR", "offset_mismatch")])
        with self.assertRaisesRegex(pxadb.PxaDbRejectedError, "offset_mismatch"):
            client.send_bulk_upload(0, b"secret", 2)
        self.assertEqual(client.serial.writes[-1], b"\0")
        self.assertEqual(len(client.serial.writes), 2)

    def test_bad_admission_and_crc_failure_resynchronize(self):
        for frames in [[encoded_frame(1, "CONTINUE", "9")],
                       [encoded_frame(1, "CONTINUE", "3"), encoded_frame(1, "ERR", "chunk_checksum_mismatch")]]:
            client = fake_client(frames)
            with self.assertRaises(pxadb.PxaDbError): client.send_bulk_upload(0, b"abc", 2)
            self.assertEqual(client.serial.writes[-1], b"\0")


@unittest.skipUnless(sys.platform.startswith("linux") and pxadb.serial is not None,
                     "Linux pyserial UART control")
class AtomicUartOpenTest(unittest.TestCase):
    def test_open_clears_both_modem_lines_without_an_intermediate_reset_state(self):
        import fcntl
        import termios
        port = pxadb.serial.serialposix.Serial(None)
        original_dtr, original_rts = port._update_dtr_state, port._update_rts_state
        def opening():
            port.fd = 123
            port._update_dtr_state()
            port._update_rts_state()
        with mock.patch.object(port, "open", side_effect=opening), \
                mock.patch.object(fcntl, "ioctl") as ioctl:
            pxadb._open_uart_without_reset(port)
        mask = struct.pack("I", termios.TIOCM_DTR | termios.TIOCM_RTS)
        self.assertEqual(ioctl.call_args_list,
                         [mock.call(123, termios.TIOCMBIC, mask)] * 2)
        self.assertEqual(port._update_dtr_state, original_dtr)
        self.assertEqual(port._update_rts_state, original_rts)
        port.fd = None

    def test_failed_open_restores_normal_modem_controls(self):
        port = pxadb.serial.serialposix.Serial(None)
        original_dtr, original_rts = port._update_dtr_state, port._update_rts_state
        with mock.patch.object(port, "open", side_effect=OSError("busy")):
            with self.assertRaisesRegex(OSError, "busy"):
                pxadb._open_uart_without_reset(port)
        self.assertEqual(port._update_dtr_state, original_dtr)
        self.assertEqual(port._update_rts_state, original_rts)


class UsbRuntimeGuardTest(unittest.TestCase):
    def test_explicit_baud_does_not_read_or_change_shared_environment(self):
        port = SimpleNamespace(dtr=True, rts=True, port=None, open=mock.Mock(), close=mock.Mock())
        with mock.patch.object(pxadb, "serial_upload_profile", return_value="uart"), \
                mock.patch.object(pxadb, "_hold_usb_awake", return_value=None), \
                mock.patch.object(pxadb.serial, "Serial", return_value=port) as create, \
                mock.patch.dict(pxadb.os.environ, {"PXADB_BAUD": "invalid"}):
            pxadb.PxaDbClient("COM7", baudrate=460800)
            self.assertEqual(create.call_args.kwargs['baudrate'], 460800)
            self.assertEqual(pxadb.os.environ['PXADB_BAUD'], "invalid")

    def test_uart_deasserts_reset_and_boot_before_open(self):
        port = SimpleNamespace(dtr=True, rts=True, port=None, open=mock.Mock(), close=mock.Mock())
        def opened():
            self.assertFalse(port.dtr)
            self.assertFalse(port.rts)
            self.assertEqual(port.port, "/dev/ttyUSB1")
        port.open.side_effect = opened
        with mock.patch.object(pxadb, "serial_upload_profile", return_value="uart"), \
                mock.patch.object(pxadb, "_hold_usb_awake", return_value=None), \
                mock.patch.object(pxadb.serial, "Serial", return_value=port) as create:
            client = pxadb.PxaDbClient("/dev/ttyUSB1")
        self.assertIsNone(create.call_args.args[0])
        port.open.assert_called_once()
        self.assertIs(client.serial.serial_port, port)

    def test_native_usb_retains_existing_control_line_behavior(self):
        port = SimpleNamespace(dtr=True, rts=True, open=mock.Mock(), close=mock.Mock())
        with mock.patch.object(pxadb, "serial_upload_profile", return_value="usb"), \
                mock.patch.object(pxadb, "_hold_usb_awake", return_value=None), \
                mock.patch.object(pxadb.serial, "Serial", return_value=port) as create:
            pxadb.PxaDbClient("/dev/ttyACM0")
        self.assertEqual(create.call_args.args[0], "/dev/ttyACM0")
        self.assertTrue(port.dtr)
        self.assertTrue(port.rts)
        port.open.assert_not_called()

    def test_uart_open_failure_closes_port_and_releases_guard(self):
        port = SimpleNamespace(open=mock.Mock(side_effect=OSError("busy")), close=mock.Mock())
        with tempfile.TemporaryFile() as file:
            fd = os.dup(file.fileno())
            with mock.patch.object(pxadb, "serial_upload_profile", return_value="uart"), \
                    mock.patch.object(pxadb, "_hold_usb_awake", return_value=fd), \
                    mock.patch.object(pxadb.serial, "Serial", return_value=port):
                with self.assertRaises(OSError): pxadb.PxaDbClient("/dev/ttyUSB1")
            port.close.assert_called_once()
            with self.assertRaises(OSError): os.fstat(fd)

    def test_usb_parent_is_held_read_only_and_missing_devices_are_optional(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            physical = root / "bridge"
            interface = physical / "interface"
            interface.mkdir(parents=True)
            (physical / "busnum").write_text("1")
            (physical / "devnum").write_text("82")
            tty = root / "tty" / "ttyUSB1"
            tty.mkdir(parents=True)
            (tty / "device").symlink_to(interface)
            node = root / "usb" / "001" / "082"
            node.parent.mkdir(parents=True)
            node.write_bytes(b"usb")
            fd = pxadb._hold_usb_awake("/dev/ttyUSB1", tty_root=tty.parent, usb_root=root / "usb")
            self.assertIsNotNone(fd)
            try:
                self.assertEqual(os.read(fd, 3), b"usb")
                with self.assertRaises(OSError): os.write(fd, b"x")
            finally:
                os.close(fd)
            self.assertIsNone(pxadb._hold_usb_awake("/dev/missing", tty_root=tty.parent))

    def test_failed_serial_open_releases_the_usb_descriptor(self):
        with tempfile.TemporaryFile() as file:
            fd = os.dup(file.fileno())
            with mock.patch.object(pxadb, "_hold_usb_awake", return_value=fd), \
                    mock.patch.object(pxadb.serial, "Serial", side_effect=OSError("busy")):
                with self.assertRaises(OSError): pxadb.PxaDbClient("/dev/ttyUSB1")
            with self.assertRaises(OSError): os.fstat(fd)

    def test_client_close_releases_guard_once(self):
        with tempfile.TemporaryFile() as file:
            fd = os.dup(file.fileno())
            client = fake_client([])
            client._usb_awake_fd = fd
            client.close()
            client.close()
            with self.assertRaises(OSError): os.fstat(fd)


class Gray4CaptureTest(unittest.TestCase):
    def test_low_nibble_first_odd_width_padding_and_png(self):
        capture = pxadb.Screenshot(bytes((1, 0x10, 1, 0x32, 1, 0x54, 1, 0x76)),
                                   {"format": "gray4-rle", "width": "3", "height": "2", "stride": "2"})
        self.assertEqual(pxadb.gray4_rle_to_gray8(capture), bytes((0, 17, 34, 68, 85, 102)))
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "gray.png"
            pxadb.write_screenshot(capture, path)
            png = path.read_bytes()
        self.assertEqual(png[:8], b"\x89PNG\r\n\x1a\n")
        self.assertEqual(png[24:26], bytes((8, 0)))  # 8-bit grayscale PNG
        at = 8
        body = b""
        while at < len(png):
            length = struct.unpack(">I", png[at:at+4])[0]
            if png[at+4:at+8] == b"IDAT": body += png[at+8:at+8+length]
            at += 12 + length
        self.assertEqual(zlib.decompress(body), bytes((0, 0, 17, 34, 0, 68, 85, 102)))

    def test_long_runs_cross_rows(self):
        capture = pxadb.Screenshot(bytes((255, 0xff, 1, 0xff)),
                                   {"width": "32", "height": "16", "stride": "16"})
        self.assertEqual(pxadb.gray4_rle_to_gray8(capture), b"\xff" * 512)

    def test_rejects_invalid_and_oversized_runs(self):
        for data in (b"\x01", b"\x00\xff", b"\x03\xff", b"\x01\xff", b""):
            with self.subTest(data=data), self.assertRaises(pxadb.PxaDbError):
                pxadb.gray4_rle_to_gray8(pxadb.Screenshot(data, {"width": "4", "height": "1", "stride": "2"}))
        with self.assertRaises(pxadb.PxaDbError):
            pxadb.gray4_rle_to_gray8(pxadb.Screenshot(b"", {"width": "4", "height": "1", "stride": "1"}))
        with self.assertRaises(pxadb.PxaDbError):
            pxadb.gray4_rle_to_gray8(pxadb.Screenshot(b"", {"width": "4", "height": "1", "stride": "99999999"}))


def encoded_frame(sequence: int, kind: str, payload: str) -> bytes:
    encoded = "-" if not payload else base64.b64encode(payload.encode("utf-8")).decode("ascii")
    return f"PXADB1 {sequence} {kind} {encoded}\n".encode("ascii")


class FakeSerial:
    def __init__(self, lines: list[bytes]) -> None:
        self.lines = list(lines)
        self.writes: list[bytes] = []
        self.closed = False
        self.output_resets = 0

    @property
    def in_waiting(self) -> int:
        return len(self.lines)

    def write(self, value: bytes) -> int:
        self.writes.append(value)
        return len(value)

    def flush(self) -> None:
        pass

    def reset_output_buffer(self) -> None:
        self.output_resets += 1

    def readline(self) -> bytes:
        return self.lines.pop(0) if self.lines else b""

    def close(self) -> None:
        self.closed = True


class FakeBinaryTransport:
    def __init__(self, frames: list[tuple[int, int, int, bytes]]) -> None:
        self.frames = list(frames)
        self.writes: list[tuple[int, int, int, bytes]] = []

    def write_frame(self, kind: int, flags: int, sequence: int, payload: bytes) -> None:
        self.writes.append((kind, flags, sequence, payload))

    def read_frame(self) -> tuple[int, int, int, bytes] | None:
        return self.frames.pop(0) if self.frames else None

    def close(self) -> None:
        pass


def fake_client(lines: list[bytes]) -> pxadb.PxaDbClient:
    client = object.__new__(pxadb.PxaDbClient)
    client.serial = FakeSerial(lines)
    client.timeout = 0.05
    client.sequence = 0
    client.pending_frames = []
    client.log_subscribed = False
    client.device_info = ""
    return client


class FakeBufferedSerial:
    """Driver-like stub that never returns more than the requested size."""

    def __init__(self, chunks: list[bytes]) -> None:
        self.chunks = list(chunks)
        self.read_sizes: list[int] = []
        self.closed = False

    @property
    def in_waiting(self) -> int:
        return len(self.chunks[0]) if self.chunks else 0

    def read(self, size: int) -> bytes:
        self.read_sizes.append(size)
        if not self.chunks:
            return b""
        chunk = self.chunks[0]
        if len(chunk) > size:
            self.chunks[0] = chunk[size:]
            return chunk[:size]
        self.chunks.pop(0)
        return chunk

    def close(self) -> None:
        self.closed = True


class NativeHostDiscoveryTest(unittest.TestCase):
    def test_windows_without_getuid_keeps_serial_discovery(self):
        with mock.patch.object(pxadb.os, 'getuid', None, create=True), \
             mock.patch.dict(pxadb.os.environ, {}, clear=True):
            self.assertIsNone(pxadb.simulator_socket_root())
            self.assertEqual(pxadb.discover_simulators(.1), [])
            self.assertEqual(pxadb.resolve_pxadb_port('COM7', .1), 'COM7')
            with self.assertRaises(pxadb.argparse.ArgumentTypeError):
                pxadb.simulator_socket('pai-touch')

    def test_explicit_socket_root_does_not_evaluate_getuid(self):
        with mock.patch.object(pxadb.os, 'getuid', None, create=True), \
             mock.patch.dict(pxadb.os.environ, {'PXA_SIMULATOR_SOCKET_ROOT': '/custom'}):
            self.assertEqual(pxadb.simulator_socket('pai-touch'), 'unix:/custom/pai-touch.sock')


class SerialLineReaderTest(unittest.TestCase):
    @unittest.skipUnless(os.name == "posix", "POSIX non-blocking descriptors")
    def test_full_descriptor_returns_control_to_client_deadline(self) -> None:
        read_fd, write_fd = os.pipe()
        try:
            os.set_blocking(write_fd, False)
            while True:
                try:
                    os.write(write_fd, b"x" * 4096)
                except BlockingIOError:
                    break
            port = SimpleNamespace(write_timeout=0, fileno=lambda: write_fd,
                                   write=mock.Mock(side_effect=AssertionError("pyserial would retry EAGAIN")))
            reader = pxadb.SerialLineReader(port)
            self.assertEqual(reader.write(b"hello"), 0)
            client = object.__new__(pxadb.PxaDbClient)
            client.serial, client.timeout = reader, 2.0
            with mock.patch.object(pxadb.time, "monotonic", side_effect=[0.0, 0.1, 10.1]), \
                    mock.patch.object(pxadb.time, "sleep"):
                with self.assertRaisesRegex(pxadb.PxaDbError, "write timed out"):
                    client._write_bulk_bytes(b"hello")
            port.write.assert_not_called()
        finally:
            os.close(read_fd)
            os.close(write_fd)

    @unittest.skipUnless(os.name == "posix", "POSIX non-blocking descriptors")
    def test_partial_descriptor_write_reports_only_accepted_bytes(self) -> None:
        read_fd, write_fd = os.pipe()
        try:
            os.set_blocking(write_fd, False)
            port = SimpleNamespace(write_timeout=0, fileno=lambda: write_fd,
                                   write=mock.Mock(side_effect=AssertionError("unexpected delegated write")))
            payload = b"x" * (1024 * 1024)
            written = pxadb.SerialLineReader(port).write(payload)
            self.assertGreater(written, 0)
            self.assertLess(written, len(payload))
            self.assertEqual(os.read(read_fd, written), payload[:written])
        finally:
            os.close(read_fd)
            os.close(write_fd)

    @unittest.skipUnless(os.name == "posix", "POSIX serial errors")
    def test_disconnected_descriptor_keeps_serial_exception_contract(self) -> None:
        port = SimpleNamespace(write_timeout=0, fileno=lambda: -1)
        with self.assertRaises(pxadb.serial.SerialException):
            pxadb.SerialLineReader(port).write(b"hello")

    def test_other_write_modes_keep_driver_behavior(self) -> None:
        port = SimpleNamespace(write_timeout=1, write=mock.Mock(return_value=3))
        self.assertEqual(pxadb.SerialLineReader(port).write(b"abc"), 3)
        port.write.assert_called_once_with(b"abc")

    def test_reassembles_lines_without_byte_reads(self) -> None:
        port = FakeBufferedSerial([
            b"PXADB1 1 OK YQ", b"==\nPXADB1 2 LOG eA==\n",
        ])
        reader = pxadb.SerialLineReader(port, idle_timeout=0.01)
        self.assertEqual(reader.readline(), b"PXADB1 1 OK YQ==\n")
        self.assertEqual(reader.readline(), b"PXADB1 2 LOG eA==\n")
        self.assertGreater(min(port.read_sizes), 1)

    def test_partial_line_stays_buffered_until_complete(self) -> None:
        port = FakeBufferedSerial([b"PXADB1 1 LOG eA"])
        reader = pxadb.SerialLineReader(port, idle_timeout=0.01)
        self.assertEqual(reader.readline(), b"")
        self.assertEqual(reader.in_waiting, 15)
        port.chunks.append(b"==\n")
        self.assertEqual(reader.readline(), b"PXADB1 1 LOG eA==\n")
        self.assertEqual(reader.in_waiting, 0)


class PxaDbLogStreamingTest(unittest.TestCase):
    def test_usb_volume_install_and_copy_keep_the_original_result(self) -> None:
        for command in ("PACKAGE install-volume 17 c2RjYXJkL2dhbWUucHhh", "FSCOPY c291cmNl dGFyZ2V0"):
            with self.subTest(command=command):
                client=fake_client([]);client.upload_profile="usb";client.timeout=20
                def write(value):
                    client.serial.writes.append(value)
                    if value.endswith(b" PING\n"):
                        client.serial.lines += [encoded_frame(2,"OK","pong"),encoded_frame(1,"OK","completed")]
                    return len(value)
                client.serial.write=write
                with mock.patch.object(pxadb.time,"monotonic",side_effect=range(50)):
                    frames=client.request(command)
                self.assertEqual(frames[-1].payload,"completed")
                self.assertEqual(len(client.serial.writes),2)
                self.assertEqual(client.pending_frames,[])

    def test_usb_deploy_pings_without_confusing_results(self) -> None:
        client=fake_client([])
        client.upload_profile="usb"
        client.timeout=20
        def write(value):
            client.serial.writes.append(value)
            if value.endswith(b" PING\n"):
                client.serial.lines += [encoded_frame(2,"OK","pong"),
                                        encoded_frame(1,"OK","installed")]
            return len(value)
        client.serial.write=write
        with mock.patch.object(pxadb.time,"monotonic",side_effect=range(50)):
            frames=client.request("PACKAGE deploy pxa-test")
        self.assertEqual(frames[-1].payload,"installed")
        self.assertEqual(len(client.serial.writes),2)
        self.assertEqual(client.pending_frames,[])

    def test_usb_deploy_ping_cannot_hide_install_error(self) -> None:
        client=fake_client([]); client.upload_profile="usb"; client.timeout=20
        def write(value):
            if value.endswith(b" PING\n"):
                client.serial.lines += [encoded_frame(2,"OK","pong"),
                                        encoded_frame(1,"ERR","bad signature")]
            return len(value)
        client.serial.write=write
        with mock.patch.object(pxadb.time,"monotonic",side_effect=range(50)):
            with self.assertRaisesRegex(pxadb.PxaDbError,"bad signature"):
                client.request("PACKAGE deploy pxa-test")

    def test_uart_deploy_does_not_ping(self) -> None:
        client=fake_client([encoded_frame(1,"OK","installed")]);client.upload_profile="uart"
        self.assertEqual(client.request("PACKAGE deploy pxa-test")[-1].payload,"installed")
        self.assertEqual(len(client.serial.writes),1)

    def test_request_ignores_raw_console_output_before_response(self) -> None:
        client = fake_client([
            b"I (42) app: boot complete\r\n",
            encoded_frame(1, "OK", "ready"),
        ])
        frames = client.request("HELLO")
        self.assertEqual(frames[-1].payload, "ready")

    def test_lost_six_base64_bytes_rejects_partial_packages_reply(self) -> None:
        # Exact damaged PKG line from the P4 UART capture: "FsbGVk" was lost
        # from the encoded installed=1 field (228 -> 222 payload characters).
        damaged = (
            b"PXADB1 487666167 PKG "
            b"MTc5ODJhY2QwODQ5Mzk0NDA1OTcxM2FlZTlhNTYxMzVkZDRhMDgwZWNhYWY3YWE3"
            b"N2RmMTFmZGYzMTAyZDE3MTpweGEtY2FtZXJhCeebuOacugkwLjQuMQlidWlsdGluPTA7"
            b"aW5zdGPTE7c3RhZ2VkPTA7ZW5hYmxlZD0xO2FjdGl2ZT0xO2FyY2hpdmVkPTA7"
            b"YW1iaWd1b3VzPTA7dm9sdW1lPTA=\n"
        )
        payload = (
            "17982acd08493944059713aee9a56135dd4a080ecaaf7aa77df11fdf3102d171:"
            "pxa-camera\t相机\t0.4.1\tbuiltin=0;installed=1;staged=0;enabled=1;"
            "active=1;archived=0;ambiguous=0;volume=0"
        )
        complete = encoded_frame(487666167, "PKG", payload)
        self.assertEqual(len(complete.split()[3]), 228)
        self.assertEqual(len(damaged.split()[3]), 222)
        self.assertEqual(complete.replace(b"FsbGVk", b"", 1), damaged)
        self.assertIsNone(pxadb.parse_frame(damaged))
        client = fake_client([
            encoded_frame(487666167, "PKG", "pxa-store"),
            damaged, encoded_frame(487666167, "OK", ""),
        ])
        client.sequence = 487666166
        client.log_subscribed = True
        raw: list[bytes] = []
        client.raw_callback = raw.append
        with self.assertRaisesRegex(pxadb.PxaDbError,
                                    "^invalid PXADB response frame$"):
            client.request("PACKAGES")
        self.assertEqual(client.serial.writes, [b"PXADB1 487666167 PACKAGES\n"])
        self.assertEqual(raw, [])  # Never print the malformed reply's payload.
        self.assertEqual(client.serial.lines, [encoded_frame(487666167, "OK", "")])

    def test_malformed_matching_reply_never_replays_mutation_or_input(self) -> None:
        for command in ("PACKAGE deploy pxa-test", "PACKAGE install-volume 17 cGE=",
                        "FSCOPY c291cmNl dGFyZ2V0", "INPUT tap 0 1 12 34"):
            for damaged in (b"PXADB1 1 OK !!!\n", b"PXADB1 1 PKG\n"):
                with self.subTest(command=command, damaged=damaged):
                    client = fake_client([damaged, encoded_frame(1, "OK", "completed")])
                    with self.assertRaisesRegex(pxadb.PxaDbError,
                                                "^invalid PXADB response frame$"):
                        client.request(command)
                    self.assertEqual(client.serial.writes,
                                     [f"PXADB1 1 {command}\n".encode("ascii")])
                    self.assertEqual(client.serial.lines, [encoded_frame(1, "OK", "completed")])

    def test_malformed_other_sequences_and_raw_console_keep_their_behavior(self) -> None:
        noise = [b"\n", b"I (42) boot complete\r\n", b"PXADB1 0 LOG !!!\n",
                 b"PXADB1 10 PKG !!!\n", b"PXADB1 1suffix PKG !!!\n",
                 b"console: PXADB1 1 PKG !!!\n"]
        for subscribed in (False, True):
            with self.subTest(subscribed=subscribed):
                client = fake_client(noise + [encoded_frame(0, "LOG", "42\tready"),
                                             encoded_frame(2, "OK", "other"),
                                             encoded_frame(1, "OK", "done")])
                client.log_subscribed = subscribed
                logs: list[pxadb.Frame] = []
                raw: list[bytes] = []
                client.log_callback = logs.append
                client.raw_callback = raw.append
                self.assertEqual(client.request("HELLO"), [pxadb.Frame(1, "OK", "done")])
                self.assertEqual(raw, noise if subscribed else [])
                self.assertEqual(logs, [pxadb.Frame(0, "LOG", "42\tready")] if subscribed else [])
                expected = [pxadb.Frame(2, "OK", "other")]
                if not subscribed:
                    expected.insert(0, pxadb.Frame(0, "LOG", "42\tready"))
                self.assertEqual(client.pending_frames, expected)

    def test_hello_retries_after_a_missed_response(self) -> None:
        client = fake_client([encoded_frame(2, "OK", "ready")])
        calls = 0
        timeouts: list[float | None] = []

        def request(command: str,
                    timeout: float | None = None) -> list[pxadb.Frame]:
            nonlocal calls
            calls += 1
            timeouts.append(timeout)
            if calls == 1:
                raise pxadb.PxaDbError("device did not respond to HELLO")
            return [pxadb.Frame(2, "OK", "ready")]

        client.request = request  # type: ignore[method-assign]
        self.assertEqual(client.hello(attempts=2), "ready")
        self.assertEqual(calls, 2)
        self.assertTrue(all(value is not None and value <= client.timeout
                            for value in timeouts))

    def test_uart_allows_bridge_reset_boot_without_changing_native_deadline(self):
        for profile, budget, boots in (("uart", 2.0, True), ("usb", 2.0, False),
                                       ("uart", .6, False)):
            client = fake_client([])
            client.upload_profile = profile
            client.timeout = budget
            clock = [0.0]
            def request(command, timeout):
                clock[0] += timeout
                if clock[0] < 8.0:
                    raise pxadb.PxaDbError("application is still booting")
                return [pxadb.Frame(1, "OK", "ready")]
            client.request = request
            with mock.patch.object(pxadb.time, "monotonic", side_effect=lambda: clock[0]), \
                    mock.patch.object(pxadb.time, "sleep", side_effect=lambda t: clock.__setitem__(0, clock[0]+t)):
                if boots:
                    self.assertEqual(client.hello(), "ready")
                else:
                    with self.assertRaises(pxadb.PxaDbError): client.hello()
            self.assertEqual(client.timeout, budget)
            self.assertLessEqual(clock[0], budget + (10 if boots else 0) + .001)

    def test_close_tolerates_a_dead_port(self) -> None:
        class DeadPortError(Exception):
            pass

        class DeadSerial:
            def reset_output_buffer(self) -> None:
                raise DeadPortError(5, "Input/output error")

            def close(self) -> None:
                raise DeadPortError(5, "Input/output error")

        client = object.__new__(pxadb.PxaDbClient)
        client.serial = DeadSerial()
        client.log_subscribed = False
        client.binary_transport = None
        client.close()

    def test_command_write_does_not_wait_for_driver_flush(self) -> None:
        client = fake_client([])
        client._write_command(7, "PING")
        self.assertEqual(client.serial.writes, [b"PXADB1 7 PING\n"])

    def test_uart_upload_command_is_paced(self) -> None:
        for prefix in ("FSDATA 0 ", "FSDATA2 0 cbf43926 ", "FSINSTALL "):
            with self.subTest(prefix=prefix):
                client = fake_client([])
                client.upload_profile = "uart"
                command = prefix + "a" * 512
                with mock.patch.object(pxadb.time, "sleep") as sleep:
                    client._write_command(7, command)
                self.assertEqual(b"".join(client.serial.writes),
                                 f"PXADB1 7 {command}\n".encode("ascii"))
                self.assertTrue(all(len(part) <= 128 for part in client.serial.writes))
                self.assertEqual(sleep.call_count, len(client.serial.writes) - 1)

    def test_native_usb_upload_command_is_not_paced(self) -> None:
        for prefix in ("FSDATA 0 ", "FSINSTALL "):
            with self.subTest(prefix=prefix):
                client = fake_client([])
                client.upload_profile = "usb"
                command = prefix + "a" * 512
                with mock.patch.object(pxadb.time, "sleep") as sleep:
                    client._write_command(7, command)
                self.assertEqual(client.serial.writes,
                                 [f"PXADB1 7 {command}\n".encode("ascii")])
                sleep.assert_not_called()

    def test_buffered_uart_keeps_fifo_safe_pacing(self) -> None:
        for info, expected_burst in (
            ("fs_chunk_crc32=1;uart_rx_buffer=4096", 128),
            ("fs_chunk_crc32=1;uart_rx_buffer=8192", 128),
            ("fs_chunk_crc32=1;uart_rx_buffer=256", 128),
            ("fs_chunk_crc32=1;uart_rx_buffer=bad", 128),
            ("uart_rx_buffer=4096", 128),
        ):
            with self.subTest(info=info):
                client = fake_client([])
                client.upload_profile = "uart"
                client.device_info = info
                command = "FSDATA2 0 cbf43926 " + "a" * 1400
                with mock.patch.object(pxadb.time, "sleep"):
                    client._write_command(7, command)
                self.assertEqual(b"".join(client.serial.writes),
                                 f"PXADB1 7 {command}\n".encode())
                self.assertEqual(len(client.serial.writes[0]), expected_burst)

    def test_paced_upload_handles_partial_serial_writes(self) -> None:
        class PartialSerial(FakeSerial):
            def write(self, value: bytes) -> int:
                return super().write(value[:32])

        client = fake_client([])
        client.serial = PartialSerial([])
        client.upload_profile = "uart"
        command = "FSDATA 0 " + "a" * 300
        with mock.patch.object(pxadb.time, "sleep"):
            client._write_command(7, command)
        self.assertEqual(b"".join(client.serial.writes),
                         f"PXADB1 7 {command}\n".encode("ascii"))

    def test_close_preserves_pointer_session_until_explicit_end(self) -> None:
        client = fake_client([])
        client.device_info = "protocol=1"
        serial_port = client.serial
        client.close()
        self.assertEqual(serial_port.writes, [])
        self.assertEqual(serial_port.output_resets, 1)
        self.assertTrue(serial_port.closed)

    def test_explicit_session_end_cancels_pointer_before_bye(self) -> None:
        client = fake_client([
            encoded_frame(1, "OK", "processed"),
            encoded_frame(2, "OK", "disconnected"),
        ])
        pxadb.end_control_session(client)
        writes = [entry.decode("ascii") for entry in client.serial.writes]
        self.assertIn("INPUT CANCEL", writes[0])
        self.assertIn("BYE", writes[1])

    def test_offset_upload_seeks_to_confirmed_position(self) -> None:
        payload = b"abc"
        client = fake_client([
            encoded_frame(1, "READY", "3"),
            encoded_frame(2, "READY", "1"),
            encoded_frame(3, "OK", ""),
        ])
        client.device_info = "max_chunk=2;fs_offset=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(payload)
            pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
        writes = [entry.decode("ascii") for entry in client.serial.writes]
        digest = hashlib.sha256(payload).hexdigest()
        self.assertIn(f"FSPUT cHhhLXN0YXRlL2luYm94L3BheWxvYWQuYmlu 3 {digest}", writes[0])
        self.assertIn("FSDATA 0 YWI=", writes[1])
        self.assertIn("FSDATA 2 Yw==", writes[2])

    def test_upload_preserves_chinese_filename_in_utf8_wire_path(self) -> None:
        filename = "金庸群侠传.书剑江山.nes"
        remote = f"sdcard/PXA/media/nes/{filename}"
        payload = b"NES\x1a" + bytes(16)
        client = fake_client([
            encoded_frame(1, "READY", str(len(payload))),
            encoded_frame(2, "OK", ""),
        ])
        client.device_info = "max_chunk=64;fs_offset=1;fs_chunk_crc32=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / filename
            source.write_bytes(payload)
            pxadb.NormalFsClient(client).put(source, remote, progress=lambda *_: None)
        _, _, command, encoded_path, size, digest = client.serial.writes[0].decode("ascii").split()
        self.assertEqual(command, "FSPUT")
        self.assertEqual(base64.b64decode(encoded_path).decode("utf-8"), remote)
        self.assertEqual(int(size), len(payload))
        self.assertEqual(digest, hashlib.sha256(payload).hexdigest())
        command = b"".join(client.serial.writes).decode("ascii").splitlines()[-1]
        self.assertIn(f" FSDATA2 0 {zlib.crc32(payload):08x} ", command)
        self.assertEqual(base64.b64decode(command.split()[-1]), payload)

    def test_corrupted_upload_restarts_with_smaller_chunks_and_same_digest(self) -> None:
        payload = b"abcd"
        client = fake_client([
            encoded_frame(1, "READY", "4"),
            encoded_frame(2, "ERR", "invalid_file_chunk"),
            encoded_frame(3, "READY", "4"),
            encoded_frame(4, "READY", "2"),
            encoded_frame(5, "OK", ""),
        ])
        client.device_info = "max_chunk=4;fs_offset=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(payload)
            pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
        writes = [entry.decode("ascii").split(" ", 2)[2] for entry in client.serial.writes]
        self.assertEqual(writes[0], writes[2])
        self.assertIn(hashlib.sha256(payload).hexdigest(), writes[2])
        self.assertEqual(writes[3:], ["FSDATA 0 YWI=\n", "FSDATA 2 Y2Q=\n"])

    def test_upload_offset_rejections_resume_at_confirmed_position(self) -> None:
        for reason in ("invalid_offset", "offset_mismatch"):
            with self.subTest(reason=reason):
                client = fake_client([
                    encoded_frame(1, "READY", "3"),
                    encoded_frame(2, "ERR", reason),
                    encoded_frame(3, "READY", "1"),
                    encoded_frame(4, "OK", ""),
                ])
                client.device_info = "max_chunk=2;fs_offset=1"
                with tempfile.TemporaryDirectory() as directory:
                    source = pathlib.Path(directory) / "payload.bin"
                    source.write_bytes(b"abc")
                    pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
                self.assertIn(b"FSDATA 2 Yw==", client.serial.writes[-1])

    def test_checked_upload_retries_without_skipping_rejected_bytes(self) -> None:
        for reason in ("chunk_checksum_mismatch", "invalid_chunk_checksum"):
            with self.subTest(reason=reason):
                client = fake_client([
                    encoded_frame(1, "READY", "6"),
                    encoded_frame(2, "READY", "4"),
                    encoded_frame(3, "ERR", reason),
                    encoded_frame(4, "READY", "4"),
                    encoded_frame(5, "READY", "2"),
                    encoded_frame(6, "OK", ""),
                ])
                client.device_info = "max_chunk=2;fs_offset=1;fs_chunk_crc32=1"
                with tempfile.TemporaryDirectory() as directory:
                    source = pathlib.Path(directory) / "payload.bin"
                    source.write_bytes(b"abcdef")
                    pxadb.NormalFsClient(client).put(source, "payload.bin")
                commands = b"".join(client.serial.writes).decode().splitlines()
                data = [c.split(" ", 2)[2] for c in commands if " FSDATA2 " in c]
                # The rejected block is retried from the receiver's confirmed
                # prefix. The same whole-file SHA remains on every FSPUT.
                self.assertEqual(data, [
                    f"FSDATA2 0 {zlib.crc32(b'ab'):08x} YWI=",
                    f"FSDATA2 2 {zlib.crc32(b'cd'):08x} Y2Q=",
                    f"FSDATA2 2 {zlib.crc32(b'cd'):08x} Y2Q=",
                    f"FSDATA2 4 {zlib.crc32(b'ef'):08x} ZWY=",
                ])
                starts = [c.split(" ", 2)[2] for c in commands if " FSPUT " in c]
                self.assertEqual(len(starts), 2)
                self.assertEqual(starts[0], starts[1])

    def test_upload_write_rejection_is_not_retried(self) -> None:
        client = fake_client([
            encoded_frame(1, "READY", "3"),
            encoded_frame(2, "ERR", "file_write_failed;errno=28"),
        ])
        client.device_info = "max_chunk=3;fs_offset=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(b"abc")
            with self.assertRaisesRegex(pxadb.PxaDbRejectedError, "errno=28"):
                pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
        self.assertEqual(len(client.serial.writes), 2)

    def test_upload_lost_data_responses_have_a_retry_limit(self) -> None:
        client = fake_client([])
        client.device_info = "max_chunk=3;fs_offset=1"
        responses = []
        for _ in range(3):
            responses.extend(([pxadb.Frame(1, "READY", "3")], pxadb.PxaDbError("lost response")))
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(b"abc")
            with mock.patch.object(client, "request_until", side_effect=responses) as request:
                with self.assertRaisesRegex(pxadb.PxaDbError, "lost response"):
                    pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
                self.assertEqual(request.call_count, 6)

    def test_resumable_upload_budget_resets_after_confirmed_progress(self) -> None:
        client = fake_client([])
        client.device_info = "max_chunk=1024;fs_offset=1"
        payload = bytes(256 * 1024)
        position = 0
        failure_at = 64 * 1024
        failures = 0
        begins = 0

        def respond(command, terminal_kinds, timeout):
            nonlocal position, failure_at, failures, begins
            if command.startswith("FSPUT "):
                begins += 1
                return [pxadb.Frame(1, "READY", str(len(payload) - position))]
            _, offset, encoded = command.split(" ")
            self.assertEqual(int(offset), position)
            if position >= failure_at and failures < 3:
                failures += 1
                failure_at += 64 * 1024
                raise pxadb.PxaDbRejectedError("offset_mismatch")
            chunk = base64.b64decode(encoded)
            self.assertEqual(chunk, payload[position:position + len(chunk)])
            position += len(chunk)
            return [pxadb.Frame(1, "OK", "") if position == len(payload)
                    else pxadb.Frame(1, "READY", str(len(payload) - position))]

        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(payload)
            with mock.patch.object(client, "request_until", side_effect=respond):
                pxadb.NormalFsClient(client).put(source, "sdcard/game.pak")
        self.assertEqual((position, failures, begins), (len(payload), 3, 4))

    def test_uart_upload_chunk_override(self) -> None:
        payload = b"abcdef"
        client = fake_client([
            encoded_frame(1, "READY", "6"),
            encoded_frame(2, "READY", "4"),
            encoded_frame(3, "READY", "2"),
            encoded_frame(4, "OK", ""),
        ])
        client.device_info = "max_chunk=1024;fs_offset=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(payload)
            with mock.patch.dict("os.environ", {"PXADB_UART_UPLOAD_CHUNK": "2"}):
                pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
        writes = [entry.decode("ascii") for entry in client.serial.writes]
        self.assertEqual([int(entry.split(" ")[3]) for entry in writes[1:]],
                         [0, 2, 4])

    def test_uart_upload_defaults_to_safe_chunk(self) -> None:
        payload = b"x" * 130
        client = fake_client([
            encoded_frame(1, "READY", "130"),
            encoded_frame(2, "READY", "66"),
            encoded_frame(3, "READY", "2"),
            encoded_frame(4, "OK", ""),
        ])
        client.device_info = "max_chunk=1024;fs_offset=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(payload)
            with mock.patch.dict("os.environ", {}, clear=True):
                pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
        writes = [entry.decode("ascii") for entry in client.serial.writes]
        self.assertEqual([int(entry.split(" ")[3]) for entry in writes[1:]],
                         [0, 64, 128])

    def test_upload_chunk_follows_serial_profile(self) -> None:
        payload = b"x" * 600
        for profile, chunk_size in (("usb", 256), ("uart", 512)):
            with self.subTest(profile=profile):
                client = fake_client([
                    encoded_frame(1, "READY", "600"),
                    encoded_frame(2, "READY", str(600 - chunk_size)),
                    encoded_frame(3, "OK", ""),
                ])
                client.upload_profile = profile
                client.device_info = "max_chunk=1024;fs_offset=1"
                with tempfile.TemporaryDirectory() as directory:
                    source = pathlib.Path(directory) / "payload.bin"
                    source.write_bytes(payload)
                    with mock.patch.dict("os.environ", {}, clear=True):
                        pxadb.NormalFsClient(client).put(
                            source, "pxa-state/inbox/payload.bin")
                writes = b"".join(client.serial.writes).decode("ascii").splitlines()
                self.assertEqual([int(entry.split(" ")[3]) for entry in writes[1:]],
                                 [0, chunk_size])

    def test_binary_upload_keeps_file_data_unencoded(self) -> None:
        responses = [
            (pxadb.BINARY_RESPONSE, 0, 1, b"READY\x003"),
            (pxadb.BINARY_RESPONSE, 0, 2, b"OK\x00"),
        ]
        client = object.__new__(pxadb.PxaDbClient)
        client.binary_transport = FakeBinaryTransport(responses)
        client.tcp_token = ""
        client.timeout = 0.05
        client.sequence = 0
        client.pending_frames = []
        client.log_subscribed = False
        client.device_info = "max_chunk=65536;fs_offset=1;binary=1"
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(b"abc")
            pxadb.NormalFsClient(client).put(source, "pxa-state/inbox/payload.bin")
        writes = client.binary_transport.writes
        self.assertEqual(writes[0][0], pxadb.BINARY_COMMAND)
        self.assertEqual(writes[1][0], pxadb.BINARY_UPLOAD_DATA)
        self.assertEqual(writes[1][3][8:], b"abc")

    def test_doctor_parser(self) -> None:
        arguments = pxadb.build_parser().parse_args(["doctor", "--port", "/dev/ttyACM1"])
        self.assertEqual(arguments.command, "doctor")
        self.assertEqual(arguments.port, "/dev/ttyACM1")

    def test_candidate_ports_include_uart_bridges(self) -> None:
        ports = [
            SimpleNamespace(device="/dev/ttyACM0", vid=pxadb.ESPRESSIF_USB_VID,
                            description="USB JTAG"),
            SimpleNamespace(device="/dev/ttyUSB0", vid=0x10C4,
                            description="CP210x"),
        ]
        with mock.patch.object(pxadb, "list_ports") as list_ports:
            list_ports.comports.return_value = ports
            candidates = pxadb.candidate_ports()
        self.assertEqual([candidate.device for candidate in candidates],
                         ["/dev/ttyACM0", "/dev/ttyUSB0"])

    def test_serial_upload_profile_uses_usb_identity(self) -> None:
        ports = [
            SimpleNamespace(device="/dev/ttyACM0", vid=pxadb.ESPRESSIF_USB_VID),
            SimpleNamespace(device="/dev/ttyUSB0", vid=0x10C4),
        ]
        with mock.patch.object(pxadb, "list_ports") as list_ports:
            list_ports.comports.return_value = ports
            self.assertEqual(pxadb.serial_upload_profile("/dev/ttyACM0"), "usb")
            self.assertEqual(pxadb.serial_upload_profile("/dev/ttyUSB0"), "uart")
            self.assertEqual(pxadb.serial_upload_profile("/dev/unknown"), "unknown")

    def test_serial_upload_profile_accepts_persistent_device_alias(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            device = pathlib.Path(directory) / "ttyACM1"
            device.touch()
            alias = pathlib.Path(directory) / "by-id-pai-touch"
            alias.symlink_to(device)
            with mock.patch.object(pxadb, "list_ports") as list_ports:
                list_ports.comports.return_value = [SimpleNamespace(
                    device=str(device), vid=pxadb.ESPRESSIF_USB_VID)]
                self.assertEqual(pxadb.serial_upload_profile(str(alias)), "usb")

    def test_simulator_parser_selects_a_unix_socket(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "list", "--simulator", "pai-touch"
        ])
        self.assertTrue(arguments.port.startswith("unix:"))
        self.assertTrue(arguments.port.endswith("/pai-touch.sock"))

    def test_simulator_parser_selects_an_instance_socket(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "list", "--simulator", "pai-touch@demo-a"
        ])
        self.assertTrue(arguments.port.endswith("/pai-touch@demo-a.sock"))

    def test_automatic_selection_uses_the_only_running_simulator(self) -> None:
        simulator = pxadb.Device("simulator:pai-touch", "desktop simulator",
                                 "protocol=2;simulator=1")
        with mock.patch.object(pxadb, "discover_simulators", return_value=[simulator]), \
                mock.patch.object(pxadb, "discover_devices", return_value=[]):
            port = pxadb.resolve_pxadb_port(None, 0.1)
        self.assertTrue(port.startswith("unix:"))
        self.assertTrue(port.endswith("/pai-touch.sock"))

    def test_package_run_launches_the_selected_simulator_profile(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "run", "pxa-voxel-craft", "--simulator", "pai-touch"
        ])
        completed = mock.MagicMock(returncode=0)
        with mock.patch.object(pxadb, "resolve_pxadb_port", return_value=arguments.port), \
                mock.patch.object(pxadb, "open_client", side_effect=pxadb.PxaDbRejectedError("unsupported_simulator_command")), \
                mock.patch.object(pxadb.subprocess, "run", return_value=completed) as run:
            self.assertEqual(pxadb.command_package_run(arguments), 0)
        self.assertEqual(run.call_args.args[0][-4:],
                         ["--profile", "pai-touch", "--installed", "pxa-voxel-craft"])

    def test_package_run_forwards_the_selected_simulator_instance(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "run", "pxa-voxel-craft", "--simulator", "pai-touch@demo-a"
        ])
        completed = mock.MagicMock(returncode=0)
        with mock.patch.object(pxadb, "resolve_pxadb_port", return_value=arguments.port), \
                mock.patch.object(pxadb, "open_client", side_effect=pxadb.PxaDbRejectedError("unsupported_simulator_command")), \
                mock.patch.object(pxadb.subprocess, "run", return_value=completed) as run:
            self.assertEqual(pxadb.command_package_run(arguments), 0)
        self.assertEqual(run.call_args.args[0][-6:], [
            "--profile", "pai-touch", "--instance", "demo-a",
            "--installed", "pxa-voxel-craft",
        ])

    def test_package_run_on_device_requests_a_launch(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "run", "pxa-voxel-craft", "--port", "/dev/ttyACM0"
        ])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "open_client", return_value=client):
            self.assertEqual(pxadb.command_package_run(arguments), 0)
        client.__enter__().request.assert_called_once_with(
            "PACKAGE run pxa-voxel-craft")

    def test_package_run_live_simulator_requests_owner_without_source_launcher(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "run", "hello", "--simulator", "pai-touch@external"])
        client = mock.MagicMock()
        with mock.patch.object(pathlib.Path, "exists", return_value=True), \
                mock.patch.object(pxadb, "open_client", return_value=client), \
                mock.patch.object(pxadb.subprocess, "run") as launcher:
            self.assertEqual(pxadb.command_package_run(arguments), 0)
        client.__enter__().request.assert_called_once_with("PACKAGE run hello")
        launcher.assert_not_called()

    def test_package_stop_on_device_requests_a_stop(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "stop", "pxa-voxel-craft", "--port", "/dev/ttyACM0"
        ])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "open_client", return_value=client):
            self.assertEqual(pxadb.command_package_stop(arguments), 0)
        client.__enter__().request.assert_called_once_with(
            "PACKAGE stop pxa-voxel-craft")

    def test_package_install_uses_requested_deploy_timeout(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "install", "pxa-pixel-dungeon", "--port", "/dev/ttyACM0",
            "--timeout", "180", "--yes"
        ])
        client = mock.MagicMock()
        client.__enter__().request.side_effect = [[], []]
        with mock.patch.object(pxadb, "open_client", return_value=client):
            self.assertEqual(pxadb.command_package_install(arguments), 0)
        client.__enter__().request.assert_any_call(
            "PACKAGE deploy pxa-pixel-dungeon", timeout=180.0)

    def test_container_deploy_uses_manifest_id_instead_of_filename(self) -> None:
        payload = b"pt-manager"
        records = struct.pack("<HH", 2, len(payload)) + payload
        manifest = struct.pack("<4sHHI", b"PXAM", 0, 7, len(records)) + records
        header = bytearray(64)
        struct.pack_into("<4sH", header, 0, b"PXAC", 0)
        struct.pack_into("<H", header, 8, 64)
        struct.pack_into("<I", header, 16, len(manifest))
        with tempfile.TemporaryDirectory() as directory:
            container = pathlib.Path(directory) / "pxa-pxa-wimg.pxa"
            container.write_bytes(header + manifest)
            self.assertEqual(pxadb.package_source(str(container), None),
                             (container, "pt-manager"))
            with self.assertRaisesRegex(pxadb.PxaDbError, "must match"):
                pxadb.package_source(str(container), "pxa-pxa-wimg")

    def test_container_with_truncated_manifest_is_rejected_before_upload(self) -> None:
        header = bytearray(64)
        struct.pack_into("<4sH", header, 0, b"PXAC", 0)
        struct.pack_into("<H", header, 8, 64)
        struct.pack_into("<I", header, 16, 99)
        with tempfile.TemporaryDirectory() as directory:
            container = pathlib.Path(directory) / "pxa-example.pxa"
            container.write_bytes(header)
            with self.assertRaisesRegex(pxadb.PxaDbError, "manifest"):
                pxadb.package_source(str(container), None)

    def test_staging_directory_removes_same_identity_pxa_file(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "pxa-example"
            artifacts = source / "artifacts"
            artifacts.mkdir(parents=True)
            (source / "manifest.pxm").write_bytes(b"manifest")
            (source / "signature.pxs").write_bytes(b"signature")
            (artifacts / "main.wasm").write_bytes(b"wasm")
            client = mock.MagicMock()
            with mock.patch.object(pxadb, "open_file_client", return_value=client), \
                    mock.patch.object(pxadb, "package_compatibility",return_value={'status':'compatible','checks':[]}), \
                    mock.patch.object(pxadb, "fs_remove") as remove:
                pxadb.stage_package(source, "pxa-example", "/dev/ttyACM0", 1.0)
        root = "pxa-state/inbox/pxa-example"
        self.assertEqual(remove.call_args_list, [
            mock.call(client, f"{root}.pxa", 1.0),
        ])
        self.assertIn(
            mock.call(f"FSRMTREE {pxadb.client_encode_path(root)}", timeout=1.0),
            client.client.request.call_args_list,
        )

    def test_devices_includes_running_simulator(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            socket_path = pathlib.Path(directory) / "pai-touch.sock"
            socket_path.touch()
            client = mock.MagicMock()
            client.device_info = "protocol=2;simulator=1"
            with mock.patch.dict("os.environ", {"PXA_SIMULATOR_SOCKET_ROOT": directory}), \
                    mock.patch.object(pxadb, "open_client",
                                      return_value=contextlib.nullcontext(client)), \
                    mock.patch.object(pxadb, "discover_devices", return_value=[]), \
                    mock.patch("sys.stdout", new_callable=io.StringIO) as output:
                pxadb.command_devices(mock.MagicMock(timeout=0.1))
            self.assertIn("List of devices attached", output.getvalue())
            self.assertIn("simulator:pai-touch\tdevice\tprotocol=2;simulator=1",
                          output.getvalue())

    def test_request_streams_logs_and_raw_crash_output(self) -> None:
        client = fake_client([
            encoded_frame(0, "LOG", "123\tinstall started"),
            b"Guru Meditation Error: Core  0 panic'ed\r\n",
            encoded_frame(1, "PKG", "pxa-test"),
            encoded_frame(1, "OK", "done"),
        ])
        client.log_subscribed = True
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            frames = client.request("PACKAGES")
        self.assertEqual([frame.kind for frame in frames], ["PKG", "OK"])
        self.assertIn("install started", stdout.getvalue())
        self.assertIn("[serial] Guru Meditation Error", stderr.getvalue())

    def test_subscribe_prints_history(self) -> None:
        client = fake_client([
            encoded_frame(1, "LOG", "456\tboot complete"),
            encoded_frame(1, "OK", "subscribed"),
        ])
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            client.subscribe_logs()
        self.assertTrue(client.log_subscribed)
        self.assertIn("boot complete", stdout.getvalue())

    def test_request_prefers_callbacks_over_console_output(self) -> None:
        client = fake_client([
            encoded_frame(0, "LOG", "123\tinstall started"),
            b"Guru Meditation Error: Core  0 panic'ed\r\n",
            encoded_frame(1, "OK", "done"),
        ])
        client.log_subscribed = True
        logs: list[pxadb.Frame] = []
        raw: list[bytes] = []
        client.log_callback = logs.append
        client.raw_callback = raw.append
        stdout = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            frames = client.request("PACKAGES")
        self.assertEqual([frame.kind for frame in frames], ["OK"])
        self.assertEqual([frame.payload for frame in logs], ["123\tinstall started"])
        self.assertEqual(raw, [b"Guru Meditation Error: Core  0 panic'ed\r\n"])
        self.assertEqual(stdout.getvalue(), "")
        self.assertEqual(stderr.getvalue(), "")

    def test_pump_dispatches_buffered_output_between_requests(self) -> None:
        client = fake_client([
            encoded_frame(0, "LOG", "123\tinstall started"),
            b"raw console text\r\n",
        ])
        client.log_subscribed = True
        logs: list[pxadb.Frame] = []
        raw: list[bytes] = []
        client.log_callback = logs.append
        client.raw_callback = raw.append
        self.assertEqual(client.pump_logs(), 2)
        self.assertEqual([frame.payload for frame in logs], ["123\tinstall started"])
        self.assertEqual(raw, [b"raw console text\r\n"])
        self.assertEqual(client.pump_logs(), 0)

    def test_install_accepts_logcat_option(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "package", "install", "package.pxa", "--logcat"
        ])
        self.assertTrue(arguments.logcat)

    def test_poweroff_command_and_unsupported_error(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "poweroff", "--port", "/dev/ttyACM0"
        ])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "open_client", return_value=client):
            self.assertEqual(pxadb.command_poweroff(arguments), 0)
        client.__enter__().request.assert_called_once_with("POWEROFF")

        client.__enter__().request.side_effect = pxadb.PxaDbError(
            "poweroff_not_supported")
        with mock.patch.object(pxadb, "open_client", return_value=client), \
                self.assertRaisesRegex(pxadb.PxaDbError,
                                       "does not support software power-off"):
            pxadb.command_poweroff(arguments)

    def test_perf_uses_lightweight_command_without_info(self) -> None:
        arguments = pxadb.build_parser().parse_args(["perf", "--port", "/dev/ttyACM0"])
        client = mock.MagicMock()
        client.__enter__().request.return_value = [
            pxadb.Frame(1, "OK", "presentation_fps_x10=104")]
        output = io.StringIO()
        with mock.patch.object(pxadb, "open_client", return_value=client), \
                contextlib.redirect_stdout(output):
            self.assertEqual(pxadb.command_perf(arguments), 0)
        client.__enter__().request.assert_called_once_with("PERF FPS")
        self.assertEqual(json.loads(output.getvalue()), {
            "presentation_fps_x10": 104, "presentation_fps": 10.4})

    def test_perf_rejects_malformed_counters(self) -> None:
        arguments = pxadb.build_parser().parse_args(["perf", "--port", "/dev/ttyACM0"])
        for payload in ("", "presentation_fps_x10=-1", "presentation_fps_x10=nan",
                        "presentation_fps_x10=4294967296"):
            client = mock.MagicMock()
            client.__enter__().request.return_value = [pxadb.Frame(1,"OK",payload)]
            with self.subTest(payload=payload), \
                    mock.patch.object(pxadb,"open_client",return_value=client), \
                    self.assertRaisesRegex(pxadb.PxaDbError,"malformed presentation FPS"):
                pxadb.command_perf(arguments)
            client.__enter__().request.assert_called_once_with("PERF FPS")

    def test_memory_command_parses_scoped_device_counters(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "memory", "--port", "/dev/ttyACM0"
        ])
        frames = [
            pxadb.Frame(1, "DATA", "scope=heap;sram_total=100;sram_free=40;psram_free=300"),
            pxadb.Frame(1, "DATA", "scope=budget;internal=7;external=18;fixed=12"),
            pxadb.Frame(1, "DATA", "scope=kind;name=raster;internal=2;external=9"),
            pxadb.Frame(1, "DATA", "scope=surface;frame=1024;scratch=128;mailbox=64;probe=0;peak_total=1216"),
            pxadb.Frame(1, "OK", ""),
        ]
        client = mock.MagicMock()
        client.__enter__().request.return_value = frames
        output = io.StringIO()
        with mock.patch.object(pxadb, "open_client", return_value=client), \
                contextlib.redirect_stdout(output):
            self.assertEqual(pxadb.command_memory(arguments), 0)
        client.__enter__().request.assert_called_once_with("MEMORY")
        self.assertEqual(json.loads(output.getvalue()), {
            "heap": {"sram_total": 100, "sram_free": 40, "psram_free": 300},
            "budget": {"internal": 7, "external": 18, "fixed": 12},
            "surface": {"frame": 1024, "scratch": 128, "mailbox": 64,
                        "probe": 0, "peak_total": 1216},
            "kinds": {"raster": {"internal": 2, "external": 9}},
        })

    def test_input_and_screenshot_parsers(self) -> None:
        touch = pxadb.build_parser().parse_args([
            "input", "touch", "move", "148", "120", "--port", "/dev/ttyACM0"
        ])
        self.assertEqual((touch.action, touch.x, touch.y), ("move", 148, 120))
        key = pxadb.build_parser().parse_args(["input", "key", "home"])
        self.assertEqual(key.key, "home")
        swipe = pxadb.build_parser().parse_args([
            "input", "swipe", "40", "120", "250", "120",
            "--duration-ms", "300", "--steps", "12",
        ])
        self.assertEqual((swipe.x1, swipe.x2, swipe.duration_ms, swipe.steps),
                         (40, 250, 300, 12))
        sync = pxadb.build_parser().parse_args(["sync"])
        self.assertEqual(sync.command, "sync")
        screenshot = pxadb.build_parser().parse_args([
            "screenshot", "capture.png", "--after-present"
        ])
        self.assertEqual((screenshot.output, screenshot.after_present),
                         ("capture.png", True))

    def test_controller_hold_releases_after_error(self) -> None:
        args = pxadb.build_parser().parse_args([
            "input", "controller", "0x810", "--hold-ms", "0", "--port", "/dev/ttyACM0"])
        self.assertEqual(args.buttons, 2064)
        client = mock.MagicMock()
        client.__enter__.return_value.request.side_effect = [
            pxadb.PxaDbError("lost acknowledgement"), []]
        with mock.patch.object(pxadb, "open_client", return_value=client):
            with self.assertRaisesRegex(pxadb.PxaDbError, "lost acknowledgement"):
                pxadb.command_input_controller(args)
        self.assertEqual(client.__enter__.return_value.request.call_args_list,
                         [mock.call("INPUT CONTROLLER 0 1 2064"), mock.call("INPUT CANCEL")])

    def test_controller_rejects_invalid_mask_before_opening_port(self) -> None:
        for buttons, duration in [(4096, 200), (-1, 200), (0, -1), (0, 60001)]:
            args = pxadb.build_parser().parse_args([
                "input", "controller", str(buttons), "--hold-ms", str(duration)])
            with mock.patch.object(pxadb, "open_client") as connection:
                with self.assertRaises(pxadb.PxaDbError):
                    pxadb.command_input_controller(args)
                connection.assert_not_called()

    def test_device_capabilities_parses_the_hello_list(self) -> None:
        info = ("protocol=1;capabilities=info,fs,reboot,input-v2,"
                "screenshot-rgb565,screenshot-jpeg;max_chunk=1024")
        self.assertEqual(pxadb.device_capabilities(info),
                         {"info", "fs", "reboot", "input-v2",
                          "screenshot-rgb565", "screenshot-jpeg"})
        self.assertEqual(pxadb.device_capabilities(""), set())

    def test_screenshot_jpeg_option_requests_a_jpeg_frame(self) -> None:
        arguments = pxadb.build_parser().parse_args(["screenshot", "--jpeg"])
        self.assertTrue(arguments.jpeg)
        self.assertIsNone(arguments.output)
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "resolve_pxadb_port",
                               return_value="/dev/ttyACM0"), \
                mock.patch.object(pxadb, "open_client", return_value=client), \
                mock.patch.object(pxadb, "screenshot_capture",
                                  return_value=pxadb.Screenshot(b"", {})), \
                mock.patch.object(pxadb, "write_screenshot") as write:
            pxadb.command_screenshot(arguments)
        client.__enter__().request.assert_called_once_with(
            "SCREENSHOT JPEG", timeout=600.0)
        self.assertEqual(write.call_args.args[1],
                         pathlib.Path("screenshot.jpg"))

    def test_screenshot_jpeg_after_present_combines_both_modes(self) -> None:
        arguments = pxadb.build_parser().parse_args(
            ["screenshot", "frame.jpg", "--jpeg", "--after-present"])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "resolve_pxadb_port",
                               return_value="/dev/ttyACM0"), \
                mock.patch.object(pxadb, "open_client", return_value=client), \
                mock.patch.object(pxadb, "screenshot_capture",
                                  return_value=pxadb.Screenshot(b"", {})), \
                mock.patch.object(pxadb, "write_screenshot") as write:
            pxadb.command_screenshot(arguments)
        client.__enter__().request.assert_called_once_with(
            "SCREENSHOT JPEG AFTER_PRESENT", timeout=600.0)
        self.assertEqual(write.call_args.args[1], pathlib.Path("frame.jpg"))

    def test_screenshot_retryable_only_covers_integrity_failures(self) -> None:
        self.assertTrue(pxadb.screenshot_retryable(pxadb.PxaDbError(
            "screenshot chunk offset mismatch: expected 2048, got 3072")))
        self.assertTrue(pxadb.screenshot_retryable(pxadb.PxaDbError(
            "screenshot SHA-256 mismatch")))
        self.assertTrue(pxadb.screenshot_retryable(pxadb.PxaDbError(
            "device returned an empty screenshot")))
        self.assertTrue(pxadb.screenshot_retryable(pxadb.PxaDbError(
            "invalid PXADB response frame")))
        self.assertFalse(pxadb.screenshot_retryable(pxadb.PxaDbError(
            "screenshot_rate_limited")))
        self.assertFalse(pxadb.screenshot_retryable(pxadb.PxaDbError(
            "device did not respond to SCREENSHOT")))

    def test_screenshot_retries_an_incomplete_frame(self) -> None:
        arguments = pxadb.build_parser().parse_args(["screenshot", "capture.png"])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "resolve_pxadb_port",
                               return_value="/dev/ttyACM0"), \
                mock.patch.object(pxadb, "open_client", return_value=client), \
                mock.patch.object(pxadb, "screenshot_capture", side_effect=[
                    pxadb.PxaDbError(
                        "screenshot chunk offset mismatch: expected 2048, "
                        "got 3072"),
                    pxadb.Screenshot(b"", {}),
                ]), \
                mock.patch.object(pxadb, "write_screenshot"), \
                mock.patch.object(pxadb.time, "sleep") as sleep:
            self.assertEqual(pxadb.command_screenshot(arguments), 0)
        self.assertEqual(client.__enter__().request.call_count, 2)
        sleep.assert_called_once_with(0.3)

    def test_screenshot_retake_keeps_three_attempts_and_full_frame_sha(self) -> None:
        arguments = pxadb.build_parser().parse_args(["screenshot", "capture.jpg", "--jpeg"])
        payload = b"\xff\xd8actual complete frame\xff\xd9"
        encoded = base64.b64encode(payload).decode("ascii")
        digest = hashlib.sha256(payload).hexdigest()
        client = fake_client([
            encoded_frame(1, "META", f"format=jpeg;bytes={len(payload)};sha256={digest}"),
            b"PXADB1 1 DATA !!!\n", encoded_frame(1, "OK", ""),
            encoded_frame(2, "META", f"format=jpeg;bytes={len(payload)};sha256={'0' * 64}"),
            encoded_frame(2, "DATA", "0\t" + encoded), encoded_frame(2, "OK", ""),
            encoded_frame(3, "META", f"format=jpeg;bytes={len(payload)};sha256={digest}"),
            encoded_frame(3, "DATA", "0\t" + encoded), encoded_frame(3, "OK", ""),
        ])
        with mock.patch.object(pxadb, "resolve_pxadb_port", return_value="/unused"), \
                mock.patch.object(pxadb, "open_client", return_value=contextlib.nullcontext(client)), \
                mock.patch.object(pxadb, "write_screenshot") as write, \
                mock.patch.object(pxadb.time, "sleep") as sleep:
            self.assertEqual(pxadb.command_screenshot(arguments), 0)
        self.assertEqual(client.serial.writes,
                         [f"PXADB1 {i} SCREENSHOT JPEG\n".encode("ascii") for i in (1, 2, 3)])
        self.assertEqual(sleep.call_args_list, [mock.call(0.3), mock.call(0.3)])
        capture = write.call_args.args[0]
        self.assertEqual(capture.data, payload)
        self.assertEqual(capture.metadata["sha256"], digest)
        self.assertEqual(client.pending_frames, [pxadb.Frame(1, "OK", "")])

    def test_screenshot_invalid_matching_reply_stops_after_three_attempts(self) -> None:
        arguments = pxadb.build_parser().parse_args(["screenshot", "capture.jpg", "--jpeg"])
        client = fake_client([f"PXADB1 {i} DATA !!!\n".encode("ascii") for i in (1, 2, 3)])
        with mock.patch.object(pxadb, "resolve_pxadb_port", return_value="/unused"), \
                mock.patch.object(pxadb, "open_client", return_value=contextlib.nullcontext(client)), \
                mock.patch.object(pxadb, "write_screenshot") as write, \
                mock.patch.object(pxadb.time, "sleep") as sleep:
            with self.assertRaisesRegex(pxadb.PxaDbError, "^invalid PXADB response frame$"):
                pxadb.command_screenshot(arguments)
        self.assertEqual(client.serial.writes,
                         [f"PXADB1 {i} SCREENSHOT JPEG\n".encode("ascii") for i in (1, 2, 3)])
        self.assertEqual(sleep.call_args_list, [mock.call(0.3), mock.call(0.3)])
        write.assert_not_called()

    def test_screenshot_data_frames_decode_binary(self) -> None:
        payload = b"\xff\xd8\x00\xff\xd9"
        frames = [
            pxadb.Frame(1, "META", "format=jpeg;bytes=5"),
            pxadb.Frame(1, "DATA", base64.b64encode(payload).decode("ascii")),
            pxadb.Frame(1, "OK", ""),
        ]
        self.assertEqual(pxadb.screenshot_bytes(frames), payload)

    def test_rgb565_screenshot_checks_offsets_hash_and_converts_png(self) -> None:
        payload = bytes((0x00, 0xF8, 0xE0, 0x07, 0x1F, 0x00))
        digest = hashlib.sha256(payload).hexdigest()
        frames = [
            pxadb.Frame(
                1, "META",
                f"format=rgb565le;width=3;height=1;stride=6;bytes=6;sha256={digest}",
            ),
            pxadb.Frame(1, "DATA", "0\t" + base64.b64encode(payload[:4]).decode()),
            pxadb.Frame(1, "DATA", "4\t" + base64.b64encode(payload[4:]).decode()),
            pxadb.Frame(1, "OK", ""),
        ]
        capture = pxadb.screenshot_capture(frames)
        png = pxadb.rgb565le_to_png(capture.data, 3, 1, 6)
        self.assertEqual(png[:8], b"\x89PNG\r\n\x1a\n")
        offset = 8
        image_data = b""
        while offset < len(png):
            length = struct.unpack(">I", png[offset:offset + 4])[0]
            kind = png[offset + 4:offset + 8]
            chunk = png[offset + 8:offset + 8 + length]
            if kind == b"IDAT":
                image_data += chunk
            offset += 12 + length
        self.assertEqual(zlib.decompress(image_data),
                         b"\x00\xff\x00\x00\x00\xff\x00\x00\x00\xff")

    def test_rgb565_png_expands_every_color_and_skips_row_padding(self) -> None:
        width, height, stride = 256, 256, 516
        pixels = [y * width + x for y in range(height) for x in range(width)]
        rows = [struct.pack(f"<{width}H", *pixels[y * width:(y + 1) * width]) + b"\xAA" * 4
                for y in range(height)]
        png = pxadb.rgb565le_to_png(b"".join(rows), width, height, stride)
        length = struct.unpack(">I", png[33:37])[0]
        self.assertEqual(png[37:41], b"IDAT")
        expected = bytearray()
        for y in range(height):
            expected.append(0)
            for value in pixels[y * width:(y + 1) * width]:
                red, green, blue = value >> 11, (value >> 5) & 63, value & 31
                expected.extend((red << 3 | red >> 2, green << 2 | green >> 4,
                                 blue << 3 | blue >> 2))
        self.assertEqual(zlib.decompress(png[41:41 + length]), bytes(expected))

    def test_screenshot_checks_the_output_directory_before_capturing(self) -> None:
        arguments = pxadb.build_parser().parse_args(["screenshot", "missing-directory/a.png"])
        with mock.patch.object(pxadb, "resolve_pxadb_port", return_value="/unused"), \
                mock.patch.object(pxadb, "open_client") as connect:
            with self.assertRaisesRegex(pxadb.PxaDbError, "output directory"):
                pxadb.command_screenshot(arguments)
        connect.assert_not_called()

    def test_late_replies_are_bounded(self) -> None:
        client = fake_client([encoded_frame(99, "DATA", str(i)) for i in range(200)] +
                             [encoded_frame(1, "OK", "")])
        client.timeout = 5.0
        client.request("INFO")
        self.assertEqual(len(client.pending_frames), pxadb.PENDING_FRAME_LIMIT)
        self.assertEqual(client.pending_frames[-1].payload, "199")

    def test_screenshot_rejects_wrong_offset_and_hash(self) -> None:
        encoded = base64.b64encode(b"ab").decode()
        with self.assertRaisesRegex(pxadb.PxaDbError, "offset mismatch"):
            pxadb.screenshot_capture([
                pxadb.Frame(1, "META", "format=rgb565le;bytes=2"),
                pxadb.Frame(1, "DATA", "1\t" + encoded),
            ])
        with self.assertRaisesRegex(pxadb.PxaDbError, "SHA-256"):
            pxadb.screenshot_capture([
                pxadb.Frame(1, "META", "format=rgb565le;bytes=2;sha256=00"),
                pxadb.Frame(1, "DATA", "0\t" + encoded),
            ])

    def test_device_scenario_uses_shared_command_syntax(self) -> None:
        commands: list[str] = []

        class Client:
            timeout = 0.1

            def request(self, command: str, timeout: float | None = None) -> list[pxadb.Frame]:
                del timeout
                commands.append(command)
                return [pxadb.Frame(1, "OK", "")]

        with tempfile.TemporaryDirectory() as directory:
            script = pathlib.Path(directory) / "input.pxauto"
            script.write_text(
                "tap 10 20\n"
                "swipe 1 2 3 4 50\n"
                "pointer down 5 6\n"
                "pointer up 5 6\n"
                "key home\n"
                "sync\n"
            )
            pxadb.run_device_scenario(Client(), script)  # type: ignore[arg-type]
        self.assertEqual(commands, [
            "INPUT TAP 10 20",
            "INPUT SWIPE 1 2 3 4 50 12",
            "INPUT POINTER DOWN 5 6 0",
            "INPUT POINTER UP 5 6 0",
            "INPUT KEY HOME",
            "INPUT SYNC",
        ])


class PackageActionBudgetTest(unittest.TestCase):
    def test_slow_deletion_does_not_extend_discovery_or_other_controls(self):
        for action, requested, expected in (("uninstall", 2, 120),
                                             ("clear-data", 5, 120),
                                             ("uninstall", 240, 240),
                                             ("disable", 2, 2)):
            with self.subTest(action=action, requested=requested):
                args = pxadb.build_parser().parse_args([
                    "package", action, "publisher:owned-probe", "--port", "/dev/ttyACM0",
                    "--timeout", str(requested)])
                client = mock.MagicMock()
                with mock.patch.object(pxadb, "resolve_pxadb_port", return_value=args.port) as discover, \
                     mock.patch.object(pxadb, "open_client") as opened, \
                     contextlib.redirect_stdout(io.StringIO()):
                    opened.return_value.__enter__.return_value = client
                    self.assertEqual(pxadb.command_package_action(args), 0)
                    discover.assert_called_once_with(args.port, requested)
                    opened.assert_called_once_with(args.port, requested, args.logcat)
                    client.request.assert_called_once_with(
                        f"PACKAGE {action} publisher:owned-probe", timeout=expected)

    def test_uncertain_deletion_is_not_retried_or_reported_as_success(self):
        args = pxadb.build_parser().parse_args([
            "package", "uninstall", "publisher:owned-probe", "--port", "/dev/ttyACM0"])
        client = mock.MagicMock()
        client.request.side_effect = pxadb.PxaDbError("completion timed out")
        with mock.patch.object(pxadb, "resolve_pxadb_port", return_value=args.port), \
             mock.patch.object(pxadb, "open_client") as opened, \
             contextlib.redirect_stdout(io.StringIO()) as output:
            opened.return_value.__enter__.return_value = client
            with self.assertRaisesRegex(pxadb.PxaDbError, "completion timed out"):
                pxadb.command_package_action(args)
            client.request.assert_called_once()
            self.assertEqual(output.getvalue(), "")


class PackageStorageTest(unittest.TestCase):
    @staticmethod
    def container(root: pathlib.Path) -> pathlib.Path:
        def record(tag, data):
            return struct.pack("<HH", tag, len(data)) + data
        body = record(2, b"pxa-storage-test")
        for path, size in ((b"assets/audio/one.s16", 500000),
                           (b"assets/audio/two.s16", 700000)):
            body += record(17, record(1, path) + record(2, struct.pack("<Q", size)))
        manifest = b"PXAM" + struct.pack("<HHI", 0, 7, len(body)) + body
        header = bytearray(64)
        struct.pack_into("<4sHH", header, 0, b"PXAC", 0, 1)
        struct.pack_into("<H", header, 8, 64)
        struct.pack_into("<I", header, 16, len(manifest))
        source = root / "test.pxa"
        source.write_bytes(header + manifest + b"compressed data")
        return source

    def test_budget_counts_decoded_files_and_shared_directory_once(self):
        with tempfile.TemporaryDirectory() as directory:
            source = self.container(pathlib.Path(directory))
            upload, install = pxadb.package_storage_required(source)
            expected_files = sum(((n + 4031) // 4032 + 1) * 4096
                                 for n in (500000, 700000))
            self.assertEqual(install, 128 * 1024 + len(pxadb.read_package_manifest(source)) +
                             4 * 4096 + expected_files + 2 * 2 * 4096)
            self.assertGreater(install, 1200000)
            self.assertEqual(upload, 5 * 4096 +
                             ((source.stat().st_size + 4031) // 4032) * 4096)

    def test_streaming_admission_only_reserves_index_beside_decoded_files(self):
        with tempfile.TemporaryDirectory() as directory:
            source = self.container(pathlib.Path(directory))
            raw = bytearray(source.read_bytes())
            struct.pack_into("<H", raw, 6, 2); struct.pack_into("<I", raw, 56, 48 * 40)
            struct.pack_into("<HH", raw, 12, 1, 12)
            source.write_bytes(raw + bytes(400000))
            upload, install = pxadb.package_storage_required(source)
            peer = mock.Mock(device_info="package_stream=2")
            peer.request.return_value = [pxadb.Frame(1, "OK", f"storage_free={install + 32768};package_receive=1")]
            fs = mock.Mock(client=peer)
            pxadb.check_package_storage(fs, source)
            pxadb._stage_package_files(fs, source, "pxa-storage-test", 10, True)
            fs.put.assert_called_once_with(source, "pxa-state/inbox/.receiving-pxa-storage-test", stream_install=True)
            peer.device_info = "package_stream=1"
            with self.assertRaisesRegex(pxadb.PxaDbError, "newer firmware"):
                pxadb.check_package_storage(fs, source)
            self.assertGreater(upload, 32768)

    def test_install_space_shortage_fails_before_any_filesystem_mutation(self):
        with tempfile.TemporaryDirectory() as directory:
            source = self.container(pathlib.Path(directory))
            upload, install = pxadb.package_storage_required(source)
            peer = mock.Mock(device_info="")
            peer.request.return_value = [pxadb.Frame(1, "OK", f"storage_free={upload + install - 1}")]
            fs = mock.Mock(client=peer)
            with self.assertRaisesRegex(pxadb.PxaDbError, "Upload has not started"):
                pxadb.stage_package_files(fs, source, "pxa-storage-test", 10)
            self.assertEqual(peer.request.call_args_list,[mock.call('INFO'),mock.call('INFO')])
            fs.put.assert_not_called()
            fs.mkdir.assert_not_called()
            fs.remove.assert_not_called()

    def test_exact_budget_and_missing_legacy_metrics_are_allowed(self):
        with tempfile.TemporaryDirectory() as directory:
            source = self.container(pathlib.Path(directory))
            required = sum(pxadb.package_storage_required(source))
            peer = mock.Mock(device_info="")
            fs = pxadb.NormalFsClient(peer)
            for info in (f"storage_free={required}", "target=esp32s3"):
                peer.request.return_value = [pxadb.Frame(1, "OK", info)]
                pxadb.check_package_storage(fs, source)

    def test_invalid_nested_file_size_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            source = self.container(pathlib.Path(directory))
            source.write_bytes(source.read_bytes().replace(struct.pack("<HHQ", 2, 8, 500000),
                                                          struct.pack("<HHQ", 2, 7, 500000)))
            with self.assertRaisesRegex(pxadb.PxaDbError, "invalid file size"):
                pxadb.package_storage_required(source)

    def test_adoption_budget_only_applies_to_directory_on_capable_host(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            container = self.container(root)
            package = root / "package"
            package.mkdir()
            (package / "manifest.pxm").write_bytes(pxadb.read_package_manifest(container))
            (package / "signature.pxs").write_bytes(bytes(108))
            (package / "asset").write_bytes(bytes(100000))
            upload, install = pxadb.package_storage_required(package)
            peer = mock.Mock(device_info="")
            fs = pxadb.NormalFsClient(peer)
            peer.request.return_value = [pxadb.Frame(1, "OK",
                f"storage_free={upload + 128 * 1024};package_directory_adopt=1")]
            pxadb.check_package_storage(fs, package)
            peer.request.return_value = [pxadb.Frame(1, "OK",
                f"storage_free={upload + 128 * 1024}")]
            with self.assertRaises(pxadb.PxaDbError):
                pxadb.check_package_storage(fs, package)
            peer.request.return_value = [pxadb.Frame(1, "OK",
                "storage_free=200000;package_directory_adopt=1")]
            with self.assertRaises(pxadb.PxaDbError):
                pxadb.check_package_storage(fs, container)


class PackageReceiveTest(unittest.TestCase):
    def package(self, root):
        package = root / "package"
        (package / "assets/ui/deep").mkdir(parents=True)
        (package / "assets/ui/deep/image.bin").write_bytes(b"image")
        source = PackageStorageTest.container(root)
        (package / "manifest.pxm").write_bytes(pxadb.read_package_manifest(source))
        (package / "signature.pxs").write_bytes(bytes(108))
        return package

    def client(self):
        peer = mock.Mock(device_info='')
        def request(command, **kwargs):
            return [pxadb.Frame(1, "OK", "storage_free=10000000;package_receive=1;package_directory_adopt=1"
                                if command == "INFO" else "")]
        peer.request.side_effect = request
        return mock.Mock(client=peer)

    def test_receive_is_invisible_and_builds_all_parent_directories(self):
        with tempfile.TemporaryDirectory() as directory:
            fs = self.client()
            pxadb.stage_package_files(fs, self.package(pathlib.Path(directory)),
                                      "pxa-storage-test", 10, publish=False)
            paths = [call.args[1] for call in fs.put.call_args_list]
            self.assertTrue(all(path.startswith("pxa-state/inbox/.receiving-pxa-storage-test/")
                                for path in paths))
            dirs = [call.args[0] for call in fs.mkdir.call_args_list]
            prefix = "pxa-state/inbox/.receiving-pxa-storage-test/"
            self.assertLess(dirs.index(prefix + "assets"), dirs.index(prefix + "assets/ui"))
            self.assertLess(dirs.index(prefix + "assets/ui"), dirs.index(prefix + "assets/ui/deep"))
            self.assertFalse(any(call.args[0].startswith("PACKAGE publish")
                                 for call in fs.client.request.call_args_list))

    def test_explicit_stage_publishes_once_and_failure_aborts(self):
        with tempfile.TemporaryDirectory() as directory:
            source = self.package(pathlib.Path(directory))
            fs = self.client()
            pxadb.stage_package_files(fs, source, "pxa-storage-test", 10)
            fs.client.request.assert_any_call("PACKAGE publish pxa-storage-test", timeout=60.0)
            fs = self.client()
            fs.put.side_effect = pxadb.PxaDbError("transfer interrupted")
            with self.assertRaisesRegex(pxadb.PxaDbError, "transfer interrupted"):
                pxadb.stage_package_files(fs, source, "pxa-storage-test", 10)
            fs.client.request.assert_any_call("FSABORT", timeout=5.0)
            commands = [call.args[0] for call in fs.client.request.call_args_list]
            self.assertTrue(any(command.startswith("FSRMTREE ") for command in commands))
            self.assertNotIn("PACKAGE publish pxa-storage-test", commands)

    def test_successful_handshake_closes_the_device_session(self):
        client = fake_client([encoded_frame(1, "OK", "protocol=1"),
                              encoded_frame(2, "OK", "disconnected")])
        self.assertEqual(client.hello(), "protocol=1")
        client.close()
        self.assertTrue(any(b" BYE\n" in command for command in client.serial.writes))
        self.assertTrue(client.serial.closed)

    def test_cleanup_connection_loss_does_not_mask_upload_failure(self):
        with tempfile.TemporaryDirectory() as directory:
            fs = self.client()
            fs.put.side_effect = pxadb.PxaDbError("original upload failure")
            normal_request = fs.client.request.side_effect
            def disconnected_after_upload(command, **kwargs):
                if fs.put.called:
                    raise OSError("connection lost")
                return normal_request(command, **kwargs)
            fs.client.request.side_effect = disconnected_after_upload
            with self.assertRaisesRegex(pxadb.PxaDbError, "original upload failure"):
                pxadb.stage_package_files(fs, self.package(pathlib.Path(directory)),
                                          "pxa-storage-test", 10)


class FileVerificationBudgetTest(unittest.TestCase):
    def test_resumed_large_file_waits_for_final_hash_without_slow_chunk_acks(self) -> None:
        client = fake_client([])
        client.device_info = "max_chunk=192;fs_offset=1;fs_chunk_crc32=1"
        total = 50 * 1024 * 1024
        calls = []
        def respond(command, terminal_kinds, timeout):
            calls.append((command, timeout))
            if command.startswith("FSPUT "):
                return [pxadb.Frame(1, "READY", "193")]
            if len(calls) == 2:
                self.assertLessEqual(timeout, 10)
                self.assertTrue(command.startswith(f"FSDATA2 {total-193} "))
                return [pxadb.Frame(1, "READY", "1")]
            # The final byte still needs the whole 50 MiB hash budget.
            if timeout < 400:
                raise pxadb.PxaDbError("timed out hashing the SD card")
            self.assertTrue(command.startswith(f"FSDATA2 {total-1} "))
            return [pxadb.Frame(1, "OK", "")]
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "large.pak"
            with source.open("wb") as file:
                file.truncate(total)
            with mock.patch.object(client, "request_until", side_effect=respond):
                pxadb.NormalFsClient(client).put(source, "sdcard/large.pak")
        self.assertEqual(len(calls), 3)  # No retry or retransmission of the file.

    def test_known_size_digest_allows_slow_sd_verification(self) -> None:
        client = fake_client([])
        client.device_info = "fs_sha256=1"
        total = 50 * 1024 * 1024
        sha = "a" * 64
        def respond(command, timeout):
            if timeout < 400:
                raise pxadb.PxaDbError("timed out hashing the SD card")
            return [pxadb.Frame(1, "OK", f"sha256={sha};bytes={total}")]
        with mock.patch.object(client, "request", side_effect=respond) as request:
            self.assertEqual(pxadb.NormalFsClient(client)._expected_digest("sdcard/large.pak", total), (sha, total))
        self.assertEqual(request.call_count, 1)

    def test_explicit_longer_digest_deadline_is_respected(self) -> None:
        client = fake_client([])
        client.device_info = "fs_sha256=1"
        client.timeout = 1200.0
        with mock.patch.object(client, "request", return_value=[pxadb.Frame(1, "OK", "sha256=" + "a" * 64 + ";bytes=1")]) as request:
            pxadb.NormalFsClient(client)._expected_digest("sdcard/file")
        self.assertEqual(request.call_args.kwargs["timeout"], 1200.0)


class BinarySocketTransportTest(unittest.TestCase):
    def setUp(self) -> None:
        self.peer, host = socket.socketpair()
        self.addCleanup(self.peer.close)
        self.addCleanup(host.close)
        host.settimeout(0.02)
        self.transport = object.__new__(pxadb.BinarySocketTransport)
        self.transport.socket = host
        self.transport.received = bytearray()

    @staticmethod
    def packet(sequence: int, payload: bytes) -> bytes:
        return pxadb.BINARY_HEADER.pack(len(payload), pxadb.BINARY_RESPONSE, 0, sequence) + payload

    def test_frame_split_by_poll_timeouts_stays_synchronized(self) -> None:
        packet = self.packet(7, b"payload")
        for split in range(1, len(packet)):
            with self.subTest(split=split):
                self.peer.sendall(packet[:split])
                self.assertIsNone(self.transport.read_frame())
                self.peer.sendall(packet[split:] + self.packet(8, b""))
                self.assertEqual(self.transport.read_frame(),
                                 (pxadb.BINARY_RESPONSE, 0, 7, b"payload"))
                self.assertEqual(self.transport.read_frame(),
                                 (pxadb.BINARY_RESPONSE, 0, 8, b""))
        self.assertIsNone(self.transport.read_frame())

    def test_oversized_frame_and_disconnect_are_reported(self) -> None:
        self.peer.sendall(pxadb.BINARY_HEADER.pack(pxadb.BINARY_MAX_PAYLOAD + 1, 2, 0, 1))
        with self.assertRaisesRegex(pxadb.PxaDbError, "oversized"):
            self.transport.read_frame()
        self.transport.received.clear()
        self.peer.close()
        with self.assertRaisesRegex(pxadb.PxaDbError, "disconnected"):
            self.transport.read_frame()


class WaitForDeviceTest(unittest.TestCase):
    """Drive the wait loop with a virtual clock and scripted endpoints."""

    def setUp(self) -> None:
        self.now = 0.0
        for name, value in (("monotonic", lambda: self.now), ("sleep", self.sleep)):
            patch = mock.patch.object(pxadb.time, name, value)
            patch.start()
            self.addCleanup(patch.stop)

    def sleep(self, seconds: float) -> None:
        self.now += seconds

    @staticmethod
    def endpoint(serial: str, *states: str):
        client = mock.MagicMock()
        client.device_info = f"protocol=1;serial={serial}"
        client.request.side_effect = [[pxadb.Frame(1, "OK", f"serial={serial};pxa={state}")]
                                      for state in states]
        return contextlib.nullcontext(client)

    def test_waits_through_reboot_and_host_start(self) -> None:
        with mock.patch.object(pxadb, "open_client", side_effect=[
                OSError("port vanished"), pxadb.PxaDbError("timeout"),
                self.endpoint("A", "starting", "ready")]), \
                mock.patch.object(pxadb, "discover_devices", return_value=[]):
            self.assertEqual(pxadb.wait_for_device("/dev/ttyACM0", 1.0, 30.0, "A"),
                             "serial=A;pxa=ready")

    def test_follows_the_serial_number_to_a_new_port(self) -> None:
        opened = []

        def open_client(port, timeout):
            opened.append(port)
            return self.endpoint("A" if port == "/dev/ttyACM1" else "B", "ready")

        devices = [pxadb.Device("/dev/ttyACM0", "", "serial=B"),
                   pxadb.Device("/dev/ttyACM1", "", "serial=A")]
        with mock.patch.object(pxadb, "open_client", side_effect=open_client), \
                mock.patch.object(pxadb, "discover_devices", return_value=devices):
            pxadb.wait_for_device("/dev/ttyACM0", 1.0, 30.0, "A")
        self.assertEqual(opened, ["/dev/ttyACM0", "/dev/ttyACM1"])

    def test_reports_the_last_reason_after_the_deadline(self) -> None:
        with mock.patch.object(pxadb, "open_client", side_effect=OSError("no such port")):
            with self.assertRaisesRegex(pxadb.PxaDbError, "within 5 s: no such port"):
                pxadb.wait_for_device("/dev/ttyACM0", 1.0, 5.0)
        self.assertLess(self.now, 6.0)

    def test_failed_host_and_ambiguous_endpoints_stop_at_once(self) -> None:
        with mock.patch.object(pxadb, "open_client", return_value=self.endpoint("A", "unavailable")):
            with self.assertRaises(pxadb.PxaDbHostUnavailableError):
                pxadb.wait_for_device("/dev/ttyACM0", 1.0, 30.0)
        with mock.patch.object(pxadb, "resolve_pxadb_port",
                               side_effect=pxadb.PxaDbAmbiguousError("multiple")):
            with self.assertRaises(pxadb.PxaDbAmbiguousError):
                pxadb.wait_for_device(None, 1.0, 30.0)
        with self.assertRaisesRegex(pxadb.PxaDbError, "--token"):
            pxadb.wait_for_device("lan:192.0.2.1:1", 1.0, 30.0)
        self.assertEqual(self.now, 0.0)

    def test_reboot_waits_for_the_same_device(self) -> None:
        arguments = pxadb.build_parser().parse_args(["reboot", "--port", "/dev/ttyACM0", "--wait", "9"])
        client = mock.MagicMock(device_info="serial=A")
        with mock.patch.object(pxadb, "open_client", return_value=contextlib.nullcontext(client)), \
                mock.patch.object(pxadb, "wait_for_device", return_value="pxa=ready") as wait, \
                contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(pxadb.command_reboot(arguments), 0)
        client.request.assert_called_once_with("REBOOT")
        wait.assert_called_once_with("/dev/ttyACM0", 2.0, 9.0, "A")
        self.assertEqual(output.getvalue(), "pxa=ready\n")
        self.assertIsNone(pxadb.build_parser().parse_args(["reboot"]).wait)
        self.assertEqual(pxadb.build_parser().parse_args(["reboot", "--wait"]).wait, 60.0)


class DirectoryTransferTest(unittest.TestCase):
    class Device:
        """A NormalFsClient stand-in backed by a dictionary; None marks a directory."""

        def __init__(self, files=None) -> None:
            self.files = dict(files or {})

        def mkdir(self, path):
            self.files[path] = None

        def put(self, source, path):
            self.files[path] = source.read_bytes()

        def get(self, path, destination):
            destination.write_bytes(self.files[path])

        def list(self, path):
            prefix = "" if path == "." else path + "/"
            return [("D" if data is None else "F", len(data or b""), name[len(prefix):])
                    for name, data in sorted(self.files.items())
                    if name.startswith(prefix) and "/" not in name[len(prefix):]]

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = pathlib.Path(temporary.name)

    def test_tree_round_trip_keeps_empty_directories(self) -> None:
        source = self.root / "source"
        (source / "sub/empty").mkdir(parents=True)
        (source / "a.txt").write_bytes(b"a")
        (source / "sub/音乐.bin").write_bytes(b"\0\1")
        device = self.Device()
        self.assertEqual(pxadb.fs_push_tree(device, source, "sdcard/backup/"), 2)
        self.assertEqual(device.files, {
            "sdcard/backup": None, "sdcard/backup/a.txt": b"a", "sdcard/backup/sub": None,
            "sdcard/backup/sub/empty": None, "sdcard/backup/sub/音乐.bin": b"\0\1"})
        copy = self.root / "copy"
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(pxadb.fs_pull_tree(device, "sdcard/backup", copy), 2)
        self.assertEqual(sorted(p.relative_to(copy).as_posix() for p in copy.rglob("*")),
                         ["a.txt", "sub", "sub/empty", "sub/音乐.bin"])
        self.assertEqual((copy / "sub/音乐.bin").read_bytes(), b"\0\1")

    def test_device_names_cannot_leave_the_local_directory(self) -> None:
        for name in ("..", "a/b", "", "a\0b"):
            with self.subTest(name=name):
                device = mock.MagicMock()
                device.list.return_value = [("F", 1, name)]
                with self.assertRaisesRegex(pxadb.PxaDbError, "unsafe file name"):
                    pxadb.fs_pull_tree(device, "sdcard", self.root / "copy")
                device.get.assert_not_called()

    def test_pull_target_is_checked_before_the_transfer(self) -> None:
        self.assertEqual(pxadb.fs_pull_destination("sdcard/a.txt", str(self.root)),
                         self.root / "a.txt")
        self.assertEqual(pxadb.fs_pull_destination("sdcard/a.txt", str(self.root / "b")),
                         self.root / "b")
        for remote, local in (("sdcard/a.txt", self.root / "missing/b"), (".", self.root)):
            with self.subTest(remote=remote), self.assertRaises(pxadb.PxaDbError):
                pxadb.fs_pull_destination(remote, str(local))

    def test_pushing_a_directory_needs_recursive(self) -> None:
        arguments = pxadb.build_parser().parse_args(
            ["fs", "push", str(self.root), "sdcard/x", "--port", "/dev/ttyACM0"])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "open_file_client", return_value=client):
            with self.assertRaisesRegex(pxadb.PxaDbError, "--recursive"):
                pxadb.command_fs(arguments)
        client.put.assert_not_called()
        client.close.assert_called_once_with()


class PxaDbFileTransferTest(unittest.TestCase):
    class ScriptedClient:
        def __init__(self, responses: list[list[pxadb.Frame]]) -> None:
            self.responses = responses
            self.commands: list[str] = []
            self.device_info = "fs_sha256=1"

        def request(self, command: str,
                    timeout: float | None = None) -> list[pxadb.Frame]:
            del timeout
            self.commands.append(command)
            return self.responses.pop(0)

    @staticmethod
    def data_frame(offset: int, data: bytes, crc: int | None = None) -> pxadb.Frame:
        checksum = zlib.crc32(data) & 0xFFFFFFFF if crc is None else crc
        encoded = base64.b64encode(data).decode("ascii")
        return pxadb.Frame(1, "DATA", f"{offset}\t{checksum:08x}\t{encoded}")

    def client(self, responses: list[list[pxadb.Frame]]) -> pxadb.NormalFsClient:
        return pxadb.NormalFsClient(self.ScriptedClient(responses))  # type: ignore[arg-type]

    def test_windowed_download_resumes_at_first_gap(self) -> None:
        first = bytes(range(192))
        second = bytes((value + 64) % 256 for value in range(192))
        third = bytes(range(192))[::-1]
        client = self.client([
            [
                self.data_frame(0, first),
                self.data_frame(384, third),
                pxadb.Frame(1, "OK", "more"),
            ],
            [
                self.data_frame(192, second),
                self.data_frame(384, third),
                pxadb.Frame(1, "OK", "eof"),
            ],
        ])
        data = client._download_windowed("pxa-state/inbox/x", 576)
        self.assertEqual(bytes(data), first + second + third)
        encoded = pxadb.client_encode_path("pxa-state/inbox/x")
        self.assertEqual(client.client.commands,
                         [f"FSREAD {encoded} 0", f"FSREAD {encoded} 192"])

    def test_corrupted_chunk_crc_is_rejected(self) -> None:
        client = object.__new__(pxadb.NormalFsClient)
        output = bytearray()
        frame = self.data_frame(0, b"payload", crc=0xDEADBEEF)
        self.assertFalse(client._append_data_frame(frame, output))
        self.assertEqual(output, b"")

    def test_duplicate_only_windows_have_a_bounded_retry_budget(self) -> None:
        first = [self.data_frame(0, b"a"), pxadb.Frame(1, "OK", "more")]
        client = self.client([first] * 22)
        with self.assertRaisesRegex(pxadb.PxaDbError, "file read stalled"):
            client._download_windowed("file", 2)
        self.assertEqual(len(client.client.commands), 22)

    def test_premature_eof_is_not_a_successful_download(self) -> None:
        client = self.client([[self.data_frame(0, b"a"), pxadb.Frame(1, "OK", "eof")]])
        with self.assertRaisesRegex(pxadb.PxaDbError, "file size mismatch"):
            client._download_windowed("file", 2)

    def test_overlong_download_is_rejected(self) -> None:
        client = self.client([[self.data_frame(0, b"abc"), pxadb.Frame(1, "OK", "eof")]])
        with self.assertRaisesRegex(pxadb.PxaDbError, "file size mismatch"):
            client._download_windowed("file", 2)

    def test_empty_file_download_is_verified(self) -> None:
        sha = hashlib.sha256(b"").hexdigest()
        client = self.client([[pxadb.Frame(1, "OK", f"sha256={sha};bytes=0")],
                              [pxadb.Frame(2, "OK", "eof")]])
        with tempfile.TemporaryDirectory() as directory:
            target = pathlib.Path(directory) / "empty"
            client.get("file", target)
            self.assertEqual(target.read_bytes(), b"")

    def test_failed_hash_retries_preserve_existing_backup(self) -> None:
        sha = hashlib.sha256(b"good").hexdigest()
        bad = [self.data_frame(0, b"evil"), pxadb.Frame(1, "OK", "eof")]
        client = self.client([[pxadb.Frame(1, "OK", f"sha256={sha};bytes=4")], bad, bad, bad])
        with tempfile.TemporaryDirectory() as directory:
            target = pathlib.Path(directory) / "backup"
            target.write_bytes(b"original")
            with self.assertRaisesRegex(pxadb.PxaDbError, "checksum mismatch"):
                client.get("file", target)
            self.assertEqual(target.read_bytes(), b"original")

    def test_advertised_digest_failure_does_not_disable_verification(self) -> None:
        client = self.client([])
        client.client.request = mock.Mock(side_effect=pxadb.PxaDbError("timed out"))
        with self.assertRaisesRegex(pxadb.PxaDbError, "timed out"):
            client._expected_digest("file")

    def test_malformed_advertised_digest_is_rejected(self) -> None:
        for payload in ("", "sha256=bad;bytes=3", "sha256=" + "a" * 64,
                        "sha256=" + "a" * 64 + ";bytes=-1"):
            with self.subTest(payload=payload):
                client = self.client([[pxadb.Frame(1, "OK", payload)]])
                with self.assertRaisesRegex(pxadb.PxaDbError, "invalid file digest"):
                    client._expected_digest("file")

    def test_offset_tagged_frame_without_crc_is_accepted(self) -> None:
        client = object.__new__(pxadb.NormalFsClient)
        output = bytearray()
        frame = pxadb.Frame(1, "DATA", "0\t" + base64.b64encode(b"legacy").decode("ascii"))
        self.assertTrue(client._append_data_frame(frame, output))
        self.assertEqual(output, b"legacy")

    def test_bare_chunk_is_only_allowed_for_legacy_burst(self) -> None:
        client = object.__new__(pxadb.NormalFsClient)
        frame = pxadb.Frame(1, "DATA", base64.b64encode(b"legacy").decode("ascii"))
        output = bytearray()
        self.assertFalse(client._append_data_frame(frame, output))
        self.assertEqual(output, b"")
        self.assertTrue(
            client._append_data_frame(frame, output, require_offset=False)
        )
        self.assertEqual(output, b"legacy")

    def test_upload_reports_progress_through_callback(self) -> None:
        payload = b"abcdef"
        client = fake_client([
            encoded_frame(1, "READY", "6"),
            encoded_frame(2, "READY", "4"),
            encoded_frame(3, "READY", "2"),
            encoded_frame(4, "OK", ""),
        ])
        client.device_info = "max_chunk=2;fs_offset=1"
        updates: list[tuple[int, int]] = []
        stderr = io.StringIO()
        with tempfile.TemporaryDirectory() as directory:
            source = pathlib.Path(directory) / "payload.bin"
            source.write_bytes(payload)
            with contextlib.redirect_stderr(stderr):
                pxadb.NormalFsClient(client).put(
                    source, "pxa-state/inbox/payload.bin",
                    progress=lambda done, total: updates.append((done, total)),
                )
        self.assertEqual(updates[0], (2, 6))
        self.assertEqual(updates[-1], (6, 6))
        self.assertEqual(stderr.getvalue(), "")

    def test_download_reports_progress_through_callback(self) -> None:
        client = self.client([
            [
                self.data_frame(0, b"payload"),
                pxadb.Frame(1, "OK", "eof"),
            ],
        ])
        client.client.device_info = ""
        updates: list[tuple[int, int | None]] = []
        with tempfile.TemporaryDirectory() as directory:
            destination = pathlib.Path(directory) / "payload.bin"
            client.get("pxa-state/inbox/x", destination,
                       progress=lambda done, total: updates.append((done, total)))
            self.assertEqual(destination.read_bytes(), b"payload")
        self.assertEqual(updates, [(7, None)])

    def test_fs_unlock_requests_system_unlock(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "fs", "unlock", "--minutes", "5", "--port", "/dev/ttyACM0"
        ])
        client = mock.MagicMock()
        client.client.request.return_value = [
            pxadb.Frame(1, "OK", "system;seconds=300")
        ]
        with mock.patch.object(pxadb, "open_file_client", return_value=client):
            self.assertEqual(pxadb.command_fs(arguments), 0)
        client.client.request.assert_called_once_with("FSUNLOCK 5",
                                                      timeout=10.0)

    def test_fs_rmtree_uses_one_tree_command(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "fs", "rmtree", "system/pxa/builtin", "--port", "/dev/ttyACM0"
        ])
        client = mock.MagicMock()
        with mock.patch.object(pxadb, "open_file_client", return_value=client):
            self.assertEqual(pxadb.command_fs(arguments), 0)
        command = client.client.request.call_args.args[0]
        self.assertEqual(
            command,
            "FSRMTREE " + pxadb.client_encode_path("system/pxa/builtin"),
        )

    def test_fs_rmtree_reports_failure_but_install_cleanup_does_not(self) -> None:
        arguments = pxadb.build_parser().parse_args([
            "fs", "rmtree", "pxa-state/data", "--port", "/dev/ttyACM0"
        ])
        client = mock.MagicMock()
        client.client.request.side_effect = pxadb.PxaDbRejectedError("invalid_path")
        with mock.patch.object(pxadb, "open_file_client", return_value=client):
            with self.assertRaisesRegex(pxadb.PxaDbError, "invalid_path"):
                pxadb.command_fs(arguments)
        pxadb.fs_remove_tree(client, "pxa-state/inbox/a", 1.0)

        # Older firmware: the entry-by-entry fallback must report failures too.
        client.client.request.side_effect = pxadb.PxaDbRejectedError("unknown_command")
        client.list.return_value = [("F", 1, "a")]
        client.remove.side_effect = pxadb.PxaDbRejectedError("remove_failed")
        with self.assertRaisesRegex(pxadb.PxaDbError, "remove_failed"):
            pxadb.fs_remove_tree(client, "sdcard/a", 1.0, strict=True)
        pxadb.fs_remove_tree(client, "sdcard/a", 1.0)

    def test_parent_components_are_rejected_anywhere_in_a_path(self) -> None:
        for path in ("..", "../a", "a/../b", "a/.."):
            with self.subTest(path=path), self.assertRaises(pxadb.PxaDbError):
                pxadb.client_encode_path(path)
        self.assertEqual(base64.b64decode(pxadb.client_encode_path("/a/..b/c..")), b"a/..b/c..")

    def test_download_does_not_repeat_a_rejected_request(self) -> None:
        client = self.client([])
        with mock.patch.object(client, "_expected_digest", return_value=("0" * 64, 4)), \
                mock.patch.object(client, "_download_windowed",
                                  side_effect=pxadb.PxaDbRejectedError("file_open_failed")) as read:
            with self.assertRaisesRegex(pxadb.PxaDbError, "file_open_failed"):
                client.get("a", pathlib.Path("unused"))
        read.assert_called_once()

    def test_external_move_rejection_does_not_copy_or_delete(self) -> None:
        transport = mock.MagicMock()
        transport.request.side_effect = pxadb.PxaDbRejectedError("destination_exists")
        client = pxadb.NormalFsClient(transport)
        with self.assertRaisesRegex(pxadb.PxaDbRejectedError, "destination_exists"):
            client.move("sdcard/游戏.grp", "sdcard/PXA/media/data.grp")
        transport.request.assert_called_once_with(
            "FSMOVE " + pxadb.client_encode_path("sdcard/游戏.grp") + " " +
            pxadb.client_encode_path("sdcard/PXA/media/data.grp"), timeout=10.0)


if __name__ == "__main__":
    unittest.main()
