#!/usr/bin/env python3
"""Run the UDP demo through a local relay and create a Wireshark-openable PCAP.

The relay records the exact UDP datagrams it receives/forwards. A plaintext
baseline datagram is added before starting the encrypted client/server demo.
This does not require raw-socket capture permissions.
"""
from __future__ import annotations

import argparse
import select
import socket
import struct
import subprocess
import threading
import time
from pathlib import Path

PCAP_GLOBAL = struct.pack("<IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 101)  # DLT_RAW IPv4


def checksum(data: bytes) -> int:
    if len(data) % 2:
        data += b"\x00"
    total = sum(struct.unpack(f"!{len(data) // 2}H", data))
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def make_ipv4_udp(src: tuple[str, int], dst: tuple[str, int], payload: bytes, ident: int) -> bytes:
    src_ip = socket.inet_aton(src[0])
    dst_ip = socket.inet_aton(dst[0])
    udp_len = 8 + len(payload)
    udp = struct.pack("!HHHH", src[1], dst[1], udp_len, 0) + payload
    total_len = 20 + len(udp)
    ip_wo_checksum = struct.pack("!BBHHHBBH4s4s", 0x45, 0, total_len, ident,
                                 0x4000, 64, socket.IPPROTO_UDP, 0, src_ip, dst_ip)
    ip_sum = checksum(ip_wo_checksum)
    ip = struct.pack("!BBHHHBBH4s4s", 0x45, 0, total_len, ident,
                     0x4000, 64, socket.IPPROTO_UDP, ip_sum, src_ip, dst_ip)
    return ip + udp


def write_pcap(path: Path, records: list[tuple[float, tuple[str, int], tuple[str, int], bytes]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as handle:
        handle.write(PCAP_GLOBAL)
        for index, (timestamp, src, dst, payload) in enumerate(records, 1):
            packet = make_ipv4_udp(src, dst, payload, index & 0xFFFF)
            sec = int(timestamp)
            usec = int((timestamp - sec) * 1_000_000)
            handle.write(struct.pack("<IIII", sec, usec, len(packet), len(packet)))
            handle.write(packet)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", default="./build_clean/udp_server")
    parser.add_argument("--client", default="./build_clean/udp_client")
    parser.add_argument("--out", default="docs/udp_before_after.pcap")
    parser.add_argument("--image", default="docs/wireshark_comparison.png")
    args = parser.parse_args()

    records: list[tuple[float, tuple[str, int], tuple[str, int], bytes]] = []

    # 1. Baseline: a readable UDP movement message, same application port.
    plain_receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    plain_receiver.bind(("127.0.0.1", 9000))
    plain_sender = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    plain_payload = b"MOVEMENT x=2.0 y=0.0 z=4.0"
    plain_header = struct.pack("!BHH", 1, 1, len(plain_payload))
    plain_datagram = plain_header + plain_payload
    plain_sender.bind(("127.0.0.1", 0))
    plain_sender.sendto(plain_datagram, ("127.0.0.1", 9000))
    plain_receiver.recvfrom(2048)
    records.append((time.time(), plain_sender.getsockname(), ("127.0.0.1", 9000), plain_datagram))
    plain_sender.close()
    plain_receiver.close()

    # 2. Start the real encrypted UDP server and the local UDP relay.
    server = subprocess.Popen(
        [args.server, "9000"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, bufsize=1
    )
    front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    front.bind(("127.0.0.1", 9001))
    back.bind(("127.0.0.1", 0))
    front.setblocking(False)
    back.setblocking(False)
    server_addr = ("127.0.0.1", 9000)
    client_addr: tuple[str, int] | None = None
    relay_stop = threading.Event()

    def relay() -> None:
        nonlocal client_addr
        while not relay_stop.is_set():
            readable, _, _ = select.select([front, back], [], [], 0.1)
            for sock in readable:
                if sock is front:
                    datagram, address = front.recvfrom(65535)
                    client_addr = address
                    records.append((time.time(), address, server_addr, datagram))
                    back.sendto(datagram, server_addr)
                else:
                    datagram, _ = back.recvfrom(65535)
                    if client_addr is not None:
                        records.append((time.time(), server_addr, client_addr, datagram))
                        front.sendto(datagram, client_addr)

    relay_thread = threading.Thread(target=relay, daemon=True)
    relay_thread.start()
    client_result = None
    server_output = ""
    try:
        time.sleep(0.25)
        client_result = subprocess.run(
            [args.client, "127.0.0.1", "9001"], capture_output=True, text=True, timeout=12
        )
        time.sleep(0.35)
    finally:
        relay_stop.set()
        relay_thread.join(timeout=2)
        front.close()
        back.close()
        server.terminate()
        try:
            server_output, _ = server.communicate(timeout=3)
        except subprocess.TimeoutExpired:
            server.kill()
            server_output, _ = server.communicate()

    pcap_path = Path(args.out)
    write_pcap(pcap_path, records)
    print(f"PCAP: {pcap_path} ({len(records)} UDP datagrams; DLT_RAW IPv4)")
    print("=== client ===")
    if client_result:
        print(client_result.stdout, end="")
        if client_result.stderr:
            print(client_result.stderr, end="")
        print(f"client exit code: {client_result.returncode}")
    print("=== server ===")
    print(server_output, end="")

    if not client_result or client_result.returncode != 0:
        return 1

    # The generated visual is explicitly identified as a visualization of the PCAP,
    # not a screenshot of the Wireshark application itself.
    try:
        from render_capture import render_capture
        render_capture(pcap_path, Path(args.image))
        print(f"Visual summary: {args.image}")
    except ImportError as exc:
        print(f"Skipping PNG visual summary: {exc}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
