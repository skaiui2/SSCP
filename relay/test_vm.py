"""Run from Windows: python relay/test_vm.py USER@VM_IPV4 path/to/sscp-relay.exe

SSH builds a fresh source snapshot in the guest, runs CTest there, and starts
a temporary echo-after-EOF origin and relay. The Windows client then exercises
the actual host-to-guest UDP path. Closing SSH stdin stops the guest services.
"""
import argparse
import base64
import concurrent.futures
import io
import ipaddress
import json
import os
from pathlib import Path
import queue
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading

from test_relay import Origin, ReplyAfterEOF, exchange, port, relay

ROOT = Path(__file__).resolve().parent.parent
READY = "SSCP_GUEST_READY "


def source_bundle():
    files = [ROOT / f for f in ("sscp.c", "sscp.h", "test/common/real_clock.c",
             "test/common/transfer.c", "test/common/transfer.h", "test/virtual/vnet.c",
             "test/virtual/vnet.h", "relay/CMakeLists.txt", "relay/obfs.h", "relay/relay.c",
             "relay/test_obfs.c", "relay/test_pump.c", "relay/test_relay.py", "relay/test_vm.py")]
    for folder in ("lib/include", "lib/src", "test/virtual/compat"):
        files.extend(p for p in (ROOT / folder).rglob("*") if p.is_file() and p.suffix in {".h", ".c"})
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w:gz") as archive:
        for path in files:
            archive.add(path, arcname=path.relative_to(ROOT).as_posix())
    return base64.b64encode(data.getvalue()) + b"\n"


def serve_guest(exe):
    guest_ip = os.environ["SSH_CONNECTION"].split()[2]
    with Origin(("127.0.0.1", 0), ReplyAfterEOF) as origin:
        threading.Thread(target=origin.serve_forever, daemon=True).start()
        udp = port(socket.SOCK_DGRAM)
        try:
            with relay(exe, ["server", guest_ip, udp, "127.0.0.1", origin.server_address[1]],
                       Path("vm-server.log")):
                print(READY + json.dumps({"ip": guest_ip, "port": udp}), flush=True)
                sys.stdin.readline()
        finally:
            origin.shutdown()


def run(host, exe):
    address = host.rsplit("@", 1)[-1]
    ipaddress.IPv4Address(address)
    if host.startswith("-") or not exe.is_file():
        raise ValueError("expected USER@IPv4 and an existing Windows relay executable")
    # Keep the build directory and test logs in the guest for diagnosis.
    command = """set -eu
umask 077
dir=$(mktemp -d "$HOME/sscp-relay-test.XXXXXX")
cd "$dir"
echo "Guest build directory: $dir"
IFS= read -r bundle
printf '%s' "$bundle" | base64 -d | tar xz
cmake -S relay -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
ctest --test-dir build --output-on-failure
exec python3 -u relay/test_vm.py --serve ./build/sscp-relay
"""
    proc = subprocess.Popen(["ssh", "-T", "-o", "ConnectTimeout=8", "-o",
                             "ClearAllForwardings=yes", host, command],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    messages = queue.Queue()

    def output():
        for line in proc.stdout:
            text = line.decode(errors="replace").rstrip()
            print(text, flush=True)
            if text.startswith(READY):
                messages.put(json.loads(text[len(READY):]))
        messages.put(None)

    reader = threading.Thread(target=output, daemon=True)
    reader.start()
    try:
        proc.stdin.write(source_bundle())
        proc.stdin.flush()
        try:
            info = messages.get(timeout=300)
        except queue.Empty as err:
            raise TimeoutError("guest build or readiness timed out") from err
        if info is None:
            raise RuntimeError(f"SSH/guest build exited before ready ({proc.wait()})")
        local = port(socket.SOCK_STREAM)
        with tempfile.TemporaryDirectory() as temp, relay(str(exe), [
                "client", "127.0.0.1", local, address, info["port"]], Path(temp) / "client.log"):
            with concurrent.futures.ThreadPoolExecutor() as pool:
                for result in [pool.submit(exchange, local, n) for n in (16384, 1048593)]:
                    result.result()
            print("PASS Windows -> Ubuntu: 1,064,977 upload bytes and two SHA-256 replies verified",
                  flush=True)
    finally:
        try:
            proc.stdin.close()
        except BrokenPipeError:
            pass
        try:
            proc.wait(timeout=8)
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=4)
        reader.join(timeout=1)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--serve":
        serve_guest(sys.argv[2])
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument("host")
        parser.add_argument("relay", type=Path)
        args = parser.parse_args()
        run(args.host, args.relay.resolve())
