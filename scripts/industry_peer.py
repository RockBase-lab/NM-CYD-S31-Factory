"""Fixture peer for the NM-CYD-S31 industrial factory firmware."""

import argparse
import errno
import re
import select
import socket
import struct
import threading
import time
from datetime import datetime


ETH_PORT = 8080
ETH_BYTES = 2 * 1024 * 1024
ETH_HELLO = b"NM-S31-ETH/1\n"
UDP_HELLO = b"NM-S31-UDP/1\n"
UDP_PORT = 8081
UDP_PACKET_SIZE = 1400
UDP_RATES = (9, 90, 300)
UDP_HEADER = struct.Struct("!II")
UDP_REQUEST = struct.Struct("!IIII")
UDP_SENT = struct.Struct("!II")
UDP_RECEIVED = struct.Struct("!IIII")
ETH_IDLE_TIMEOUT = 5
UPLOAD_PATTERN = bytes(range(256)) * 8
DOWNLOAD_PATTERN = UPLOAD_PATTERN[::-1]
DEFAULT_DOWNLOAD_BATCH_KIB = 16


def timestamp():
    return datetime.now().astimezone().isoformat(timespec="milliseconds")


class EthernetSession:
    def __init__(self, peer):
        self.peer = peer
        self.started = time.perf_counter_ns()
        self.stage = ""
        self.stage_bytes = 0
        self.stage_target = 0
        self.rx = 0
        self.tx = 0
        self.last_rx = None

    def start_stage(self, name, target):
        self.stage = name
        self.stage_target = target
        self.stage_bytes = 0

    def receive_exact(self, size):
        data = bytearray()
        while len(data) < size:
            chunk = self.peer.recv(size - len(data))
            if not chunk:
                raise RuntimeError("DUT closed TCP connection")
            data.extend(chunk)
            self.stage_bytes += len(chunk)
            if self.stage == "upload-recv":
                self.rx += len(chunk)
            self.last_rx = (timestamp(), time.perf_counter_ns())
        return data

    def send_exact(self, data):
        remaining = memoryview(data)
        while remaining:
            size = self.peer.send(remaining)
            if not size:
                raise RuntimeError("TCP send returned zero bytes")
            remaining = remaining[size:]
            self.stage_bytes += size
            if self.stage == "download-send":
                self.tx += size

    def summary(self):
        now = time.perf_counter_ns()
        elapsed_ms = (now - self.started) // 1_000_000
        last_rx = "none"
        if self.last_rx:
            at, monotonic_ns = self.last_rx
            last_rx = f"{at} idle_ms={(now - monotonic_ns) // 1_000_000}"
        return (
            f"stage={self.stage} stage_io={self.stage_bytes}/{self.stage_target} B "
            f"rx={self.rx}/{ETH_BYTES} B tx_queued={self.tx}/{ETH_BYTES} B "
            f"elapsed_ms={elapsed_ms} last_rx={last_rx}"
        )


def receive_udp(peer, udp, remote, token, count):
    seen = bytearray((count + 7) // 8)
    received = reordered = duplicates = 0
    first = last = 0
    highest = -1
    finish = time.monotonic() + 4
    sender = bytearray()
    while time.monotonic() < finish:
        inputs = [udp, peer] if len(sender) < UDP_SENT.size else [udp]
        readable, _, _ = select.select(inputs, [], [], max(0, finish - time.monotonic()))
        if peer in readable:
            chunk = peer.recv(UDP_SENT.size - len(sender))
            if not chunk:
                raise RuntimeError("DUT closed before reporting UDP send totals")
            sender.extend(chunk)
            if len(sender) == UDP_SENT.size:
                finish = time.monotonic() + 0.1
        if udp in readable:
            data, source = udp.recvfrom(UDP_PACKET_SIZE + 1)
            if source != remote or len(data) != UDP_PACKET_SIZE:
                continue
            nonce, seq = UDP_HEADER.unpack_from(data)
            if nonce != token or seq >= count:
                continue
            index, bit = seq // 8, 1 << (seq % 8)
            if seen[index] & bit:
                duplicates += 1
                continue
            seen[index] |= bit
            if seq < highest:
                reordered += 1
            highest = max(highest, seq)
            last = time.perf_counter_ns()
            if not received:
                first = last
            received += 1
    if len(sender) != UDP_SENT.size:
        raise RuntimeError("DUT UDP send totals timed out")
    sent, duration = UDP_SENT.unpack(sender)
    if not received <= sent <= count or not duration:
        raise RuntimeError("Invalid DUT UDP send totals")
    return (sent, duration), (received, reordered, duplicates, max(0, (last - first) // 1000))


def send_udp(udp, remote, token, count, rate):
    packet = bytearray(UDP_PACKET_SIZE)
    start = time.perf_counter_ns()
    interval_ns = UDP_PACKET_SIZE * 8000 // rate
    deadline = start
    sent = 0
    for seq in range(count):
        # Pace individual packets. After a scheduler stall, resume without
        # sending a backlog as a burst into the DUT's small RX queue.
        while (now := time.perf_counter_ns()) < deadline:
            pass
        deadline = max(deadline + interval_ns, now + interval_ns // 2)
        UDP_HEADER.pack_into(packet, 0, token, seq)
        try:
            udp.sendto(packet, remote)
            sent += 1
        except OSError as exc:
            if exc.errno not in (errno.EAGAIN, errno.EWOULDBLOCK, errno.ENOBUFS, 10035, 10055):
                raise
    return sent, max(1, (time.perf_counter_ns() - start) // 1000)


def udp_summary(label, count, sent, received):
    submitted, send_us = sent
    unique, reordered, duplicates, receive_us = received
    goodput = unique * UDP_PACKET_SIZE * 8 / max(1, send_us, receive_us)
    offered = submitted * UDP_PACKET_SIZE * 8 / max(1, send_us)
    return (f"{label} {goodput:.1f} Mb/s | offered={offered:.1f} Mb/s | valid={unique}/{count} "
            f"loss={submitted - unique} local_drop={count - submitted} "
            f"reordered={reordered} duplicate={duplicates}")


def udp_exchange(session):
    peer = session.peer
    session.start_stage("udp-request", UDP_REQUEST.size)
    token, count, rate, port = UDP_REQUEST.unpack(session.receive_exact(UDP_REQUEST.size))
    if rate not in UDP_RATES or count != rate * 1_000_000 // (UDP_PACKET_SIZE * 8) or not 0 < port <= 65535:
        raise RuntimeError("Invalid UDP test parameters")
    remote = (peer.getpeername()[0], port)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)
        udp.bind((peer.getsockname()[0], UDP_PORT))
        udp.setblocking(False)
        session.send_exact(b"R")
        session.start_stage("udp-upload", UDP_SENT.size)
        sent, received = receive_udp(peer, udp, remote, token, count)
        session.send_exact(UDP_RECEIVED.pack(*received))
        print(f"{timestamp()} {remote[0]} {udp_summary('UDP DUT TX', count, sent, received)}", flush=True)
        session.start_stage("udp-download-request", 1)
        if session.receive_exact(1) != b"D":
            raise RuntimeError("Missing UDP download request")
        sent = send_udp(udp, remote, token, count, rate)
        session.send_exact(UDP_SENT.pack(*sent))
        session.start_stage("udp-download-report", UDP_RECEIVED.size)
        received = UDP_RECEIVED.unpack(session.receive_exact(UDP_RECEIVED.size))
        if received[0] > sent[0]:
            raise RuntimeError("Invalid DUT UDP receive totals")
        print(f"{timestamp()} {remote[0]} {udp_summary('UDP DUT RX', count, sent, received)}", flush=True)
        session.send_exact(b"V")


def ethernet_exchange(session, download_batch=DEFAULT_DOWNLOAD_BATCH_KIB * 1024):
    session.start_stage("hello-recv", len(ETH_HELLO))
    hello = session.receive_exact(len(ETH_HELLO))
    if hello == UDP_HELLO:
        udp_exchange(session)
        return None
    if hello != ETH_HELLO:
        raise RuntimeError("Unknown Ethernet test protocol")
    session.start_stage("ready-send", 1)
    session.send_exact(b"R")
    session.start_stage("upload-recv", ETH_BYTES)
    start = time.perf_counter_ns()
    for offset in range(0, ETH_BYTES, len(UPLOAD_PATTERN)):
        block = session.receive_exact(len(UPLOAD_PATTERN))
        if block != UPLOAD_PATTERN:
            index = next(i for i, (actual, expected) in enumerate(zip(block, UPLOAD_PATTERN))
                         if actual != expected)
            raise RuntimeError(
                f"Upload data mismatch offset={offset + index} "
                f"expected=0x{UPLOAD_PATTERN[index]:02X} actual=0x{block[index]:02X}"
            )
    upload = ETH_BYTES * 8000 / max(1, time.perf_counter_ns() - start)
    session.start_stage("upload-ack-send", 1)
    session.send_exact(b"U")
    session.start_stage("download-request-recv", 1)
    if session.receive_exact(1) != b"D":
        raise RuntimeError("Missing download request")
    download_block = DOWNLOAD_PATTERN * (download_batch // len(DOWNLOAD_PATTERN))
    session.start_stage("download-send", ETH_BYTES)
    start = time.perf_counter_ns()
    for offset in range(0, ETH_BYTES, len(download_block)):
        session.send_exact(download_block[:ETH_BYTES - offset])
    session.start_stage("verify-recv", 1)
    if session.receive_exact(1) != b"V":
        raise RuntimeError("Download verification missing")
    download = ETH_BYTES * 8000 / max(1, time.perf_counter_ns() - start)
    return upload, download


def serve_ethernet_peer(peer, download_batch=DEFAULT_DOWNLOAD_BATCH_KIB * 1024):
    remote = peer.getpeername()
    local = peer.getsockname()
    label = f"{remote[0]}:{remote[1]}"
    session = EthernetSession(peer)
    print(f"{timestamp()} {label} ACCEPT | local={local[0]}:{local[1]} "
          f"| download_batch={download_batch // 1024} KiB", flush=True)
    try:
        rates = ethernet_exchange(session, download_batch)
    except (OSError, RuntimeError) as exc:
        if isinstance(exc, socket.timeout):
            reason = f"timeout ({peer.gettimeout():g} s socket I/O limit)"
        elif isinstance(exc, OSError):
            reason = f"{type(exc).__name__}: {exc}"
        else:
            reason = str(exc)
        print(f"{timestamp()} {label} FAIL | {session.summary()} | {reason}", flush=True)
        return
    if rates is None:
        print(f"{timestamp()} {label} UDP exchange complete", flush=True)
        return
    upload, download = rates
    print(f"{timestamp()} {label} PASS | DUT TX {upload:.1f}, RX {download:.1f} Mb/s | "
          f"{session.summary()}", flush=True)


def ethernet_discovery(udp, stopping):
    udp.settimeout(0.5)
    while not stopping.is_set():
        try:
            data, address = udp.recvfrom(64)
        except (socket.timeout, ConnectionResetError):
            continue
        match = re.fullmatch(rb"NM-S31-DISCOVER ([0-9A-F]{8})", data)
        if match:
            try:
                udp.sendto(b"NM-S31-OFFER " + match[1], address)
            except OSError as exc:
                print(f"{address[0]} UDP reply failed | {exc}", flush=True)


def ethernet_server(bind, download_batch=DEFAULT_DOWNLOAD_BATCH_KIB * 1024):
    with socket.create_server((bind, ETH_PORT)) as listener, socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        # Bind UDP to all interfaces to receive subnet broadcasts.
        udp.bind(("", ETH_PORT))
        stopping = threading.Event()
        discovery = threading.Thread(target=ethernet_discovery, args=(udp, stopping), daemon=True)
        discovery.start()
        print(f"Ethernet fixture ready on TCP {bind}:{ETH_PORT}, UDP *:{ETH_PORT} "
              f"| protocol=NM-S31-ETH/1 + NM-S31-UDP/1 (UDP {UDP_PORT}) | socket_timeout={ETH_IDLE_TIMEOUT} s "
              f"| download_batch={download_batch // 1024} KiB", flush=True)
        try:
            while True:
                peer, _ = listener.accept()
                with peer:
                    peer.settimeout(ETH_IDLE_TIMEOUT)
                    serve_ethernet_peer(peer, download_batch)
        finally:
            stopping.set()
            discovery.join()


def ethernet(address):
    with socket.create_connection((address, 8080), timeout=5) as peer:
        peer.sendall(b"NM-S31?\n")
        with peer.makefile("rb") as stream:
            reply = stream.readline(32)
    if reply != b"NM-S31!\n":
        raise RuntimeError(f"Unexpected Ethernet reply: {reply!r}")
    print("PASS: TCP request and response matched")


def can(interface):
    # Linux SocketCAN, struct can_frame. Filter out EFF, RTR and error frames.
    frame = struct.Struct("=IB3x8s")
    request_id, response_id = 0x531, 0x532
    with socket.socket(socket.AF_CAN, socket.SOCK_RAW, socket.CAN_RAW) as peer:
        peer.setsockopt(socket.SOL_CAN_RAW, socket.CAN_RAW_FILTER,
                        struct.pack("=II", request_id, 0xE00007FF))
        peer.bind((interface,))
        print(f"Listening on {interface} for CAN 0x531 at 500 kbit/s", flush=True)
        while True:
            can_id, length, data = frame.unpack(peer.recv(frame.size))
            if can_id == request_id and length == 4:
                peer.send(frame.pack(response_id, length, data))
                print(f"CAN 0x532 sent: {data[:length].hex()}", flush=True)


def rs485(port):
    import serial

    with serial.Serial(port, 9600, timeout=0.2, write_timeout=1) as peer:
        print(f"Listening on {port} for RS485 requests at 9600 8N1", flush=True)
        while True:
            line = peer.read_until(b"\n", 64)
            request = re.fullmatch(rb"REQ ([0-9A-F]{8})\r?\n", line)
            if request:
                time.sleep(0.02)
                peer.write(b"ACK " + request[1] + b"\n")
                peer.flush()
                print(f"RS485 ACK sent: {request[1].decode()}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="test", required=True)
    eth = commands.add_parser("eth", help="Verify the DUT TCP listener")
    eth.add_argument("address", help="IPv4 address printed by the DUT")
    eth_server = commands.add_parser("eth-server", help="Run the persistent UDP discovery and TCP Ethernet fixture")
    eth_server.add_argument("--download-batch-kib", type=int, choices=(2, 16, 32, 64), default=DEFAULT_DOWNLOAD_BATCH_KIB,
                            help="PC-to-DUT write batch in KiB (default: %(default)s)")
    can_peer = commands.add_parser("can", help="Respond through Linux SocketCAN")
    can_peer.add_argument("interface", help="SocketCAN interface configured at 500 kbit/s")
    rs_peer = commands.add_parser("rs485", help="Respond through a USB–RS485 adapter")
    rs_peer.add_argument("port", help="Fixture serial port, e.g. COM7 or /dev/ttyUSB0")
    args = parser.parse_args()
    try:
        if args.test == "eth":
            ethernet(args.address)
        elif args.test == "eth-server":
            ethernet_server("0.0.0.0", args.download_batch_kib * 1024)
        elif args.test == "can":
            can(args.interface)
        else:
            rs485(args.port)
    except KeyboardInterrupt:
        pass
    except (OSError, RuntimeError, ImportError) as exc:
        parser.exit(1, f"{args.test}: {exc}\n")


if __name__ == "__main__":
    main()
