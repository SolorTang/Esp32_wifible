# -*- coding: utf-8 -*-
"""PC 端 mDNS 探测脚本: 查询 _esp32server._tcp.local 并解析全部响应记录"""
import socket, struct, sys, io
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8', errors='replace')

MDNS_ADDR = '224.0.0.251'
MDNS_PORT = 5353
SERVICE = '_esp32server._tcp.local'

TYPE_NAMES = {1: 'A', 2: 'NS', 5: 'CNAME', 12: 'PTR', 16: 'TXT', 28: 'AAAA', 33: 'SRV', 255: 'ANY'}
CLASS_NAMES = {1: 'IN', 8000: 'IN(QU)', 32769: 'IN(ANY)'}


def encode_qname(name):
    out = b''
    for part in name.rstrip('.').split('.'):
        out += bytes([len(part)]) + part.encode('utf-8')
    return out + b'\x00'


def build_query(name, qtype=12):
    header = struct.pack('>HHHHHH', 0x0000, 0x0000, 1, 0, 0, 0)
    return header + encode_qname(name) + struct.pack('>HH', qtype, 1)


def decode_qname(data, off):
    labels = []
    jumped = False
    end = off
    while True:
        length = data[off]
        if length == 0:
            off += 1
            break
        if length & 0xC0 == 0xC0:
            ptr = struct.unpack('>H', data[off:off + 2])[0] & 0x3FFF
            if not jumped:
                end = off + 2
            off = ptr
            jumped = True
            continue
        off += 1
        labels.append(data[off:off + length].decode('utf-8', errors='replace'))
        off += length
    if not jumped:
        end = off
    return '.'.join(labels), end


def parse_rdata(data, off, qtype, rdlen):
    if qtype == 12:  # PTR
        name, _ = decode_qname(data, off)
        return name
    if qtype == 33:  # SRV
        prio, weight, port = struct.unpack('>HHH', data[off:off + 6])
        target, _ = decode_qname(data, off + 6)
        return f'prio={prio} weight={weight} port={port} target={target}'
    if qtype == 16:  # TXT
        txts = []
        p = off
        end = off + rdlen
        while p < end:
            ln = data[p]
            p += 1
            txts.append(data[p:p + ln].decode('utf-8', errors='replace'))
            p += ln
        return '; '.join(txts)
    if qtype == 1:  # A
        return socket.inet_ntoa(data[off:off + 4])
    if qtype == 28:  # AAAA
        return socket.inet_ntop(socket.AF_INET6, data[off:off + 16])
    return data[off:off + rdlen].hex()


def parse_response(data, src):
    if len(data) < 12:
        return None
    tid, flags, qd, an, ns, ar = struct.unpack('>HHHHHH', data[:12])
    off = 12
    for _ in range(qd):
        _, off = decode_qname(data, off)
        off += 4
    print(f'\n=== 来自 {src} 的响应 (flags=0x{flags:04x}, answer={an}, authority={ns}, additional={ar}) ===')
    records = []
    for section, count in (('ANSWER', an), ('AUTHORITY', ns), ('ADDITIONAL', ar)):
        for _ in range(count):
            name, off = decode_qname(data, off)
            rtype, rclass, ttl, rdlen = struct.unpack('>HHIH', data[off:off + 10])
            off += 10
            rdata = parse_rdata(data, off, rtype, rdlen)
            off += rdlen
            print(f'  [{section}] {name} {TYPE_NAMES.get(rtype, rtype)} {CLASS_NAMES.get(rclass, rclass)} ttl={ttl} -> {rdata}')
            records.append((section, name, rtype, rdata))
    return records


def main():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
    sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
    try:
        sock.bind(('', MDNS_PORT))
        mreq = struct.pack('=4s4s', socket.inet_aton(MDNS_ADDR), socket.inet_aton('0.0.0.0'))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
    except OSError as e:
        print(f'绑定 5353 失败(可能被占用): {e}, 改用随机端口')
        sock.bind(('', 0))
    sock.settimeout(3)

    print(f'发送 mDNS PTR 查询: {SERVICE}')
    sock.sendto(build_query(SERVICE, 12), (MDNS_ADDR, MDNS_PORT))
    sock.sendto(build_query(SERVICE, 255), (MDNS_ADDR, MDNS_PORT))

    all_records = []
    try:
        while True:
            data, addr = sock.recvfrom(4096)
            recs = parse_response(data, addr)
            if recs:
                all_records.extend(recs)
    except socket.timeout:
        print('\n(等待超时, 收集结束)')

    print(f'\n共收到 {len(all_records)} 条记录')
    # 摘要: 是否有 A/AAAA/SRV
    types = set(r[2] for r in all_records)
    if 33 not in types:
        print('警告: 未收到 SRV 记录!')
    if 1 not in types:
        print('警告: 未收到 A (IPv4) 记录!')
    if 28 not in types:
        print('警告: 未收到 AAAA (IPv6) 记录!')


if __name__ == '__main__':
    main()
