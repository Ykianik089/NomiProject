from __future__ import annotations

import socket
import struct
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont


def parse_pcap(path: Path):
    data = path.read_bytes()
    if len(data) < 24:
        raise ValueError("PCAP header is incomplete")
    magic = data[:4]
    endian = "<" if magic == b"\xd4\xc3\xb2\xa1" else ">"
    linktype = struct.unpack(endian + "I", data[20:24])[0]
    if linktype != 101:
        raise ValueError(f"Expected DLT_RAW IPv4 PCAP, got linktype {linktype}")
    offset = 24
    packets = []
    while offset + 16 <= len(data):
        sec, usec, included, original = struct.unpack(endian + "IIII", data[offset:offset + 16])
        offset += 16
        frame = data[offset:offset + included]
        offset += included
        if len(frame) < 28 or frame[0] >> 4 != 4:
            continue
        ihl = (frame[0] & 15) * 4
        proto = frame[9]
        if proto != 17 or len(frame) < ihl + 8:
            continue
        src_ip = socket.inet_ntoa(frame[12:16])
        dst_ip = socket.inet_ntoa(frame[16:20])
        src_port, dst_port, udp_len, _ = struct.unpack("!HHHH", frame[ihl:ihl + 8])
        payload = frame[ihl + 8:min(len(frame), ihl + udp_len)]
        ptype = payload[0] if payload else None
        seq = int.from_bytes(payload[1:3], "big") if len(payload) >= 3 else None
        packets.append({
            "time": sec + usec / 1_000_000,
            "src": f"{src_ip}:{src_port}",
            "dst": f"{dst_ip}:{dst_port}",
            "src_ip": src_ip,
            "dst_ip": dst_ip,
            "src_port": src_port,
            "dst_port": dst_port,
            "payload": payload,
            "length": len(frame),
            "type": ptype,
            "seq": seq,
        })
    return packets


def font(size: int, mono: bool = False):
    candidates = [
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf" if mono else "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationMono-Regular.ttf" if mono else "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
    ]
    for path in candidates:
        if Path(path).exists():
            return ImageFont.truetype(path, size)
    return ImageFont.load_default()


def render_capture(pcap_path: Path, image_path: Path) -> None:
    packets = parse_pcap(pcap_path)
    if not packets:
        raise ValueError("No UDP packets found in PCAP")

    width, height = 1720, 1120
    im = Image.new("RGB", (width, height), "#17191f")
    draw = ImageDraw.Draw(im)
    f_title = font(27)
    f_sub = font(16)
    f_header = font(15)
    f_row = font(14, True)
    f_small = font(13)
    f_hex = font(13, True)

    # Window title and filter bar.
    draw.rectangle((0, 0, width, 54), fill="#252932")
    draw.text((28, 12), "Wireshark-style packet analysis", font=f_title, fill="#f2f4f8")
    draw.text((width - 455, 19), "LOCAL UDP TEST  •  PR6", font=f_sub, fill="#aeb7c5")
    draw.rectangle((25, 70, width - 25, 118), fill="#23392f", outline="#3e785b", width=2)
    draw.text((45, 83), "udp.port == 9000", font=font(22, True), fill="#d5f7db")
    draw.text((width - 350, 86), "Display filter", font=f_sub, fill="#9fb3a5")
    draw.text((27, 131), "Пакетная визуализация по PCAP. Это не скриншот окна Wireshark.", font=f_sub, fill="#e6c77a")

    # Packet table.
    top = 170
    columns = [
        (30, "No."), (95, "Time"), (255, "Source"), (560, "Destination"),
        (870, "Protocol"), (1015, "Length"), (1110, "Info")
    ]
    draw.rectangle((25, top, width - 25, top + 36), fill="#313743")
    for x, label in columns:
        draw.text((x, top + 9), label, font=f_header, fill="#f4f5f7")

    row_h = 31
    row_y = top + 36
    visible = packets[:19]
    selected_plain = next((p for p in packets if p["type"] == 1), None)
    selected_cipher = next((p for p in packets if p["type"] == 11), None)
    for i, p in enumerate(visible):
        y = row_y + i * row_h
        if p["type"] == 1:
            bg = "#53664a"
            info = p["payload"][5:].decode("ascii", errors="replace") if len(p["payload"]) > 5 else "PLAINTEXT MOVEMENT"
            protocol = "UDP / PLAIN"
        elif p["type"] == 10:
            bg = "#3b4658"
            info = "KEY_EXCHANGE  •  X25519 public key (32 B)"
            protocol = "UDP"
        elif p["type"] == 11:
            bg = "#263b55"
            info = f"ENCRYPTED  •  seq={p['seq']}  •  ciphertext + GCM tag"
            protocol = "UDP / AES-GCM"
        else:
            bg = "#282c35"
            info = "UDP data"
            protocol = "UDP"
        if p is selected_cipher:
            bg = "#31577a"
        draw.rectangle((25, y, width - 25, y + row_h), fill=bg)
        t = i + 1
        rel_time = p["time"] - packets[0]["time"]
        vals = [
            (30, str(t)),
            (95, f"{rel_time:0.6f}"),
            (255, p["src"]),
            (560, p["dst"]),
            (870, protocol),
            (1015, str(p["length"])),
            (1110, info[:73]),
        ]
        for x, value in vals:
            draw.text((x, y + 7), value, font=f_row, fill="#eef1f5")

    # Lower decode / hex panes.
    detail_top = row_y + len(visible) * row_h + 18
    draw.line((25, detail_top, width - 25, detail_top), fill="#535d6b", width=2)
    draw.text((30, detail_top + 12), "СОДЕРЖИМОЕ UDP DATA: СРАВНЕНИЕ ДО / ПОСЛЕ", font=f_header, fill="#e9edf4")
    box_top = detail_top + 48
    gap = 22
    box_w = (width - 50 - gap) // 2
    for idx, (title, packet) in enumerate((("ДО ШИФРОВАНИЯ", selected_plain), ("ПОСЛЕ ШИФРОВАНИЯ", selected_cipher))):
        x0 = 25 + idx * (box_w + gap)
        draw.rounded_rectangle((x0, box_top, x0 + box_w, height - 90), radius=9,
                               fill="#222731", outline="#475263", width=2)
        draw.rectangle((x0 + 1, box_top + 1, x0 + box_w - 1, box_top + 42), fill="#303846")
        draw.text((x0 + 18, box_top + 12), title, font=f_header, fill="#ffffff")
        if not packet:
            draw.text((x0 + 18, box_top + 66), "Нет пакета", font=f_sub, fill="#c3cbd6")
            continue
        payload = packet["payload"]
        app_data = payload[5:] if len(payload) >= 5 else payload
        if idx == 0:
            description = "Открытый текст читается напрямую:"
            ascii_data = app_data.decode("ascii", errors="replace")
        else:
            description = "Поля nonce / ciphertext / tag выглядят как двоичные данные:"
            ascii_data = "".join(chr(b) if 32 <= b < 127 else "." for b in app_data)
        draw.text((x0 + 18, box_top + 60), description, font=f_small, fill="#b9c3d1")
        draw.text((x0 + 18, box_top + 91), ascii_data[:75], font=f_hex,
                  fill="#d9edc8" if idx == 0 else "#c2d7f0")
        draw.text((x0 + 18, box_top + 132), "Offset     Hexadecimal bytes", font=f_small, fill="#98a5b6")
        for line_no in range(7):
            start = line_no * 16
            part = app_data[start:start + 16]
            if not part:
                break
            hex_part = " ".join(f"{b:02x}" for b in part)
            ascii_part = "".join(chr(b) if 32 <= b < 127 else "." for b in part)
            draw.text((x0 + 18, box_top + 158 + line_no * 23),
                      f"{start:04x}      {hex_part:<47}  {ascii_part}", font=f_hex,
                      fill="#dbe0e8")
        if idx == 0:
            draw.text((x0 + 18, height - 123), "MOVEMENT payload: видны координаты", font=f_small, fill="#b9dca4")
        else:
            draw.text((x0 + 18, height - 123), "ENCRYPTED: nonce + ciphertext + 16-byte tag", font=f_small, fill="#a8c9ef")

    draw.text((25, height - 31),
              f"Источник: {pcap_path.name}  |  {len(packets)} UDP datagrams  |  local test 127.0.0.1",
              font=f_small, fill="#909aa8")
    image_path.parent.mkdir(parents=True, exist_ok=True)
    im.save(image_path, quality=95)
