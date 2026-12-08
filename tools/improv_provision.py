#!/usr/bin/env python3
"""Provision Wi-Fi on the device over USB serial using the Improv protocol.

    python tools/improv_provision.py /dev/ttyUSB0 --info
    python tools/improv_provision.py /dev/ttyUSB0 --scan
    python tools/improv_provision.py /dev/ttyUSB0 --ssid MyNetwork   # asks for the password

Needs pyserial (included in the ESP-IDF Python environment).
"""

import argparse
import getpass
import sys
import time

import serial

HEADER = b"IMPROV"
VERSION = 1
TYPE_STATE, TYPE_ERROR, TYPE_RPC, TYPE_RESULT = 1, 2, 3, 4
CMD_WIFI, CMD_STATE, CMD_INFO, CMD_SCAN = 1, 2, 3, 4
STATES = {2: "ready", 3: "provisioning", 4: "provisioned"}
ERRORS = {0: "none", 1: "invalid RPC packet", 2: "unknown RPC command", 3: "unable to connect", 0xFF: "unknown"}


def packet(ptype: int, data: bytes) -> bytes:
    body = HEADER + bytes([VERSION, ptype, len(data)]) + data
    return body + bytes([sum(body) & 0xFF]) + b"\n"


def rpc(cmd: int, payload: bytes = b"") -> bytes:
    return packet(TYPE_RPC, bytes([cmd, len(payload)]) + payload)


def strings(data: bytes) -> list:
    out, i = [], 0
    while i < len(data):
        n = data[i]
        out.append(data[i + 1 : i + 1 + n].decode(errors="replace"))
        i += 1 + n
    return out


class Improv:
    def __init__(self, port: str):
        # Don't toggle DTR/RTS on open: that would reset the board.
        self.ser = serial.Serial()
        self.ser.port, self.ser.baudrate, self.ser.timeout = port, 115200, 0.1
        self.ser.dtr = self.ser.rts = False
        self.ser.open()
        self.buf = b""

    def packets(self, timeout: float):
        """Yield (type, data) for each valid Improv packet, skipping log output."""
        end = time.time() + timeout
        while time.time() < end:
            self.buf += self.ser.read(256)
            while True:
                i = self.buf.find(HEADER)
                if i < 0:
                    self.buf = self.buf[-(len(HEADER) - 1):]
                    break
                if len(self.buf) < i + 9:
                    self.buf = self.buf[i:]
                    break
                n = self.buf[i + 8]
                total = 9 + n + 1
                if len(self.buf) < i + total:
                    self.buf = self.buf[i:]
                    break
                pkt, self.buf = self.buf[i : i + total], self.buf[i + total :]
                if sum(pkt[:-1]) & 0xFF == pkt[-1]:
                    yield pkt[7], pkt[9 : 9 + n]

    def wait_ready(self, timeout: float = 8.0) -> bool:
        """Opening the port often resets the board: poll until Improv answers."""
        end = time.time() + timeout
        while time.time() < end:
            self.send(rpc(CMD_STATE))
            for ptype, _ in self.packets(1.0):
                if ptype == TYPE_STATE:
                    return True
        return False

    def send(self, data: bytes):
        self.ser.reset_input_buffer()
        self.buf = b""
        self.ser.write(data)

    def results(self, cmd: int, timeout: float):
        for ptype, data in self.packets(timeout):
            if ptype == TYPE_STATE:
                print(f"state: {STATES.get(data[0], data[0])}")
            elif ptype == TYPE_ERROR and data[0]:
                raise RuntimeError(ERRORS.get(data[0], data[0]))
            elif ptype == TYPE_RESULT and data[0] == cmd:
                yield strings(data[2 : 2 + data[1]])


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("port")
    ap.add_argument("--info", action="store_true", help="show device information")
    ap.add_argument("--scan", action="store_true", help="list Wi-Fi networks the device can see")
    ap.add_argument("--ssid", help="network to join")
    ap.add_argument("--password", help="network password (prompted if omitted)")
    args = ap.parse_args()

    dev = Improv(args.port)
    if not dev.wait_ready():
        print("No answer — is the firmware running and the port free?")
        return 1
    try:
        if args.info:
            dev.send(rpc(CMD_INFO))
            for name, version, chip, device in dev.results(CMD_INFO, 3):
                print(f"{name} {version} on {chip} ({device})")
                break

        if args.scan:
            dev.send(rpc(CMD_SCAN))
            for r in dev.results(CMD_SCAN, 15):
                if not r:
                    break
                print(f"{r[1]:>5} dBm  {'secured' if r[2] == 'YES' else 'open   '}  {r[0]}")

        if args.ssid:
            password = args.password if args.password is not None else getpass.getpass("Password: ")
            ssid_b, pass_b = args.ssid.encode(), password.encode()
            dev.send(rpc(CMD_WIFI, bytes([len(ssid_b)]) + ssid_b + bytes([len(pass_b)]) + pass_b))
            for urls in dev.results(CMD_WIFI, 30):
                print("Connected." + (f" Stream: {urls[0]}" if urls else ""))
                break
            else:
                print("No result within 30 s")
                return 1

        if not (args.info or args.scan or args.ssid):
            # Right after the port opens the board may still be rebooting and
            # reconnecting, so give it a few seconds to reach "provisioned".
            state, end = None, time.time() + 12
            while state != 4 and time.time() < end:
                dev.send(rpc(CMD_STATE))
                for ptype, data in dev.packets(1.5):
                    if ptype == TYPE_STATE:
                        state = data[0]
                    elif ptype == TYPE_RESULT and data[0] == CMD_STATE:
                        urls = strings(data[2 : 2 + data[1]])
                        if urls:
                            print(f"Stream: {urls[0]}")
                        break
            print(f"state: {STATES.get(state, 'no answer')}")
            if state != 4:
                print("Not connected. Set Wi-Fi with --ssid.")
    except RuntimeError as e:
        print(f"Device reported error: {e}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
