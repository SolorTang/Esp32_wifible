"""临时TCP桥接: 监听LAN端口 -> 转发到 adb forward 暴露的模拟器端口"""
import socket, threading, sys

LISTEN = ("0.0.0.0", 15150)      # ESP32 通过 192.168.31.88:15150 访问
TARGET = ("127.0.0.1", 15150)    # adb forward tcp:15150 tcp:15150

def pipe(src, dst):
    try:
        while True:
            data = src.recv(4096)
            if not data:
                break
            dst.sendall(data)
    except Exception:
        pass
    finally:
        try:
            src.close()
        except Exception:
            pass
        try:
            dst.close()
        except Exception:
            pass

def handle(client, addr):
    print(f"[bridge] new client {addr}", flush=True)
    try:
        target = socket.create_connection(TARGET, timeout=5)
    except Exception as e:
        print(f"[bridge] connect target failed: {e}", flush=True)
        client.close()
        return
    t1 = threading.Thread(target=pipe, args=(client, target), daemon=True)
    t2 = threading.Thread(target=pipe, args=(target, client), daemon=True)
    t1.start(); t2.start()
    t1.join(); t2.join()
    print(f"[bridge] closed {addr}", flush=True)

srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(LISTEN)
srv.listen(8)
print(f"[bridge] listening on {LISTEN[0]}:{LISTEN[1]} -> {TARGET[0]}:{TARGET[1]}", flush=True)
while True:
    c, a = srv.accept()
    threading.Thread(target=handle, args=(c, a), daemon=True).start()
