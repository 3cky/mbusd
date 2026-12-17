#!/usr/bin/env python3
"""Regression tests for TTY response offset and length bounds (stdlib only)"""
import os
import pty
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time
import tty
import unittest


MBUSD_BINARY = None


def crc(data):
    value = 0xffff
    for byte in data:
        value ^= byte
        for _ in range(8):
            value = (value >> 1) ^ (0xa001 if value & 1 else 0)
    return data + struct.pack('<H', value)


def recv_exact(sock, count):
    data = b''
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise AssertionError('Gateway closed TCP connection')
        data += chunk
    return data


class TestRxBounds(unittest.TestCase):
    def run_exchange(self, exchanges):
        """Run one or more (tcp_pdu, rtu_reply, expected_pdu) exchanges"""
        master, slave = pty.openpty()
        tty.setraw(master)
        with socket.socket() as port_socket:
            port_socket.bind(('127.0.0.1', 0))
            port = port_socket.getsockname()[1]
        try:
            with tempfile.TemporaryDirectory(prefix='mbusd-rx-bounds-') as directory:
                config = directory + '/mbusd.conf'
                with open(config, 'w') as cfg_file:
                    cfg_file.write(
                        f'device = {os.ttyname(slave)}\n'
                        'speed = 19200\n'
                        'mode = 8N1\n'
                        'address = 127.0.0.1\n'
                        f'port = {port}\n'
                        'loglevel = 5\n'
                        'retries = 0\n'
                        'pause = 10\n'
                        'wait = 200\n'
                        'timeout = 5\n'
                    )
                with open(directory + '/log', 'w+') as log:
                    process = subprocess.Popen(
                        [MBUSD_BINARY, '-d', '-L', '-', '-c', config],
                        stdout=log,
                        stderr=log,
                    )
                    try:
                        deadline = time.monotonic() + 3
                        while True:
                            try:
                                client = socket.create_connection(
                                    ('127.0.0.1', port), timeout=1
                                )
                                break
                            except OSError:
                                if process.poll() is not None or time.monotonic() >= deadline:
                                    raise AssertionError('Gateway did not start')
                                time.sleep(0.02)
                        with client:
                            client.settimeout(3)
                            for tid, (request, rtu_reply, expected) in enumerate(exchanges, 1):
                                client.sendall(
                                    struct.pack('>HHH', tid, 0, len(request)) + request
                                )
                                actual = b''
                                req_deadline = time.monotonic() + 2
                                while len(actual) < len(request) + 2:
                                    remaining = max(0, req_deadline - time.monotonic())
                                    ready, _, _ = select.select([master], [], [], remaining)
                                    self.assertTrue(ready, 'No RTU request received')
                                    actual += os.read(master, 512)
                                self.assertEqual(actual, crc(request))
                                if rtu_reply:
                                    os.write(master, rtu_reply)
                                header = recv_exact(client, 6)
                                resp_tid, proto, length = struct.unpack('>HHH', header)
                                self.assertEqual((resp_tid, proto), (tid, 0))
                                self.assertGreaterEqual(length, 2)
                                self.assertLessEqual(length, 254)
                                response = recv_exact(client, length)
                                self.assertEqual(response, expected)
                        self.assertIsNone(process.poll(), 'Gateway exited unexpectedly')
                    except Exception:
                        log.flush()
                        log.seek(0)
                        print(log.read(), file=sys.stderr)
                        raise
                    finally:
                        if process.poll() is None:
                            process.terminate()
                            try:
                                process.wait(timeout=3)
                            except subprocess.TimeoutExpired:
                                process.kill()
                                process.wait()
        finally:
            os.close(master)
            os.close(slave)

    def test_fc3_oversized_response_with_late_offset(self):
        # Reported v0.5.3 PoC: FC3 for 126 registers with 262-byte reply
        # matching (unit, fc) at offset 254
        health_req = b'\x01\x03\x00\x00\x00\x01'
        health_resp = b'\x01\x03\x02\x12\x34'
        self.run_exchange([
            (
                b'\x01\x03\x00\x00\x00\x7e',
                b'\x00' * 254 + b'\x01\x03' + b'\x00' * 6,
                b'\x01\x83\x04',
            ),
            (health_req, crc(health_resp), health_resp),
        ])

    def test_high_bit_fc_with_offset_tty_proc_path(self):
        # FC >= 0x80 with rxoffset > MB_ERR_LEN filling the 256-byte rxbuf
        # enters TTY_PROC immediately and must not underflow ptrbuf - rxoffset
        health_req = b'\x01\x03\x00\x00\x00\x01'
        health_resp = b'\x01\x03\x02\xab\xcd'
        self.run_exchange([
            (
                b'\x01\x83\x00\x00\x00\x01',
                b'\x00' * 6 + b'\x01\x83' + b'\x00' * 248,
                b'\x01\x83\x04',
            ),
            (health_req, crc(health_resp), health_resp),
        ])

    def test_high_bit_fc_with_offset_timeout_path(self):
        # FC >= 0x80 with rxoffset > MB_ERR_LEN on response timeout path
        # must not underflow ptrbuf - rxoffset
        health_req = b'\x01\x03\x00\x00\x00\x01'
        health_resp = b'\x01\x03\x02\xab\xcd'
        self.run_exchange([
            (
                b'\x01\x83\x00\x00\x00\x01',
                b'\x00' * 6 + b'\x01\x83\x00',
                b'\x01\x83\x04',
            ),
            (health_req, crc(health_resp), health_resp),
        ])

    def test_high_bit_fc_valid_response_with_offset(self):
        # Valid >5-byte reply to FC >= 0x80 after leading noise must not be
        # truncated as an exception response
        resp = b'\x01\x83\x02\xde\xad'
        self.run_exchange([
            (
                b'\x01\x83\x00\x00\x00\x01',
                b'\x00' * 6 + crc(resp),
                resp,
            ),
        ])

    def test_short_frame_after_offset_with_zero_crc(self):
        # 2 noise bytes + 3-byte slice whose CRC16 is 0x0000:
        # ptrbuf (5) >= MB_MIN_LEN, but ptrbuf - rxoffset (3) < MB_MIN_LEN
        short_frame = crc(b'\x01')
        self.assertEqual(len(short_frame), 3)
        fc = short_frame[1]
        self.run_exchange([
            (
                bytes([1, fc, 0, 0, 0, 1]),
                b'\x00\x00' + short_frame,
                bytes([1, fc | 0x80, 4]),
            ),
        ])

    def test_exception_response_with_trailing_bytes(self):
        # Normal exception response with extra trailing bytes must still clamp
        # to MB_ERR_LEN and succeed
        exc = b'\x01\x83\x02'
        self.run_exchange([
            (
                b'\x01\x03\x00\x00\x00\x02',
                crc(exc) + b'\xff\xff',
                exc,
            ),
        ])

    def test_valid_response_after_leading_noise(self):
        # Normal response preceded by leading noise bytes within the initial
        # rxlen window must still sync and return the payload
        resp = b'\x01\x03\x04\x11\x22\x33\x44'
        self.run_exchange([
            (
                b'\x01\x03\x00\x00\x00\x02',
                b'\x00' * 3 + crc(resp),
                resp,
            ),
        ])


if __name__ == '__main__':
    if len(sys.argv) != 2 or not os.path.isfile(sys.argv[1]):
        print(f'usage: {sys.argv[0]} <mbusd_binary_path>', file=sys.stderr)
        sys.exit(1)
    MBUSD_BINARY = sys.argv[1]
    unittest.main(verbosity=2, argv=[sys.argv[0]])
