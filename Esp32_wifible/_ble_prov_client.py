# -*- coding: utf-8 -*-
"""
BLE 配网验收脚本: 模拟手机APP的配网流程
通过 PC 真实蓝牙连接 ESP32-S3-PROV, 写入 WiFi 凭据并触发配网
"""
import asyncio
import sys
import time
from bleak import BleakScanner, BleakClient

DEV_NAME = "ESP32-S3-PROV"
SVC = "0000ffe0-0000-1000-8000-00805f9b34fb"
CHAR_SSID = "0000ffe1-0000-1000-8000-00805f9b34fb"
CHAR_PASS = "0000ffe2-0000-1000-8000-00805f9b34fb"
CHAR_CMD = "0000ffe3-0000-1000-8000-00805f9b34fb"
CHAR_STAT = "0000ffe4-0000-1000-8000-00805f9b34fb"

SSID = "2801"
PASS = "12345678"

notify_msgs = []


def on_notify(_handle, data):
    msg = data.decode(errors="replace")
    notify_msgs.append(msg)
    print(f"[NOTIFY] stat: {msg!r}", flush=True)


async def main():
    print(f"=== [1/5] 扫描 {DEV_NAME} (30s) ===", flush=True)
    device = None
    deadline = time.time() + 30
    while time.time() < deadline and device is None:
        devs = await BleakScanner.discover(timeout=5, return_adv=True)
        for addr, (dev, ad) in devs.items():
            name = (ad.local_name or "") if ad else ""
            if name == DEV_NAME or "esp32" in name.lower():
                print(f"  found: {addr} name={name!r} rssi={ad.rssi if ad else '?'}", flush=True)
                device = dev
                break
        if device is None:
            print("  ...retry scan", flush=True)
    if device is None:
        print("FAIL: 未发现设备 (检查PC蓝牙已开启、ESP32已上电并广播)", flush=True)
        sys.exit(1)

    print(f"=== [2/5] 连接 {device.address} ===", flush=True)
    client = BleakClient(device.address, timeout=15)
    try:
        await client.connect()
    except Exception as e:
        print(f"FAIL: 连接失败: {e}", flush=True)
        sys.exit(1)
    print(f"  connected: {client.is_connected}", flush=True)

    print("=== [3/5] 发现服务/特征 ===", flush=True)
    for s in client.services:
        if s.uuid.lower() == SVC:
            print(f"  service {s.uuid} found, characteristics:", flush=True)
            for c in s.characteristics:
                print(f"    {c.uuid} props={c.properties}", flush=True)

    print(f"=== [4/5] 写入配网信息 SSID={SSID} PASS={PASS} ===", flush=True)
    await client.write_gatt_char(CHAR_SSID, SSID.encode())
    print("  SSID written", flush=True)
    await client.write_gatt_char(CHAR_PASS, PASS.encode())
    print("  PASS written", flush=True)

    await client.start_notify(CHAR_STAT, on_notify)
    print("  STAT notify enabled", flush=True)

    await client.write_gatt_char(CHAR_CMD, b"CONNECT")
    print("  CONNECT written, waiting for status...", flush=True)

    print("=== [5/5] 等待配网状态通知 (30s) ===", flush=True)
    deadline = time.time() + 30
    got_status = False
    while time.time() < deadline and not got_status:
        try:
            val = await asyncio.wait_for(client.read_gatt_char(CHAR_STAT), timeout=2)
            print(f"  stat read: {val.decode(errors='replace')!r}", flush=True)
            if b"WIFI_CONNECTED" in val or b"FAILED" in val or b"INVALID" in val:
                got_status = True
        except asyncio.TimeoutError:
            pass
        except Exception as e:
            print(f"  stat read err: {e}", flush=True)
        await asyncio.sleep(1)
        if notify_msgs:
            last = notify_msgs[-1]
            if "WIFI_CONNECTED" in last or "FAILED" in last or "INVALID" in last:
                got_status = True

    await client.stop_notify(CHAR_STAT)
    await client.disconnect()
    print("=== DONE ===", flush=True)
    print("通知历史:", notify_msgs, flush=True)
    if got_status and notify_msgs and "WIFI_CONNECTED" in notify_msgs[-1]:
        print("RESULT: 配网成功 (WIFI_CONNECTED)", flush=True)
    else:
        print("RESULT: 状态见上, 请配合ESP32串口日志确认", flush=True)


if __name__ == "__main__":
    asyncio.run(main())
