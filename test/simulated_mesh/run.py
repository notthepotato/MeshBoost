#!/usr/bin/env python3
"""Runs whole MeshBoost nodes (the Linux build with its simulated radio) and messages between them as an app would.

Usage: test/simulated_mesh/run.py <meshtasticd> <stock image> [test name...]
Needs docker and `pip install meshtastic`.

Nodes a and c run the given MeshBoost binary. Node b, which a writes to, runs an official Meshtastic release from
a docker image such as meshtastic/meshtasticd:2.7.26, so every message also proves that the two work together.

Each node has one app connected over TCP. The simulated radio hands every transmission to that app as a
SIMULATOR_APP packet; Air carries it to the other nodes, so a test can put nodes out of range of each other.
"""

import json
import os
import random
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback

from meshtastic.protobuf import admin_pb2, config_pb2, mesh_pb2, portnums_pb2
from meshtastic.tcp_interface import TCPInterface

BROADCAST = 0xFFFFFFFF
MESHBOOST_PORT = 300
TEXT = portnums_pb2.PortNum.TEXT_MESSAGE_APP
ROUTING = portnums_pb2.PortNum.ROUTING_APP
SIMULATOR = portnums_pb2.PortNum.SIMULATOR_APP


def wait_for(what, check, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(0.1)
    raise AssertionError(f"timed out after {timeout} s waiting for {what}, last saw {result}")


class Air:
    """Carries transmissions between the nodes that are in range of each other."""

    def __init__(self):
        self.nodes = []
        self.isolated = set()  # names of nodes out of everyone's range
        self.loss = 0.0  # share of receptions that fail
        self.random = random.Random(1)

    def isolate(self, node):
        self.isolated.add(node.name)

    def join(self, node):
        self.isolated.discard(node.name)

    def carry(self, sender, packet):
        for node in list(self.nodes):
            if node is sender or {sender.name, node.name} & self.isolated:
                continue
            if self.random.random() < self.loss:
                continue
            copy = mesh_pb2.MeshPacket()
            copy.CopyFrom(packet)
            copy.rx_snr = 6.0
            copy.rx_rssi = -80
            copy.ClearField("rx_time")
            node.send(copy)


def in_docker(image, home):
    """The command line up to and including meshtasticd, for a node that keeps its files in `home`."""
    user = f"{os.getuid()}:{os.getgid()}"
    options = ["--rm", "--init", "--network", "host", "--user", user, "-v", f"{home}:{home}", "-w", home, "-e", f"HOME={home}"]
    return ["docker", "run", *options, image, "meshtasticd"]


class Node:
    def __init__(self, command, air, name, port, home):
        self.command, self.air, self.name, self.port, self.home = command, air, name, port, home
        self.packets = []  # what the app received, without the simulated radio's own traffic
        self.num = 0
        self.region = 0
        self.owner = ""
        self.last_text = 0
        self.process = self.sock = None
        self.log = open(os.path.join(home, "node.log"), "ab")
        air.nodes.append(self)

    def start(self):
        self.process = subprocess.Popen(
            [*self.command, "-s", "-p", str(self.port), "-h", f"02:00:00:00:{self.port >> 8:02x}:{self.port & 255:02x}"],
            env={**os.environ, "HOME": self.home, "ASAN_OPTIONS": "detect_leaks=0"},
            cwd=self.home,
            stdout=self.log,
            stderr=subprocess.STDOUT,
        )
        self.connect()

    def stop(self):
        self.disconnect()
        if not self.process:
            return
        process, self.process = self.process, None
        crashed = process.poll()
        if crashed is None:
            process.send_signal(signal.SIGTERM)
            try:
                process.wait(10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        with open(self.log.name, errors="replace") as log:
            _, error, report = log.read().partition("ERROR: AddressSanitizer")
        assert crashed is None and not error, f"{self.name} crashed (exit code {crashed}){error}{report[:8000]}"

    def connect(self):
        def attempt():
            assert self.process.poll() is None, f"{self.name} exited with {self.process.returncode}"
            try:
                return socket.create_connection(("127.0.0.1", self.port), timeout=2)
            except OSError:
                return None

        self.sock = wait_for(f"{self.name} to accept an app", attempt, 60)
        self.sock.settimeout(None)
        self.configured = threading.Event()
        threading.Thread(target=self._read, args=(self.sock,), daemon=True).start()
        self._write(mesh_pb2.ToRadio(want_config_id=42))
        if not self.configured.wait(60):
            raise AssertionError(f"{self.name} never finished its config download")

    def disconnect(self):
        if self.sock:
            sock, self.sock = self.sock, None
            sock.shutdown(socket.SHUT_RDWR)
            sock.close()

    def _write(self, to_radio):
        data = to_radio.SerializeToString()
        sock = self.sock
        if sock:
            try:
                sock.sendall(b"\x94\xc3" + struct.pack(">H", len(data)) + data)
            except OSError:
                pass

    def _read(self, sock):
        stream = sock.makefile("rb")
        try:
            while True:
                header = stream.read(4)
                if len(header) < 4:
                    return
                assert header[:2] == b"\x94\xc3", f"{self.name}: broken framing {header!r}"
                self._handle(mesh_pb2.FromRadio.FromString(stream.read(struct.unpack(">H", header[2:])[0])))
        except (OSError, ValueError):
            return

    def _handle(self, msg):
        if msg.HasField("my_info"):
            self.num = msg.my_info.my_node_num
        elif msg.HasField("config"):
            if msg.config.HasField("lora"):
                self.region = msg.config.lora.region
        elif msg.HasField("node_info") and msg.node_info.num == self.num:
            self.owner = msg.node_info.user.long_name
        elif msg.config_complete_id == 42:
            self.configured.set()
        elif msg.HasField("packet"):
            if msg.packet.decoded.portnum == SIMULATOR:
                self.air.carry(self, msg.packet)
            else:
                self.packets.append(msg.packet)

    def send(self, packet):
        self._write(mesh_pb2.ToRadio(packet=packet))

    def send_data(self, to, portnum, payload, **fields):
        packet = mesh_pb2.MeshPacket(to=to, id=int.from_bytes(os.urandom(4), "little") | 1, hop_limit=3, **fields)
        packet.decoded.portnum = portnum
        packet.decoded.payload = payload
        self.send(packet)
        return packet.id

    def admin(self, message):
        self.send_data(self.num, portnums_pb2.PortNum.ADMIN_APP, message.SerializeToString())

    def say(self, to, text):
        # The firmware refuses an app's texts that come less than 2 s apart.
        time.sleep(max(0, self.last_text + 2.5 - time.monotonic()))
        self.last_text = time.monotonic()
        return self.send_data(to, TEXT, text.encode(), want_ack=to != BROADCAST)

    def texts(self):
        return [p.decoded.payload.decode() for p in self.packets if p.decoded.portnum == TEXT]

    def receipts(self, packet_id):
        """(who it came from, routing error) of each ACK or NAK for a message this app sent"""
        found = []
        for p in self.packets:
            if p.decoded.portnum == ROUTING and p.decoded.request_id == packet_id:
                found.append((getattr(p, "from"), mesh_pb2.Routing.FromString(p.decoded.payload).error_reason))
        return found

    def meshboost(self, command):
        request = self.send_data(self.num, MESHBOOST_PORT, command.encode())
        reply = wait_for(
            f"a reply to '{command}'",
            lambda: next((p for p in self.packets if p.decoded.portnum == MESHBOOST_PORT and p.decoded.request_id == request), None),
            10,
        )
        return json.loads(reply.decoded.payload)

    def set_region(self):
        lora = config_pb2.Config.LoRaConfig(
            use_preset=True,
            modem_preset=config_pb2.Config.LoRaConfig.ModemPreset.SHORT_FAST,
            region=config_pb2.Config.LoRaConfig.RegionCode.US,
            hop_limit=3,
            tx_enabled=True,
        )
        self.admin(admin_pb2.AdminMessage(set_config=config_pb2.Config(lora=lora)))
        time.sleep(3)
        self.stop()
        self.start()  # its node number follows from the key it has just made


def delivered(node, packet_id, dest):
    return lambda: (dest.num, mesh_pb2.Routing.Error.NONE) in node.receipts(packet_id)


def outbox_holds(node, count):
    return lambda: node.meshboost("status")["ob"] == [1, count]


def failed(node, packet_id):
    return lambda: (node.num, mesh_pb2.Routing.Error.MAX_RETRANSMIT) in node.receipts(packet_id)


def test_official_client_connects(a, b, c, air):
    a.disconnect()
    client = TCPInterface("127.0.0.1", portNumber=a.port, timeout=60)
    try:
        assert client.myInfo.my_node_num == a.num
        assert client.localNode.localConfig.lora.region == config_pb2.Config.LoRaConfig.RegionCode.US
        time.sleep(1)  # let its first heartbeat out
    finally:
        client.close()
        a.connect()


def test_status_channel_answers(a, b, c, air):
    status = a.meshboost("status")
    assert status["ok"] == 1 and status["ob"] == [1, 0], status
    assert a.meshboost("nonsense")["ok"] == 0


def test_settings_from_the_stock_release_survive_the_upgrade(a, b, c, air):
    home = tempfile.mkdtemp(prefix="upgrade-", dir=os.path.dirname(a.home))
    node = Node(in_docker(sys.argv[2], home), Air(), "upgraded", 4510, home)
    node.start()
    try:
        node.set_region()
        owner = mesh_pb2.User(long_name="Kept Name", short_name="KEPT")
        node.admin(admin_pb2.AdminMessage(set_owner=owner))
        time.sleep(5)
        node.stop()
        node.command = a.command
        numbers = set()
        for _ in range(2):  # the first start migrates the files, the second reads what it wrote
            node.start()
            assert node.region == config_pb2.Config.LoRaConfig.RegionCode.US, node.region
            assert node.owner == "Kept Name", node.owner
            numbers.add(node.num)
            assert node.meshboost("status")["ok"] == 1
            node.stop()
        assert len(numbers) == 1, numbers  # not the old number: 2.8 derives it from the public key
    except Exception:
        print_log(node, 0)
        raise
    finally:
        node.stop()


def test_message_is_delivered(a, b, c, air):
    sent = a.say(b.num, "hello there")
    wait_for("the message", lambda: "hello there" in b.texts(), 30)
    wait_for("its receipt", delivered(a, sent, b), 30)


def test_held_messages_arrive_in_order_when_the_node_is_back(a, b, c, air):
    air.isolate(b)
    texts = ["are you around?", "call me", "bring the radio"]
    sent = [a.say(b.num, text) for text in texts]
    for packet_id in sent:
        # c is still in range and relays, so a hears its message repeated and reports no failure.
        wait_for("the send to end", lambda: a.receipts(packet_id), 60)
    air.join(b)
    b.say(BROADCAST, "back in range")
    wait_for("the first held message", lambda: texts[0] in b.texts(), 400)
    wait_for("the rest to follow", lambda: set(texts) <= set(b.texts()), 45)
    for packet_id in sent:
        wait_for("its receipt", delivered(a, packet_id, b), 30)
    wait_for("the outbox to empty", outbox_holds(a, 0), 10)
    time.sleep(10)
    assert [t for t in b.texts() if t in texts] == texts, b.texts()


def test_held_message_survives_a_restart(a, b, c, air):
    air.isolate(a)
    sent = a.say(b.num, "read this tomorrow")
    wait_for("the send to fail", failed(a, sent), 60)
    wait_for("the outbox to hold it", outbox_holds(a, 1), 10)
    assert a.meshboost("outbox list")["obl"][0][0] == b.num
    time.sleep(35)  # it is written to flash at most every 30 s
    a.stop()
    a.packets.clear()
    a.start()
    assert outbox_holds(a, 1)()
    air.join(a)
    b.say(BROADCAST, "back again")
    wait_for("the held message", lambda: "read this tomorrow" in b.texts(), 120)
    wait_for("its receipt", delivered(a, sent, b), 30)
    time.sleep(10)
    assert b.texts().count("read this tomorrow") == 1, b.texts()


def exchange(a, b, air, label, count):
    """a writes to b while b says something once a minute. Returns the messages that never arrived."""
    texts = [f"{label} {i}" for i in range(count)]
    ids = {}
    started = spoke = time.monotonic()
    while time.monotonic() - started < 900:
        if len(ids) < count:
            text = texts[len(ids)]
            ids[text] = a.say(b.num, text)
            time.sleep(4)
        if time.monotonic() - spoke > 60:
            spoke = time.monotonic()
            b.say(BROADCAST, "still here")
        if len(ids) == count and all(delivered(a, packet_id, b)() for packet_id in ids.values()):
            break
        time.sleep(1)
    got = [t for t in b.texts() if t in ids]
    confirmed = [t for t in texts if delivered(a, ids[t], b)()]
    lost = [t for t in texts if t not in got]
    doubled = sorted({t for t in got if got.count(t) > 1})
    print(f"{label}: {count} sent, {count - len(lost)} arrived, {len(confirmed)} confirmed, {len(doubled)} doubled, "
          f"{time.monotonic() - started:.0f} s; lost {lost}, doubled {doubled}, order {[t.split()[-1] for t in got]}", flush=True)
    assert not set(confirmed) & set(lost), "confirmed without having arrived"
    return lost


def test_messages_get_through_a_lossy_link(a, b, c, air):
    air.loss = 0.35
    try:
        lost = exchange(a, b, air, "lossy", 25)
    finally:
        air.loss = 0
    assert len(lost) <= 1, lost  # which packets get lost depends on timing, so leave room for bad luck


TESTS = [
    test_official_client_connects,
    test_status_channel_answers,
    test_settings_from_the_stock_release_survive_the_upgrade,
    test_message_is_delivered,
    test_held_message_survives_a_restart,
    test_held_messages_arrive_in_order_when_the_node_is_back,
    test_messages_get_through_a_lossy_link,
]


def print_log(node, start):
    with open(node.log.name, "rb") as log:
        log.seek(start)
        lines = log.read().decode(errors="replace").splitlines()
    print(f"--- node {node.name}")
    print("\n".join(line for line in lines if "Send config" not in line and "Send module config" not in line), flush=True)


def main():
    meshboost, stock = os.path.abspath(sys.argv[1]), sys.argv[2]
    wanted = sys.argv[3:]
    air = Air()
    root = tempfile.mkdtemp(prefix="simulated-mesh-")
    print("node logs are under", root)
    nodes = []
    failures = 0
    try:
        for i, name in enumerate(("a", "b", "c")):
            home = os.path.join(root, name)
            os.mkdir(home)
            command = in_docker(stock, home) if name == "b" else [meshboost]
            node = Node(command, air, name, 4501 + i, home)
            nodes.append(node)
            node.start()
            node.set_region()
        # Each must know the others' keys before they can send direct messages.
        for node in nodes:
            node.say(BROADCAST, f"hello from {node.name}")
            for other in nodes:
                if other is not node:
                    wait_for("the greeting", lambda: f"hello from {node.name}" in other.texts(), 60)
        time.sleep(20)
        for test in [globals()[name] for name in wanted] or TESTS:
            started = time.monotonic()
            marks = [os.path.getsize(node.log.name) for node in nodes]
            try:
                test(*nodes, air)
                print(f"PASS {test.__name__} ({time.monotonic() - started:.0f} s)", flush=True)
            except Exception:
                failures += 1
                print(f"FAIL {test.__name__}", flush=True)
                traceback.print_exc(file=sys.stdout)
                for node, mark in zip(nodes, marks):
                    print_log(node, mark)
            finally:
                air.isolated.clear()
    finally:
        for node in nodes:
            node.stop()
        if sys.exc_info()[0]:
            for node in nodes:
                print_log(node, 0)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
