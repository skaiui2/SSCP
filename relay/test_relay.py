"""End-to-end regression using real TCP sockets, UDP sockets and two relay processes."""
import concurrent.futures
import contextlib
import hashlib
import json
import os
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path


class ReplyAfterEOF(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(25)
        try:
            with self.request.makefile("rb") as source:
                data = source.read()
            self.request.sendall(hashlib.sha256(data).digest() + data)
        except (TimeoutError, ConnectionError):
            pass


class Origin(socketserver.ThreadingTCPServer):
    daemon_threads = True


def port(kind):
    with socket.socket(type=kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def exchange(local_port, size):
    payload = os.urandom(size)
    with socket.create_connection(("127.0.0.1", local_port), timeout=25) as conn:
        conn.sendall(payload)
        conn.shutdown(socket.SHUT_WR)
        with conn.makefile("rb") as source:
            response = source.read()
    if response != hashlib.sha256(payload).digest() + payload:
        raise AssertionError(f"incorrect reply to {size} bytes")


@contextlib.contextmanager
def relay(exe, args, log_path):
    with log_path.open("wb") as log:
        process = subprocess.Popen([exe, *map(str, args)], stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 6
            while b'"ready"' not in log_path.read_bytes():
                if process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"relay startup: {log_path.read_text(errors='replace')}")
                time.sleep(0.03)
            yield
        finally:
            process.terminate()
            process.wait(timeout=5)


def check_counters(client, server, payload, reply, cancelled):
    # A reset may discard the cancellation payload or part of its reply.
    for side, sent, received, extra_sent, extra_received in (
        (client, payload, reply, cancelled, cancelled + 32),
        (server, reply, payload, cancelled + 32, cancelled),
    ):
        if not (sent <= side["tcp_read_bytes"] <= sent + extra_sent
                and received <= side["tcp_written_bytes"] <= received + extra_received):
            return False
        for direction, delivered in (("tx", sent), ("rx", received)):
            packets = side[f"udp_{direction}_packets"]
            size = side[f"udp_{direction}_bytes"]
            # At least the checked payload plus a header on every SSCP datagram.
            if packets <= 0 or not (delivered + 30 * packets <= size <= 1460 * packets):
                return False
    return True


def test(exe):
    loop = "127.0.0.1"
    sizes = [0, 7, 16384, 1048593]
    with tempfile.TemporaryDirectory() as directory, Origin((loop, 0), ReplyAfterEOF) as origin:
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        local, remote = port(socket.SOCK_STREAM), port(socket.SOCK_DGRAM)
        logs = [Path(directory) / f"{side}.log" for side in ("client", "server")]
        try:
            with relay(exe, ["server", loop, remote, loop, origin.server_address[1]], logs[1]), \
                 relay(exe, ["client", loop, local, loop, remote], logs[0]):
                with concurrent.futures.ThreadPoolExecutor() as pool:
                    futures = [pool.submit(exchange, local, size) for size in sizes]
                    for future in futures:
                        future.result()
                cancel_payload = b"cancel"
                with socket.create_connection((loop, local), timeout=5) as aborted:
                    aborted.sendall(cancel_payload)
                    linger = struct.pack("HH" if os.name == "nt" else "ii", 1, 0)
                    aborted.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, linger)
                exchange(local, 8193)
                expected = sum(sizes) + 8193
                reply = expected + (len(sizes) + 1) * hashlib.sha256().digest_size
                deadline = time.monotonic() + 5
                while True:
                    latest = []
                    for path in logs:
                        rows = [json.loads(line) for line in path.read_bytes().splitlines()
                                if line.startswith(b'{"event":"stats"') and line.endswith(b"}")]
                        if rows:
                            latest.append(rows[-1])
                    if len(latest) == 2:
                        client, server = latest
                        if check_counters(client, server, expected, reply, len(cancel_payload)):
                            print("PASS real sockets, concurrency, half-close, reconnect, counters", latest)
                            for sender, receiver, label in ((client, server, "upload"), (server, client, "download")):
                                print(label, "sampled UDP tx minus peer rx:",
                                      sender["udp_tx_packets"] - receiver["udp_rx_packets"], "packets,",
                                      sender["udp_tx_bytes"] - receiver["udp_rx_bytes"], "bytes")
                            break
                    if time.monotonic() >= deadline:
                        raise AssertionError(f"inconsistent traffic counters: {latest}")
                    time.sleep(0.1)
        except BaseException:
            for path in logs:
                if path.exists():
                    print(path.name, path.read_text(errors="replace")[-4000:], file=sys.stderr)
            raise
        finally:
            origin.shutdown()


if __name__ == "__main__":
    test(str(Path(sys.argv[1]).resolve()))
