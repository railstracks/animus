#!/usr/bin/env python3
"""cortex_driver.py — #394 §4.3 shakedown driver for the cortex rig.

Hand-rolled WebSocket client (stdlib only; the rig has no websocket libs).
Connects to an Animus kernel instance's /ws/node endpoint with a node token,
registers with a cortex device declaration, then streams accelerometer
readings as cortex_reading frames.

Read-only on the sensor side: this driver never writes sensor config.
The accelerometer is configured externally (CTRL1) before it runs.
"""
import argparse
import base64
import fcntl
import hashlib
import json
import os
import socket
import struct
import sys
import threading
import time

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
I2C_SLAVE = 0x0703

# LSM303D sensitivity per datasheet Table 3 (mg/LSB), indexed by CTRL2 AFS bits
SENSITIVITY = {0: 0.061, 1: 0.122, 2: 0.183, 3: 0.244}


class SensorError(Exception):
    pass


class LSM303D:
    WHO_AM_I = 0x0F
    CTRL1 = 0x20    # AODR[7:4] | BDU[3] | AZEN/AYEN/AXEN[2:0]
    CTRL2 = 0x21    # AFS[6:5] accel full scale (00=+-2g)
    OUT = (0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D)  # X_L X_H Y_L Y_H Z_L Z_H

    def __init__(self, dev="/dev/i2c-1", addr=0x1E):
        self.fd = os.open(dev, os.O_RDWR)
        fcntl.ioctl(self.fd, I2C_SLAVE, addr)
        self.ctrl2 = self.reg(self.CTRL2)

    def reg(self, r):
        os.write(self.fd, bytes([r]))
        return os.read(self.fd, 1)[0]

    def check(self):
        who = self.reg(self.WHO_AM_I)
        if who != 0x49:
            raise SensorError("WHO_AM_I=0x%02x, expected 0x49" % who)
        return who

    def read_accel_mg(self):
        # BDU=1 (CTRL1 bit3): each L,H pair releases one complete sample.
        # Read L before H for every axis (OUT order above).
        vals = [self.reg(r) for r in self.OUT]

        def s16(lo, hi):
            v = lo | (hi << 8)
            return v - 0x10000 if v >= 0x8000 else v

        sens = SENSITIVITY[(self.ctrl2 >> 5) & 0x3]
        return (s16(vals[0], vals[1]) * sens,
                s16(vals[2], vals[3]) * sens,
                s16(vals[4], vals[5]) * sens)


class WSClient:
    def __init__(self, host, port, path, token):
        self.sock = socket.create_connection((host, port), timeout=15)
        self.sock.settimeout(300)
        self.send_lock = threading.Lock()
        key = base64.b64encode(os.urandom(16)).decode()
        req = ("GET %s HTTP/1.1\r\nHost: %s:%d\r\n"
               "Upgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n"
               "Authorization: Bearer %s\r\n\r\n" % (path, host, port, key, token))
        self.sock.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("closed during handshake")
            buf += chunk
        head, _, rest = buf.partition(b"\r\n\r\n")
        status = head.split(b"\r\n")[0].decode("latin-1")
        parts = status.split(" ")
        if len(parts) < 2 or parts[1] != "101":
            raise ConnectionError("handshake rejected: %s" % status)
        accept = None
        for line in head.split(b"\r\n")[1:]:
            if b":" not in line:
                continue
            k, v = line.split(b":", 1)
            if k.strip().lower() == b"sec-websocket-accept":
                accept = v.strip().decode("latin-1")
        expect = base64.b64encode(
            hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
        if accept != expect:
            raise ConnectionError("bad Sec-WebSocket-Accept")
        self.buf = rest

    def _recv(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_frame(self):
        h = self._recv(2)
        opcode = h[0] & 0x0F
        masked = h[1] & 0x80
        ln = h[1] & 0x7F
        if ln == 126:
            ln = struct.unpack(">H", self._recv(2))[0]
        elif ln == 127:
            ln = struct.unpack(">Q", self._recv(8))[0]
        mask = self._recv(4) if masked else None
        data = self._recv(ln)
        if mask:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        return opcode, data

    def send_frame(self, opcode, data):
        with self.send_lock:
            mask = os.urandom(4)
            n = len(data)
            if n < 126:
                hdr = struct.pack(">BB", 0x80 | opcode, 0x80 | n)
            elif n < 65536:
                hdr = struct.pack(">BBH", 0x80 | opcode, 0x80 | 126, n)
            else:
                hdr = struct.pack(">BBQ", 0x80 | opcode, 0x80 | 127, n)
            self.sock.sendall(hdr + mask +
                              bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def send_text(self, text):
        self.send_frame(0x1, text.encode())

    def send_pong(self, data):
        self.send_frame(0xA, data)

    def close(self):
        try:
            self.send_frame(0x8, b"")
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass


class Node:
    def __init__(self, host, port, token):
        self.ws = WSClient(host, port, "/ws/node", token)
        self.registered = threading.Event()
        self.register_ack = None
        self.stats = {"sent": 0, "tool_calls": 0, "errors": 0, "server_msgs": 0}
        self.stop = threading.Event()
        self.reader = threading.Thread(target=self._read_loop, daemon=True)
        self.reader.start()

    def _read_loop(self):
        try:
            while not self.stop.is_set():
                op, data = self.ws.recv_frame()
                if op == 0x9:      # ping
                    self.ws.send_pong(data)
                    continue
                if op == 0x8:      # close
                    print("[driver] server sent close frame", file=sys.stderr)
                    self.stop.set()
                    return
                if op != 0x1:
                    continue
                self.stats["server_msgs"] += 1
                try:
                    msg = json.loads(data.decode())
                except ValueError:
                    self.stats["errors"] += 1
                    print("[driver] non-JSON server frame", file=sys.stderr)
                    continue
                t = msg.get("type", "")
                if t == "registered":
                    self.register_ack = msg
                    self.registered.set()
                elif t == "tool_call":
                    self.stats["tool_calls"] += 1
                    reply = {"type": "tool_result",
                             "call_id": msg.get("call_id", ""),
                             "success": False,
                             "error": "node declares no tools"}
                    self.ws.send_text(json.dumps(reply))
                elif t == "error":
                    self.stats["errors"] += 1
                    print("[driver] server error frame: %s" % msg,
                          file=sys.stderr)
                else:
                    print("[driver] unhandled server frame type: %r" % t,
                          file=sys.stderr)
        except (ConnectionError, OSError) as e:
            if not self.stop.is_set():
                print("[driver] connection lost: %r" % e, file=sys.stderr)
            self.stop.set()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--token-file", required=True)
    ap.add_argument("--name", default="cortex-rig-tw394")
    ap.add_argument("--device", default="lsm303d")
    ap.add_argument("--rate", type=float, default=10.0)
    ap.add_argument("--duration", type=float, default=75.0)
    ap.add_argument("--i2c-dev", default="/dev/i2c-1")
    ap.add_argument("--i2c-addr", type=lambda s: int(s, 0), default=0x1E)
    ap.add_argument("--probe-device", default=None,
                    help="send one reading under this undeclared id first "
                         "(server logs an auto-register line)")
    args = ap.parse_args()

    with open(args.token_file) as f:
        token = f.read().strip()
    if not token:
        print("[driver] empty token file", file=sys.stderr)
        return 2

    sensor = LSM303D(args.i2c_dev, args.i2c_addr)
    who = sensor.check()
    ctrl1 = sensor.reg(LSM303D.CTRL1)
    afs = (sensor.ctrl2 >> 5) & 0x3
    print("[driver] sensor WHO_AM_I=0x%02x CTRL1=0x%02x CTRL2=0x%02x "
          "(AFS=%d -> %.3f mg/LSB)"
          % (who, ctrl1, sensor.ctrl2, afs, SENSITIVITY[afs]))
    if (ctrl1 >> 4) == 0:
        print("[driver] WARNING: AODR=0000 (power-down) — outputs frozen; "
              "CTRL1 must be configured externally (i2cset)", file=sys.stderr)

    node = Node(args.host, args.port, token)
    reg = {"type": "register", "name": args.name, "tools": [],
           "hostname": socket.gethostname(),
           "os": "Raspberry Pi OS Lite 64-bit (cortex shakedown driver)",
           "capabilities": [],
           "devices": [{
               "id": args.device,
               "rate_hz": args.rate,
               "stale_after_ms": 2000,
               "observables": [
                   {"name": "accel_x_mg", "unit": "mg"},
                   {"name": "accel_y_mg", "unit": "mg"},
                   {"name": "accel_z_mg", "unit": "mg"},
               ],
           }]}
    node.ws.send_text(json.dumps(reg))
    if not node.registered.wait(10):
        print("[driver] no 'registered' ack within 10s", file=sys.stderr)
        node.stop.set()
        return 3
    print("[driver] registered as %r (ack: %s)"
          % (args.name, json.dumps(node.register_ack)))

    seq = 0
    period = 1.0 / args.rate
    t_end = time.monotonic() + args.duration
    last_hb = time.time()
    t0 = time.time()

    if args.probe_device:
        x, y, z = sensor.read_accel_mg()
        probe = {"type": "cortex_reading", "device": args.probe_device,
                 "seq": seq, "timestamp": int(time.time() * 1000),
                 "values": {"accel_x_mg": round(x, 3),
                            "accel_y_mg": round(y, 3),
                            "accel_z_mg": round(z, 3)}}
        node.ws.send_text(json.dumps(probe))
        node.stats["sent"] += 1
        print("[driver] probe reading sent for undeclared device %r"
              % args.probe_device)

    while time.monotonic() < t_end and not node.stop.is_set():
        target = time.monotonic() + period
        x, y, z = sensor.read_accel_mg()
        seq += 1
        frame = {"type": "cortex_reading", "device": args.device, "seq": seq,
                 "timestamp": int(time.time() * 1000),
                 "values": {"accel_x_mg": round(x, 3),
                            "accel_y_mg": round(y, 3),
                            "accel_z_mg": round(z, 3)}}
        try:
            node.ws.send_text(json.dumps(frame))
            node.stats["sent"] += 1
        except OSError as e:
            node.stats["errors"] += 1
            print("[driver] send failed: %r" % e, file=sys.stderr)
            break
        now = time.time()
        if now - last_hb > 15:
            node.ws.send_text(json.dumps({"type": "heartbeat"}))
            last_hb = now
            print("[driver] t=%4.1fs sent=%d errors=%d tool_calls=%d "
                  "last=(%.1f, %.1f, %.1f) mg"
                  % (now - t0, node.stats["sent"], node.stats["errors"],
                     node.stats["tool_calls"], x, y, z))
        delay = target - time.monotonic()
        if delay > 0:
            time.sleep(delay)

    node.stop.set()
    print("[driver] done: seq=%d sent=%d errors=%d tool_calls=%d "
          "server_msgs=%d elapsed=%.1fs"
          % (seq, node.stats["sent"], node.stats["errors"],
             node.stats["tool_calls"], node.stats["server_msgs"],
             time.time() - t0))
    node.ws.close()
    return 0 if node.stats["errors"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
