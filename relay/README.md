# SSCP relay

The relay forwards a fixed TCP destination over IPv4 UDP. Each accepted TCP
connection has its own SSCP stream. Both peers use the same relay build
and compatible SSCP source. The current implementation supports 256 concurrent
connections per process; the first deployment targets one Windows client.

## Build and run the regressions

From the repository root on Linux, or in a Windows shell with CMake and MinGW
on PATH:

```sh
cmake -S relay -B build-relay -DCMAKE_BUILD_TYPE=Release
cmake --build build-relay -j
ctest --test-dir build-relay --output-on-failure
```

The socket test verifies concurrent round trips, data integrity, TCP half-close,
cancellation followed by a new connection, TCP byte totals and per-process UDP
packet/byte bounds. It reports the two endpoints' UDP counter differences
separately for each direction. The virtual test exercises the same frame pumps
and SSCP core with short TCP writes and deterministic packet loss.

To build and test on an Ubuntu guest and then test the Windows-to-guest path,
run the following in the Windows repository root. Substitute the guest SSH
login and the actual Windows build path. Python, SSH and a Linux C toolchain
with CMake are required. SSH performs its normal host-key and login checks.

```powershell
python relay/test_vm.py USER@VM_IPV4 build-relay/sscp-relay.exe
```

The script sends the source snapshot through SSH, builds in a fresh directory
under the guest's home, runs both CTest cases on Linux, and starts a temporary
origin and UDP relay. Windows sends two concurrent uploads and checks the
returned bodies and SHA-256 digests. The Linux build and CTest logs stay in
the printed directory. The SSH session closes the test services on completion.

## Verify VMess independently

```powershell
$xray = "$env:USERPROFILE\Documents\v2rayN-windows-64-SelfContained\bin\xray\xray.exe"
python relay/test_vmess.py build-relay/sscp-relay.exe $xray
```

Two temporary Xray instances use a generated VMess identity and loopback
listeners. The test sends an HTTP request through SOCKS, VMess, the two relays,
and a local HTTP origin. A byte-for-byte match verifies delivery. Add
`--check-config` to validate only the two configurations.

## Connect the two programs

Use an IPv4 address and decimal port for each endpoint. The optional congestion
control argument selects `aimd` (default), `prob`, `prob-gated` (paper-aligned
3-packet backlog-vetoed SACK-gap gate + 2-RTT binomial excess-loss likelihood),
or `cubic` on **that sender**.

```text
sscp-relay server LOCAL_UDP_IP UDP_PORT DEST_TCP_IP DEST_TCP_PORT [aimd|prob|prob-gated|cubic] [--psk KEY] [--obfs dtls|tls] [--pad 0..64] [--trace FILE]
sscp-relay client LOCAL_TCP_IP TCP_PORT REMOTE_UDP_IP REMOTE_UDP_PORT [aimd|prob|prob-gated|cubic] [--psk KEY] [--obfs dtls|tls] [--pad 0..64] [--trace FILE]
```

- `--psk KEY`: pre-shared key. Without `--obfs`, prepends a 4-byte key-derived
  anti-scan tag (`1460 + 4 = 1464` UDP payload). With `--obfs`, derives
  direction-separated 256-bit keys and salts via FIPS 180-4 SHA-256.
- `--obfs dtls|tls`: full-packet RFC 8439 ChaCha20-Poly1305 AEAD encryption of
  the entire SSCP datagram (header + payload) inside a DTLS 1.2 (`17 fe fd`) or
  TLS 1.2 (`17 03 03`) Application Data record header, with OS CSPRNG boot_id +
  48-bit sequence nonce and a 64-bit sliding anti-replay window. Requires
  `--psk`. Invalid, tampered, reflected, or replayed packets are silently
  dropped before reaching `sscp_input` and counted in `udp_dropped_auth`.
- `--pad 0..64`: optional encrypted random padding (0..N bytes) appended to
  small packets (< 256 B) inside the AEAD ciphertext to blur ACK length patterns.
- `--trace FILE`: optional CSV telemetry log sampled every 100 ms (plus on
  `prob-gated` mode switches and stream close). Columns:
  `tick_ms,event,flow_id,cc,srtt,rtt_base,rtt_sample,rto,cwnd,flight,ssthresh,q_u16,cc_phase,prob_active,mode_switches,recent_ppm,live_ppm,tcp_read,tcp_written,udp_tx_bytes,udp_rx_bytes`.
- UDP socket `SO_RCVBUF` and `SO_SNDBUF` are requested at 4 MiB on startup.

For example, place a VMess/TCP inbound at `127.0.0.1:31002` on Linux. Bind
the Linux relay to port 31001 and point its TCP destination to that inbound.
On Windows, bind the client relay to `127.0.0.1:31000` and point its UDP
destination at the Linux server and port 31001 with matching `--psk`. In v2rayN
use a second VMess profile with TCP transport, matching credentials, and address
`127.0.0.1:31000`. When using TUN, verify that the relay's uplink reaches the
remote peer on the intended interface. The active mKCP profile remains available
for comparisons.

VMess security covers the application stream. `--psk` prevents unsolicited UDP
scans from allocating SSCP streams, while leaving SSCP headers unencrypted.

## Measure traffic

The program emits cumulative JSON statistics once per second and on stream
cleanup. `tcp_read_bytes` and `tcp_written_bytes` count bytes at the local TCP
boundary, including any VMess overhead if VMess is in use. `udp_tx_bytes` and
`udp_rx_bytes` count UDP **payload** in that process, including complete SSCP
headers, optional 4-byte PSK tags, control packets, and retransmissions.
`udp_dropped_auth` counts datagrams rejected by `--psk`. Counters start at zero
on restart. For total IP usage compare both transports at the same interface
and layer.
