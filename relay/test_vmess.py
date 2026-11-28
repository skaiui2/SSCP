"""Test two stock Xray cores across the relay, without editing v2rayN profiles."""
import argparse
import contextlib
import http.server
import os
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import threading
import time
import uuid

from test_relay import port, relay

LOOP = "127.0.0.1"


def config(socks_port, client_port, origin_port):
    identity = str(uuid.uuid4())
    inbound = {"listen": LOOP, "port": socks_port, "protocol": "socks",
               "settings": {"auth": "noauth", "udp": False}}
    client = {"protocol": "vmess", "settings": {"vnext": [
        {"address": LOOP, "port": client_port, "users": [{"id": identity, "security": "auto"}]}]},
        "streamSettings": {"network": "tcp"}}
    server = {"listen": LOOP, "port": origin_port, "protocol": "vmess",
              "settings": {"clients": [{"id": identity}]}, "streamSettings": {"network": "tcp"}}
    return ({"inbounds": [inbound], "outbounds": [client]},
            {"inbounds": [server], "outbounds": [{"protocol": "freedom"}]})


@contextlib.contextmanager
def xray_process(exe, path, listen):
    process = subprocess.Popen([exe, "run", "-config", str(path)])
    try:
        deadline = time.monotonic() + 5
        while True:
            if process.poll() is not None:
                raise RuntimeError(f"Xray exited with {process.returncode}")
            try:
                with socket.create_connection((LOOP, listen), timeout=0.25):
                    break
            except (ConnectionRefusedError, TimeoutError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        yield
    finally:
        process.terminate()
        process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("relay")
    parser.add_argument("xray")
    parser.add_argument("--check-config", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        folder = Path(temp)
        # Reserve distinct local TCP ports while generating both configurations.
        with contextlib.ExitStack() as stack:
            reserved = [stack.enter_context(socket.socket()) for _ in range(3)]
            for sock in reserved:
                sock.bind((LOOP, 0))
            socks_port, client_port, vmess_port = [s.getsockname()[1] for s in reserved]
        client, server = config(socks_port, client_port, vmess_port)
        for name, obj in (("client", client), ("server", server)):
            path = folder / f"{name}.json"
            path.write_text(json.dumps(obj), encoding="utf-8")
            subprocess.run([args.xray, "run", "-test", "-config", str(path)], check=True)
        if args.check_config:
            return
        payload = os.urandom(128 * 1024 + 17)

        class Origin(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        udp_port = port(socket.SOCK_DGRAM)
        with http.server.ThreadingHTTPServer((LOOP, 0), Origin) as httpd, contextlib.ExitStack() as run:
            threading.Thread(target=httpd.serve_forever, daemon=True).start()
            run.callback(httpd.shutdown)
            run.enter_context(xray_process(args.xray, folder / "server.json", vmess_port))
            run.enter_context(relay(args.relay, ["server", LOOP, udp_port, LOOP, vmess_port], folder / "s.log"))
            run.enter_context(relay(args.relay, ["client", LOOP, client_port, LOOP, udp_port], folder / "c.log"))
            run.enter_context(xray_process(args.xray, folder / "client.json", socks_port))
            body = subprocess.check_output(["curl", "--silent", "--show-error", "--fail", "--max-time", "30",
                                            "--noproxy", "", "--socks5-hostname", f"{LOOP}:{socks_port}",
                                            f"http://{LOOP}:{httpd.server_port}/payload"])
            if body != payload:
                raise AssertionError("VMess transfer payload mismatch")
            print(f"PASS VMess over SSCP: {len(body)} HTTP bytes verified")


if __name__ == "__main__":
    main()
