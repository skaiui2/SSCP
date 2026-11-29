#!/usr/bin/env bash
# Standalone Linux Network-Namespace + tc netem + iptables Demo (Tier 3)
# Reproduces qualitative high-loss intercontinental WAN behavior locally on a
# single Linux host (250 ms RTT, 15% bidirectional loss, MTU=1280) with exact
# kernel iptables IP-layer accounting — no VPS or cellular link required.
#
# Usage (requires root / CAP_NET_ADMIN and built sscp-relay binary):
#   sudo SSCP_RELAY=/path/to/sscp-relay ./run_netem_demo.sh
set -euo pipefail

SSCP_RELAY="${SSCP_RELAY:-./build/sscp-relay}"
BYTES="${BYTES:-20971520}"  # 20 MiB
LOSS="${LOSS:-15%}"
ONE_WAY_DELAY="${ONE_WAY_DELAY:-125ms}"
JITTER="${JITTER:-10ms}"
RATE="${RATE:-50mbit}"

cleanup() {
  ip netns del sscp_cli 2>/dev/null || true
  ip netns del sscp_srv 2>/dev/null || true
}
trap cleanup EXIT
cleanup

ip netns add sscp_cli
ip netns add sscp_srv
ip link add veth_cli type veth peer name veth_srv
ip link set veth_cli netns sscp_cli
ip link set veth_srv netns sscp_srv

ip netns exec sscp_cli ip link set lo up
ip netns exec sscp_srv ip link set lo up
ip netns exec sscp_cli ip addr add 10.99.0.2/24 dev veth_cli
ip netns exec sscp_srv ip addr add 10.99.0.1/24 dev veth_srv
ip netns exec sscp_cli ip link set veth_cli mtu 1400 up
ip netns exec sscp_srv ip link set veth_srv mtu 1400 up

# Emulate lossy intercontinental path (250ms RTT, 15% bidirectional loss, 50 Mbps)
ip netns exec sscp_cli tc qdisc add dev veth_cli root netem delay "${ONE_WAY_DELAY}" "${JITTER}" loss "${LOSS}" rate "${RATE}" limit 256
ip netns exec sscp_srv tc qdisc add dev veth_srv root netem delay "${ONE_WAY_DELAY}" "${JITTER}" loss "${LOSS}" rate "${RATE}" limit 256

# Exact kernel IP-layer byte accounting on server namespace
ip netns exec sscp_srv iptables -I INPUT  -p udp --dport 31001 -j ACCEPT
ip netns exec sscp_srv iptables -I OUTPUT -p udp --sport 31001 -j ACCEPT

# Start in-memory 20 MiB HTTP server inside sscp_srv
ip netns exec sscp_srv python3 -c "
import http.server, socketserver
PAYLOAD = b'A' * ${BYTES}
class H(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header('Content-Length', str(len(PAYLOAD)))
        self.end_headers()
        self.wfile.write(PAYLOAD)
    def log_message(self, *a): pass
socketserver.TCPServer.allow_reuse_address = True
with socketserver.TCPServer(('127.0.0.1', 18080), H) as s:
    s.serve_forever()
" &
HTTP_PID=$!

# Start SSCP-PROB relay using exact 9062b8e positional CLI syntax:
#   sscp-relay client|server listen-ip port destination-ip port [cc] [flags]
PSK="demo-ephemeral-artifact-key"
ip netns exec sscp_srv "${SSCP_RELAY}" server 0.0.0.0 31001 127.0.0.1 18080 prob \
  --prob-span 100 --prob-loss 8000 --obfs dtls --pad 32 --psk "${PSK}" &
SRV_PID=$!
sleep 0.4
ip netns exec sscp_cli "${SSCP_RELAY}" client 127.0.0.1 18081 10.99.0.1 31001 prob \
  --prob-span 100 --prob-loss 8000 --obfs dtls --pad 32 --psk "${PSK}" &
CLI_PID=$!
sleep 0.4

ip netns exec sscp_srv iptables -Z
T0=$(date +%s.%N)
GOT=$(ip netns exec sscp_cli curl -sS --max-time 60 -o /dev/null -w "%{size_download}" http://127.0.0.1:18081/test.bin)
T1=$(date +%s.%N)

DL_BYTES=$(ip netns exec sscp_srv iptables -L OUTPUT -vnx | awk '/spt:31001/{print $2; exit}')
UL_BYTES=$(ip netns exec sscp_srv iptables -L INPUT  -vnx | awk '/dpt:31001/{print $2; exit}')

python3 -c "
dt = ${T1} - ${T0}
got = int(${GOT})
ip_tot = int(${DL_BYTES}) + int(${UL_BYTES})
gp = got * 8.0 / (dt * 1e6)
amp = ip_tot / max(got, 1)
print(f'SSCP-PROB (netem 250ms, ${LOSS} loss): delivered={got/1048576:.2f} MiB in {dt:.2f}s => {gp:.2f} Mbit/s, A_delivered={amp:.3f}x (DL={int(${DL_BYTES})/1e6:.2f} MB, UL={int(${UL_BYTES})/1e6:.2f} MB)')
"

kill "${CLI_PID}" "${SRV_PID}" "${HTTP_PID}" 2>/dev/null || true
