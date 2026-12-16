"""End-to-end test of the multiplayer server protocol, with fake clients.

Usage: start the server, then run  python server/test_server.py [host] [port]
Exits with code 0 when every check passes.
"""
import socket
import struct
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 7171
VERSION = 1

C2S_LOGIN, C2S_STATE, C2S_HIT = 0x01, 0x02, 0x03
S2C_WELCOME, S2C_LOGIN_ERROR, S2C_JOIN, S2C_LEAVE, S2C_STATE, S2C_DAMAGE = 0x81, 0x82, 0x83, 0x84, 0x85, 0x86


def packet(opcode, payload=b""):
    body = bytes([opcode]) + payload
    return struct.pack("<H", len(body)) + body


def state_payload(map_key, x, y, sword=1, health=24):
    body_gfx = [0x8000 + i * 0x40 for i in range(6)]
    oam = [(-4, -8, 0x00, 0x2E, 1), (-4, 0, 0x02, 0x2E, 1)]
    p = struct.pack("<HHHBBB", map_key, x, y, 2, sword, health)
    p += struct.pack("<6H", *body_gfx)
    p += bytes([len(oam)])
    for dx, dy, tile, attr, big in oam:
        p += struct.pack("<bbBBB", dx, dy, tile, attr, big)
    return p


class Client:
    def __init__(self, name):
        self.sock = socket.create_connection((HOST, PORT), timeout=2)
        self.buf = b""
        enc = name.encode()
        self.sock.sendall(packet(C2S_LOGIN, bytes([VERSION, len(enc)]) + enc))

    def send(self, opcode, payload=b""):
        self.sock.sendall(packet(opcode, payload))

    def recv(self, timeout=1.0):
        """Returns the next (opcode, payload), or None on timeout."""
        deadline = time.time() + timeout
        while True:
            if len(self.buf) >= 2:
                (size,) = struct.unpack_from("<H", self.buf)
                if len(self.buf) >= 2 + size:
                    body, self.buf = self.buf[2:2 + size], self.buf[2 + size:]
                    return body[0], body[1:]
            remaining = deadline - time.time()
            if remaining <= 0:
                return None
            self.sock.settimeout(remaining)
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                return None
            if not data:
                return ("closed", b"")
            self.buf += data

    def expect(self, opcode, timeout=1.0):
        while True:
            msg = self.recv(timeout)
            if msg is None:
                raise AssertionError(f"timed out waiting for opcode 0x{opcode:02x}")
            if msg[0] == opcode:
                return msg[1]

    def expect_nothing(self, opcode, timeout=0.4):
        while True:
            msg = self.recv(timeout)
            if msg is None:
                return
            if msg[0] == opcode:
                raise AssertionError(f"unexpected opcode 0x{opcode:02x}")

    def close(self):
        self.sock.close()


def check(name, fn):
    fn()
    print(f"ok   {name}")


def main():
    a = Client("Alice")
    (a_id,) = struct.unpack("<H", a.expect(S2C_WELCOME))
    b = Client("Bob")
    (b_id,) = struct.unpack("<H", b.expect(S2C_WELCOME))

    def join_is_announced():
        payload = a.expect(S2C_JOIN)
        (pid,) = struct.unpack_from("<H", payload)
        assert pid == b_id and payload[3:].decode() == "Bob", payload
        payload = b.expect(S2C_JOIN)
        assert struct.unpack_from("<H", payload)[0] == a_id

    def duplicate_name_refused():
        c = Client("alice")
        c.expect(S2C_LOGIN_ERROR)
        c.close()

    def invalid_name_refused():
        c = Client("bad;name")
        c.expect(S2C_LOGIN_ERROR)
        c.close()

    def state_is_relayed():
        a.send(C2S_STATE, state_payload(0x1000, 1000, 2000))
        payload = b.expect(S2C_STATE)
        pid, map_key, x, y = struct.unpack_from("<HHHH", payload)
        assert (pid, map_key, x, y) == (a_id, 0x1000, 1000, 2000), payload
        b.send(C2S_STATE, state_payload(0x1000, 1010, 2005))
        a.expect(S2C_STATE)

    def hit_in_range_damages_target():
        a.send(C2S_HIT, struct.pack("<H", b_id))
        payload = b.expect(S2C_DAMAGE)
        target, attacker, amount, ax, ay = struct.unpack("<HHBHH", payload)
        assert (target, attacker, amount, ax, ay) == (b_id, a_id, 4, 1000, 2000), payload

    def hit_cooldown_enforced():
        a.send(C2S_HIT, struct.pack("<H", b_id))
        b.expect_nothing(S2C_DAMAGE)

    def hit_out_of_range_ignored():
        time.sleep(0.35)
        b.send(C2S_STATE, state_payload(0x1000, 1500, 2005))
        a.expect(S2C_STATE)
        a.send(C2S_HIT, struct.pack("<H", b_id))
        b.expect_nothing(S2C_DAMAGE)

    def hit_on_other_map_ignored():
        time.sleep(0.35)
        b.send(C2S_STATE, state_payload(0x2012, 1010, 2005))
        a.expect(S2C_STATE)
        a.send(C2S_HIT, struct.pack("<H", b_id))
        b.expect_nothing(S2C_DAMAGE)

    def hit_without_sword_ignored():
        time.sleep(0.35)
        b.send(C2S_STATE, state_payload(0x1000, 1010, 2005))
        a.expect(S2C_STATE)
        a.send(C2S_STATE, state_payload(0x1000, 1000, 2000, sword=0))
        b.expect(S2C_STATE)
        a.send(C2S_HIT, struct.pack("<H", b_id))
        b.expect_nothing(S2C_DAMAGE)

    def leave_is_announced():
        b.close()
        payload = a.expect(S2C_LEAVE)
        assert struct.unpack("<H", payload)[0] == b_id

    check("join is announced to both players", join_is_announced)
    check("duplicate name is refused", duplicate_name_refused)
    check("invalid name is refused", invalid_name_refused)
    check("state is relayed to the other player", state_is_relayed)
    check("hit in range damages the target", hit_in_range_damages_target)
    check("hit cooldown is enforced", hit_cooldown_enforced)
    check("hit out of range is ignored", hit_out_of_range_ignored)
    check("hit on another map is ignored", hit_on_other_map_ignored)
    check("hit without a sword is ignored", hit_without_sword_ignored)
    check("leave is announced", leave_is_announced)
    a.close()
    print("all server checks passed")


if __name__ == "__main__":
    main()
