#include "ns3/core-module.h"
#include "ns3/error-model.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/queue-disc.h"
#include "ns3/traffic-control-module.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

using namespace ns3;

extern "C" {
int sscp_init(size_t max_streams);
void sscp_timer_process(void);
void sscp_deinit(void);
uint32_t sscp_mss_bytes(void);
uint32_t sscp_cwnd_max_bytes(void);
void *sscp_open(const char *mode, unsigned id, uint64_t bytes,
                uint32_t backlog_bytes, void *tx, void *rx);
int sscp_rx(void *pair, int at_sender, void *data, size_t len);
int sscp_step(void *pair, uint64_t *received);
uint32_t sscp_cwnd_bytes(void *pair);
uint64_t sscp_global_next_timer_us(void);
void sscp_close_pair(void *pair);
#ifdef SSCP_NS3_HAS_KCP
void *kcp_open(const char *mode, unsigned id, uint64_t bytes,
               uint32_t wnd_pkts, void *tx, void *rx);
int kcp_rx(void *pair, int at_sender, void *data, size_t len);
int kcp_step(void *pair, uint64_t *received);
uint32_t kcp_cwnd_bytes(void *pair);
void kcp_close_pair(void *pair);
#endif
}

enum class ProtoKind { SSCP, TCP, KCP };

static bool IsValidMode(const std::string &m)
{
    if (m == "sscp-prob" || m == "sscp-cubic" || m == "sscp-aimd" ||
        m == "tcp-bbr" || m == "tcp-cubic" || m == "tcp-reno")
        return true;
#ifdef SSCP_NS3_HAS_KCP
    if (m == "kcp-nocc")
        return true;
#endif
    return false;
}

static ProtoKind ModeKind(const std::string &m)
{
    if (m.rfind("sscp-", 0) == 0) return ProtoKind::SSCP;
    if (m.rfind("kcp-", 0) == 0) return ProtoKind::KCP;
    return ProtoKind::TCP;
}

static uint8_t ByteAt(uint64_t off)
{
    return static_cast<uint8_t>((off ^ (off >> 8) ^ (off >> 16) ^ (off >> 24)) & 0xFFU);
}

struct Endpoint {
    uint32_t ip = 0;
    Ptr<Socket> sock;
    Address peer;
};

struct Wire {
    uint64_t tx_pkts = 0, tx_bytes = 0;
    uint64_t qdrops = 0, qdrop_bytes = 0;
    uint64_t rdrops = 0;
    uint64_t steady_tx_pkts = 0, steady_tx_bytes = 0;
    uint64_t steady_qdrops = 0, steady_qdrop_bytes = 0;
    uint64_t steady_rdrops = 0;
};

extern "C" uint64_t lab_now_us()
{
    return static_cast<uint64_t>(Simulator::Now().GetMicroSeconds());
}

extern "C" int lab_send(void *user, const void *data, size_t len)
{
    auto &ep = *static_cast<Endpoint *>(user);
    return ep.sock->SendTo(Create<Packet>(static_cast<const uint8_t *>(data), len), 0, ep.peer);
}

/* Random loss model applied after bottleneck serialization (i.i.d. or GE). */
class LinkErrorModel : public ErrorModel {
public:
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::LinkErrorModel").SetParent<ErrorModel>();
        return tid;
    }
    LinkErrorModel() : m_rng(CreateObject<UniformRandomVariable>()) {}
    void SetIidLoss(double p) { m_iid_p = p; }
    void SetGe(double avg_loss, double burst_ms, double p_bad = 0.90)
    {
        m_ge_enabled = (avg_loss > 0.0 && burst_ms > 0.0);
        if (!m_ge_enabled) return;
        m_ge_p_bad = std::min(0.99, std::max(avg_loss + 0.05, p_bad));
        m_ge_p_good = 0.0;
        m_ge_burst_us = burst_ms * 1000.0;
        double pi_b = avg_loss / m_ge_p_bad;
        m_ge_good_us = m_ge_burst_us * (1.0 - pi_b) / std::max(1e-6, pi_b);
        m_ge_in_bad = false;
        m_ge_last_us = 0;
    }

private:
    bool DoCorrupt(Ptr<Packet>) override
    {
        if (m_ge_enabled) {
            uint64_t now = lab_now_us();
            double dt = (now > m_ge_last_us) ? static_cast<double>(now - m_ge_last_us) : 0.0;
            m_ge_last_us = now;
            if (dt > 0.0) {
                double rate = m_ge_in_bad ? (1.0 / m_ge_burst_us) : (1.0 / m_ge_good_us);
                double p_switch = 1.0 - std::exp(-dt * rate);
                if (m_rng->GetValue(0.0, 1.0) < p_switch) m_ge_in_bad = !m_ge_in_bad;
            }
            double p = m_ge_in_bad ? m_ge_p_bad : m_ge_p_good;
            if (p > 0.0 && m_rng->GetValue(0.0, 1.0) < p) return true;
        }
        if (m_iid_p > 0.0 && m_rng->GetValue(0.0, 1.0) < m_iid_p) return true;
        return false;
    }
    void DoReset() override { m_ge_in_bad = false; m_ge_last_us = 0; }

    Ptr<UniformRandomVariable> m_rng;
    double m_iid_p = 0.0;
    bool m_ge_enabled = false;
    bool m_ge_in_bad = false;
    double m_ge_p_bad = 0.90, m_ge_p_good = 0.0;
    double m_ge_burst_us = 20000.0, m_ge_good_us = 200000.0;
    uint64_t m_ge_last_us = 0;
};

/* Zero-buffer byte token-bucket policer matching SSCP-SWEEP-v1 / netlink.c. */
class PolicerQueueDisc : public QueueDisc {
public:
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::PolicerQueueDisc")
            .SetParent<QueueDisc>()
            .AddConstructor<PolicerQueueDisc>();
        return tid;
    }
    PolicerQueueDisc() : QueueDisc(QueueDiscSizePolicy::SINGLE_INTERNAL_QUEUE) {}
    void Configure(double rate_mbps, double burst_bytes)
    {
        m_rate_bps = rate_mbps * 125000.0;
        m_burst = burst_bytes;
        m_tokens = burst_bytes;
        m_last_ns = 0;
    }

private:
    bool DoEnqueue(Ptr<QueueDiscItem> item) override
    {
        uint64_t now_ns = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
        if (now_ns > m_last_ns) {
            double dt_s = static_cast<double>(now_ns - m_last_ns) * 1e-9;
            m_tokens = std::min(m_burst, m_tokens + m_rate_bps * dt_s);
            m_last_ns = now_ns;
        }
        double need = static_cast<double>(item->GetSize());
        if (m_tokens < need) {
            DropBeforeEnqueue(item, "Policer exceeded");
            return false;
        }
        m_tokens -= need;
        return GetInternalQueue(0)->Enqueue(item);
    }
    Ptr<QueueDiscItem> DoDequeue() override { return GetInternalQueue(0)->Dequeue(); }
    Ptr<const QueueDiscItem> DoPeek() override { return GetInternalQueue(0)->Peek(); }
    bool CheckConfig() override
    {
        if (GetNInternalQueues() == 0) {
            AddInternalQueue(CreateObjectWithAttributes<DropTailQueue<QueueDiscItem>>(
                "MaxSize", QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, 1024))));
        }
        return true;
    }
    void InitializeParams() override {}

    double m_rate_bps = 0.0;
    double m_burst = 32768.0;
    double m_tokens = 32768.0;
    uint64_t m_last_ns = 0;
};

NS_OBJECT_ENSURE_REGISTERED(PolicerQueueDisc);

/* Post-link stochastic jitter + optional per-flow FIFO clamping via ReceiveCallback. */
struct JitterHook {
    std::string mode = "none";
    double param_ms = 0.0;
    bool preserve_order = false;
    Ptr<UniformRandomVariable> rng;
    Ptr<Ipv4L3Protocol> ipv4;
    std::unordered_map<uint32_t, uint64_t> last_deliv_ns;

    void Install(Ptr<NetDevice> dev, const std::string &m, double ms, bool fifo)
    {
        mode = m;
        param_ms = ms;
        preserve_order = fifo;
        if (mode == "none" || param_ms <= 0.0) return;
        rng = CreateObject<UniformRandomVariable>();
        ipv4 = dev->GetNode()->GetObject<Ipv4L3Protocol>();
        dev->SetReceiveCallback(MakeCallback(&JitterHook::OnReceive, this));
    }

    uint64_t SampleNs()
    {
        double u = std::clamp(rng->GetValue(0.0, 1.0), 1e-12, 1.0 - 1e-12);
        if (mode == "uniform") return static_cast<uint64_t>(u * param_ms * 1e6);
        if (mode == "exp") return static_cast<uint64_t>(-param_ms * 1e6 * std::log(u));
        return 0;
    }

    bool OnReceive(Ptr<NetDevice> dev, Ptr<const Packet> pkt, uint16_t proto, const Address &src)
    {
        if (proto != 0x0800 || !ipv4) return false;
        uint64_t now_ns = static_cast<uint64_t>(Simulator::Now().GetNanoSeconds());
        uint64_t deliv_ns = now_ns + SampleNs();
        if (preserve_order) {
            uint32_t key = 0;
            if (pkt->GetSize() >= 20) {
                Ipv4Header ip;
                pkt->PeekHeader(ip);
                key = ip.GetSource().Get();
            }
            auto &last = last_deliv_ns[key];
            if (deliv_ns < last) deliv_ns = last;
            last = deliv_ns;
        }
        if (deliv_ns <= now_ns) {
            ipv4->Receive(dev, pkt, proto, src, dev->GetAddress(), NetDevice::PACKET_HOST);
            return true;
        }
        Simulator::Schedule(NanoSeconds(deliv_ns - now_ns),
                            &JitterHook::Deliver, this, dev, pkt, proto, src);
        return true;
    }

    void Deliver(Ptr<NetDevice> dev, Ptr<const Packet> pkt, uint16_t proto, Address src)
    {
        ipv4->Receive(dev, pkt, proto, src, dev->GetAddress(), NetDevice::PACKET_HOST);
    }
};

static std::map<uint32_t, Wire> g_wire;
/* Keyed by Packet pointer (NOT GetUid): ns-3 TcpTxBuffer::SplitItems uses
 * CreateFragment(), which shares the same Packet UID across all segments
 * sliced from one Send() buffer, while each in-queue Packet* is distinct. */
static std::unordered_map<const Packet *, uint64_t> g_enq_ptr_us;
static std::vector<uint64_t> g_qdelays_steady_us;
static uint64_t g_steady_start_us = 0;

static bool ExtractSrcIp(Ptr<const Packet> pkt, bool has_ppp, uint32_t &src_ip)
{
    auto c = pkt->Copy();
    if (has_ppp) {
        PppHeader ppp;
        if (c->GetSize() < 2) return false;
        c->RemoveHeader(ppp);
        if (ppp.GetProtocol() != 0x21) return false;
    }
    Ipv4Header ip;
    if (c->GetSize() < 20) return false;
    c->PeekHeader(ip);
    src_ip = ip.GetSource().Get();
    return true;
}

static void OnWirePpp(int kind, Ptr<const Packet> pkt)
{
    uint32_t ip = 0;
    if (!ExtractSrcIp(pkt, true, ip)) return;
    auto it = g_wire.find(ip);
    if (it == g_wire.end()) return;
    if (kind == 0) { ++it->second.tx_pkts; it->second.tx_bytes += pkt->GetSize(); }
    else if (kind == 1) { ++it->second.qdrops; it->second.qdrop_bytes += pkt->GetSize(); }
    else { ++it->second.rdrops; }
}

static void OnQDiscDrop(Ptr<const QueueDiscItem> item)
{
    if (!item || !item->GetPacket()) return;
    g_enq_ptr_us.erase(PeekPointer(item->GetPacket()));
    uint32_t ip = 0;
    if (auto ipv4_item = DynamicCast<const Ipv4QueueDiscItem>(item)) {
        ip = ipv4_item->GetHeader().GetSource().Get();
    } else if (!ExtractSrcIp(item->GetPacket(), false, ip)) {
        return;
    }
    auto it = g_wire.find(ip);
    if (it == g_wire.end()) return;
    ++it->second.qdrops;
    it->second.qdrop_bytes += item->GetSize();
}

static void OnPktEnq(Ptr<const Packet> pkt)
{
    if (pkt) g_enq_ptr_us[PeekPointer(pkt)] = lab_now_us();
}

static void OnPktDeq(Ptr<const Packet> pkt)
{
    if (!pkt) return;
    auto it = g_enq_ptr_us.find(PeekPointer(pkt));
    if (it == g_enq_ptr_us.end()) return;
    uint64_t now = lab_now_us();
    uint64_t d = (now >= it->second) ? (now - it->second) : 0;
    g_enq_ptr_us.erase(it);
    if (now >= g_steady_start_us) g_qdelays_steady_us.push_back(d);
}

static void OnPktDrop(Ptr<const Packet> pkt)
{
    if (pkt) g_enq_ptr_us.erase(PeekPointer(pkt));
}

static void OnQDiscEnq(Ptr<const QueueDiscItem> item) { if (item) OnPktEnq(item->GetPacket()); }
static void OnQDiscDeq(Ptr<const QueueDiscItem> item) { if (item) OnPktDeq(item->GetPacket()); }

struct Flow {
    unsigned id = 0;
    std::string mode;
    ProtoKind kind = ProtoKind::SSCP;
    uint32_t rtt_ms = 180;
    uint64_t start_ms = 0;
    uint64_t target_bytes = 0;
    uint64_t min_high_water = 2ULL << 20;
    uint32_t sscp_backlog = 4U << 20;
    uint32_t kcp_wnd = 2048U;
    bool started = false;
    bool done = false;

    /* SSCP / KCP UDP state */
    void *pair = nullptr;
    Endpoint tx, rx;
    std::vector<uint8_t> buf;
    std::function<void(Flow *)> on_rx;

    /* Native ns-3 TCP state */
    Ptr<Node> tx_node, rx_node;
    Ipv4Address tx_ip, rx_ip;
    uint16_t port = 5001;
    Ptr<Socket> tcp_tx, tcp_listen, tcp_rx;
    uint64_t tcp_sent = 0;
    uint32_t tcp_cwnd_bytes = 0;
    uint32_t tcp_inflight_bytes = 0;
    uint32_t tcp_rwnd_bytes = 0;
    uint32_t tcp_buf_bytes = 64U << 20;
    uint32_t tcp_mss = 1430;
    bool tcp_pumping = false;

    /* Accounting */
    uint64_t received = 0;
    uint64_t steady_base = 0;
    uint64_t last_rx_us = 0;
    uint64_t max_stall_us = 0;
    uint64_t prev_sample_rx = 0;
    std::vector<double> rate_samples_mbps;

    void NoteProgress(uint64_t new_rx)
    {
        uint64_t now = lab_now_us();
        if (new_rx > received) {
            if (last_rx_us > 0 && now > last_rx_us) {
                uint64_t gap = now - last_rx_us;
                if (gap > max_stall_us) max_stall_us = gap;
            }
            last_rx_us = now;
            received = new_rx;
        }
    }

    void UdpRead(Ptr<Socket> s)
    {
        bool got = false;
        while (auto pkt = s->Recv()) {
            if (!started || done) continue;
            buf.resize(pkt->GetSize());
            pkt->CopyData(buf.data(), pkt->GetSize());
            int rc = 0;
            if (kind == ProtoKind::SSCP) {
                rc = sscp_rx(pair, s == tx.sock, buf.data(), buf.size());
            }
#ifdef SSCP_NS3_HAS_KCP
            else if (kind == ProtoKind::KCP) {
                rc = kcp_rx(pair, s == tx.sock, buf.data(), buf.size());
            }
#endif
            if (rc < 0) throw std::runtime_error("UDP transport input failed");
            got = true;
        }
        if (got && on_rx) on_rx(this);
    }

    void UdpStep()
    {
        if (!started || done || kind == ProtoKind::TCP) return;
        uint64_t rx_now = received;
        int rc = 0;
        if (kind == ProtoKind::SSCP) {
            rc = sscp_step(pair, &rx_now);
        }
#ifdef SSCP_NS3_HAS_KCP
        else if (kind == ProtoKind::KCP) {
            rc = kcp_step(pair, &rx_now);
        }
#endif
        if (rc < 0) throw std::runtime_error("transfer integrity failed");
        NoteProgress(rx_now);
        if (rc > 0) done = true;
    }

    void OnTcpCwnd(uint32_t, uint32_t new_val) { tcp_cwnd_bytes = new_val; }
    void OnTcpInFlight(uint32_t, uint32_t new_val) { tcp_inflight_bytes = new_val; }
    void OnTcpRwnd(uint32_t, uint32_t new_val) { tcp_rwnd_bytes = new_val; }

    void TcpPump(Ptr<Socket> s, uint32_t)
    {
        if (!started || done || !s || tcp_pumping) return;
        tcp_pumping = true;
        /* Keep app backlog >= max(min_high_water, 2*cwnd + 256 KiB) so TCP is
         * strictly non-application-limited while preventing 256-flow OOM. */
        uint64_t cwnd_need = 2ULL * static_cast<uint64_t>(tcp_cwnd_bytes) + (256ULL << 10);
        uint64_t high_water = std::max<uint64_t>(min_high_water, cwnd_need);
        while (tcp_sent < target_bytes && (tcp_sent - received) < high_water) {
            uint32_t avail = s->GetTxAvailable();
            if (avail == 0) break;
            uint64_t rem = target_bytes - tcp_sent;
            uint64_t cap_rem = high_water - (tcp_sent - received);
            uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>({rem, cap_rem, avail, 65536ULL}));
            if (chunk < 65536U && chunk < rem && (tcp_sent - received) >= (high_water / 2)) break;
            buf.resize(chunk);
            for (uint32_t i = 0; i < chunk; ++i) buf[i] = ByteAt(tcp_sent + i);
            int sent = s->Send(buf.data(), chunk, 0);
            if (sent <= 0) break;
            tcp_sent += static_cast<uint64_t>(sent);
        }
        tcp_pumping = false;
        if (tcp_sent >= target_bytes && s) {
            s->Close();
        }
    }

    void TcpAccept(Ptr<Socket> s, const Address &)
    {
        tcp_rx = s;
        tcp_rx->SetAttribute("RcvBufSize", UintegerValue(tcp_buf_bytes));
        tcp_rx->SetRecvCallback(MakeCallback(&Flow::TcpRecv, this));
    }

    void TcpRecv(Ptr<Socket> s)
    {
        while (auto pkt = s->Recv()) {
            uint32_t sz = pkt->GetSize();
            if (sz == 0) break;
            buf.resize(sz);
            pkt->CopyData(buf.data(), sz);
            if (received + sz > target_bytes)
                throw std::runtime_error("TCP received excess bytes");
            for (uint32_t i = 0; i < sz; ++i) {
                if (buf[i] != ByteAt(received + i))
                    throw std::runtime_error("TCP payload corruption");
            }
            NoteProgress(received + sz);
            if (received == target_bytes) {
                done = true;
            }
        }
        if (!done && tcp_tx) {
            uint64_t low_water = std::max<uint64_t>(min_high_water / 2,
                                                    static_cast<uint64_t>(tcp_cwnd_bytes) + (128ULL << 10));
            if (tcp_sent < target_bytes && (tcp_sent - received) < low_water) {
                TcpPump(tcp_tx, tcp_tx->GetTxAvailable());
            }
        }
    }

    void StartTcp()
    {
        tcp_listen = Socket::CreateSocket(rx_node, TcpSocketFactory::GetTypeId());
        auto lbase = DynamicCast<TcpSocketBase>(tcp_listen);
        lbase->SetAttribute("RcvBufSize", UintegerValue(tcp_buf_bytes));
        lbase->SetAttribute("SndBufSize", UintegerValue(tcp_buf_bytes));
        lbase->SetAttribute("SegmentSize", UintegerValue(tcp_mss));
        lbase->SetAttribute("DelAckCount", UintegerValue(2));
        lbase->SetAttribute("DelAckTimeout", TimeValue(MilliSeconds(40)));
        if (tcp_listen->Bind(InetSocketAddress(rx_ip, port)) < 0)
            throw std::runtime_error("TCP bind failed");
        tcp_listen->Listen();
        tcp_listen->SetAcceptCallback(
            MakeNullCallback<bool, Ptr<Socket>, const Address &>(),
            MakeCallback(&Flow::TcpAccept, this));

        tcp_tx = Socket::CreateSocket(tx_node, TcpSocketFactory::GetTypeId());
        auto sbase = DynamicCast<TcpSocketBase>(tcp_tx);
        if (mode == "tcp-bbr") {
            sbase->SetCongestionControlAlgorithm(CreateObject<TcpBbr>());
            sbase->SetPacingStatus(true);
        } else if (mode == "tcp-cubic") {
            sbase->SetCongestionControlAlgorithm(CreateObject<TcpCubic>());
            sbase->SetPacingStatus(false);
        } else {
            sbase->SetCongestionControlAlgorithm(CreateObject<TcpLinuxReno>());
            sbase->SetPacingStatus(false);
        }
        sbase->SetRecoveryAlgorithm(CreateObject<TcpPrrRecovery>());
        sbase->SetAttribute("SndBufSize", UintegerValue(tcp_buf_bytes));
        sbase->SetAttribute("RcvBufSize", UintegerValue(tcp_buf_bytes));
        sbase->SetAttribute("SegmentSize", UintegerValue(tcp_mss));
        sbase->SetAttribute("DelAckCount", UintegerValue(2));
        sbase->SetAttribute("DelAckTimeout", TimeValue(MilliSeconds(40)));
        sbase->TraceConnectWithoutContext("CongestionWindow", MakeCallback(&Flow::OnTcpCwnd, this));
        sbase->TraceConnectWithoutContext("BytesInFlight", MakeCallback(&Flow::OnTcpInFlight, this));
        sbase->TraceConnectWithoutContext("RWND", MakeCallback(&Flow::OnTcpRwnd, this));

        tcp_tx->Bind(InetSocketAddress(tx_ip, 0));
        tcp_tx->SetSendCallback(MakeCallback(&Flow::TcpPump, this));
        tcp_tx->SetConnectCallback(
            MakeCallback(&Flow::TcpConnected, this),
            MakeNullCallback<void, Ptr<Socket>>());
        started = true;
        last_rx_us = lab_now_us();
        tcp_tx->Connect(InetSocketAddress(rx_ip, port));
    }

    void TcpConnected(Ptr<Socket> s) { TcpPump(s, s->GetTxAvailable()); }

    uint32_t CwndBytes() const
    {
        if (done) return 0;
        if (kind == ProtoKind::TCP) return tcp_cwnd_bytes;
        if (!pair) return 0;
        if (kind == ProtoKind::SSCP) return sscp_cwnd_bytes(pair);
#ifdef SSCP_NS3_HAS_KCP
        if (kind == ProtoKind::KCP) return kcp_cwnd_bytes(pair);
#endif
        return 0;
    }

    ~Flow()
    {
        if (pair) {
            if (kind == ProtoKind::SSCP) sscp_close_pair(pair);
#ifdef SSCP_NS3_HAS_KCP
            else if (kind == ProtoKind::KCP) kcp_close_pair(pair);
#endif
        }
        if (tx.sock) tx.sock->Close();
        if (rx.sock) rx.sock->Close();
        if (tcp_tx) tcp_tx->Close();
        if (tcp_rx) tcp_rx->Close();
        if (tcp_listen) tcp_listen->Close();
    }
};

struct Lab {
    uint32_t sample_ms = 1000;
    uint32_t duration_s = 60;
    bool any_kcp = false;
    std::deque<Flow> flows;
    std::ofstream csv;
    EventId sscp_ev;
    EventId kcp_ev;
    EventId sine_ev;
    uint64_t sscp_ev_us = std::numeric_limits<uint64_t>::max();
    Ptr<PointToPointNetDevice> bn_tx_dev;
    double sine_base_mbps = 0.0;
    double sine_alpha = 0.0;
    double sine_period_s = 0.0;
    uint32_t sine_step_ms = 50;
    uint64_t last_sample_us = 0;

    void StartFlow(unsigned i)
    {
        Flow &f = flows[i];
        if (f.kind == ProtoKind::TCP) {
            f.StartTcp();
            return;
        }
        if (f.kind == ProtoKind::SSCP) {
            f.pair = sscp_open(f.mode.c_str(), i, f.target_bytes, f.sscp_backlog, &f.tx, &f.rx);
        }
#ifdef SSCP_NS3_HAS_KCP
        else if (f.kind == ProtoKind::KCP) {
            f.pair = kcp_open(f.mode.c_str(), i, f.target_bytes, f.kcp_wnd, &f.tx, &f.rx);
        }
#endif
        if (!f.pair) throw std::runtime_error("transport open failed");
        f.started = true;
        f.last_rx_us = lab_now_us();
        f.UdpStep();
        if (f.kind == ProtoKind::SSCP) ScheduleSscp(false);
    }

    void ScheduleSscp(bool after_fire)
    {
        uint64_t best = sscp_global_next_timer_us();
        if (best == UINT64_MAX) {
            Simulator::Cancel(sscp_ev);
            sscp_ev_us = best;
            return;
        }
        if (after_fire && best == 0) best = 1;
        best += lab_now_us();
        if (sscp_ev.IsPending() && best == sscp_ev_us) return;
        Simulator::Cancel(sscp_ev);
        sscp_ev_us = best;
        Time target = MicroSeconds(best), now = Simulator::Now();
        sscp_ev = (target > now) ? Simulator::Schedule(target - now, &Lab::SscpFire, this)
                                 : Simulator::ScheduleNow(&Lab::SscpFire, this);
    }

    void SscpFire()
    {
        sscp_ev_us = std::numeric_limits<uint64_t>::max();
        sscp_timer_process();
        for (auto &f : flows)
            if (f.kind == ProtoKind::SSCP) f.UdpStep();
        ScheduleSscp(true);
    }

    void KcpTick()
    {
        for (auto &f : flows)
            if (f.kind == ProtoKind::KCP) f.UdpStep();
        if (lab_now_us() + 10000ULL <= static_cast<uint64_t>(duration_s) * 1000000ULL) {
            kcp_ev = Simulator::Schedule(MilliSeconds(10), &Lab::KcpTick, this);
        }
    }

    void SineTick()
    {
        double t_s = static_cast<double>(lab_now_us()) * 1e-6;
        double rate = sine_base_mbps * (1.0 + sine_alpha * std::sin(2.0 * 3.14159265358979323846 * t_s / sine_period_s));
        rate = std::max(0.1, rate);
        bn_tx_dev->SetDataRate(DataRate(static_cast<uint64_t>(rate * 1e6)));
        if (lab_now_us() + sine_step_ms * 1000ULL <= static_cast<uint64_t>(duration_s) * 1000000ULL) {
            sine_ev = Simulator::Schedule(MilliSeconds(sine_step_ms), &Lab::SineTick, this);
        }
    }

    void Sample()
    {
        uint64_t now = lab_now_us();
        last_sample_us = now;
        double dt_s = static_cast<double>(sample_ms) / 1000.0;
        for (auto &f : flows) {
            if (now > g_steady_start_us && f.started) {
                uint64_t delta = (f.received >= f.prev_sample_rx) ? (f.received - f.prev_sample_rx) : 0;
                f.rate_samples_mbps.push_back(static_cast<double>(delta) * 8.0 / (dt_s * 1e6));
            }
            f.prev_sample_rx = f.received;
            if (csv) {
                const auto &w = g_wire.at(f.tx.ip);
                csv << now << ',' << f.id << ',' << f.mode << ',' << f.received << ','
                    << (w.qdrops + w.rdrops) << ',' << f.CwndBytes() << ','
                    << f.tcp_inflight_bytes << ',' << f.tcp_rwnd_bytes << '\n';
            }
        }
        if (now + sample_ms * 1000ULL <= static_cast<uint64_t>(duration_s) * 1000000ULL) {
            Simulator::Schedule(MilliSeconds(sample_ms), &Lab::Sample, this);
        }
    }
};

static NetDeviceContainer MakeP2P(Ptr<Node> a, Ptr<Node> b, uint32_t mbps, Time delay,
                                  uint32_t q_pkts, bool disable_fc)
{
    PointToPointHelper p2p;
    if (disable_fc) p2p.DisableFlowControl();
    p2p.SetDeviceAttribute("DataRate", DataRateValue(DataRate(mbps * 1000000ULL)));
    p2p.SetChannelAttribute("Delay", TimeValue(delay));
    p2p.SetQueue("ns3::DropTailQueue", "MaxSize",
                 QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, q_pkts)));
    return p2p.Install(a, b);
}

static double PctMs(const std::vector<uint64_t> &v, double p)
{
    if (v.empty()) return 0.0;
    size_t idx = static_cast<size_t>(p * static_cast<double>(v.size() - 1));
    return static_cast<double>(v[idx]) / 1000.0;
}

static double ComputeCoV(const std::vector<double> &v)
{
    if (v.size() < 2) return 0.0;
    double mean = 0.0;
    for (double x : v) mean += x;
    mean /= static_cast<double>(v.size());
    if (mean <= 1e-9) return 0.0;
    double var = 0.0;
    for (double x : v) var += (x - mean) * (x - mean);
    var /= static_cast<double>(v.size());
    return std::sqrt(var) / mean;
}

int main(int argc, char **argv)
{
    std::string mode = "sscp-prob", mode2, qmode = "droptail", csv_path, pcap_prefix;
    std::string jitter_mode = "none", rev_jitter_mode = "none", bw_schedule;
    uint32_t flows_n = 1, mbps = 50, rev_mbps = 0, rtt_ms = 180, rtt2_ms = 0;
    uint32_t queue_pkts = 0, policer_burst = 0, run = 1, duration_s = 0, steady_s = 0, stagger_ms = 0;
    uint32_t tcp_buf_mib = 64, tcp_mss = 0, kcp_wnd = 2048;
    uint32_t preserve_order = 0, rev_preserve_order = 0;
    uint64_t mib = 2048;
    double qbdp = 1.0, loss_pct = 0.0, ge_loss_pct = 0.0, ge_burst_ms = 20.0;
    double rev_loss_pct = 0.0, rev_ge_loss_pct = 0.0, rev_ge_burst_ms = 20.0;
    double jitter_ms = 0.0, rev_jitter_ms = 0.0;
    double sine_period_s = 0.0, sine_alpha = 0.5;

    CommandLine cli;
    cli.AddValue("mode", "sscp-prob|sscp-cubic|sscp-aimd|tcp-bbr|tcp-cubic|tcp-reno|kcp-nocc", mode);
    cli.AddValue("mode2", "Optional second protocol for 50/50 coexistence (odd flow IDs)", mode2);
    cli.AddValue("flows", "Number of long-lived flows (1..256)", flows_n);
    cli.AddValue("mbps", "Forward bottleneck bandwidth (Mbps)", mbps);
    cli.AddValue("rev-mbps", "Reverse bottleneck bandwidth (Mbps, 0=same as mbps)", rev_mbps);
    cli.AddValue("rtt", "Base propagation RTT (ms)", rtt_ms);
    cli.AddValue("rtt2", "Optional odd-flow RTT for heterogeneous RTT fairness (ms)", rtt2_ms);
    cli.AddValue("qmode", "droptail | fqcodel | pie | policer", qmode);
    cli.AddValue("queue", "Explicit bottleneck queue limit in packets (0=use --qbdp)", queue_pkts);
    cli.AddValue("qbdp", "Queue limit in multiples of BDP (e.g., 0.1..16.0)", qbdp);
    cli.AddValue("policer-burst", "Policer token-bucket burst in bytes (enables qmode=policer)", policer_burst);
    cli.AddValue("loss", "Forward random i.i.d. packet loss (%)", loss_pct);
    cli.AddValue("ge-loss", "Forward Gilbert-Elliott average burst loss (%)", ge_loss_pct);
    cli.AddValue("ge-burst-ms", "Forward GE mean bad-state burst duration (ms)", ge_burst_ms);
    cli.AddValue("rev-loss", "Reverse random i.i.d. packet loss (%)", rev_loss_pct);
    cli.AddValue("rev-ge-loss", "Reverse Gilbert-Elliott average burst loss (%)", rev_ge_loss_pct);
    cli.AddValue("rev-ge-burst-ms", "Reverse GE mean bad-state burst duration (ms)", rev_ge_burst_ms);
    cli.AddValue("jitter-mode", "Forward jitter distribution: none|uniform|exp", jitter_mode);
    cli.AddValue("jitter-ms", "Forward jitter scale (ms)", jitter_ms);
    cli.AddValue("preserve-order", "Forward per-flow FIFO clamping under jitter (0|1)", preserve_order);
    cli.AddValue("rev-jitter-mode", "Reverse jitter distribution: none|uniform|exp", rev_jitter_mode);
    cli.AddValue("rev-jitter-ms", "Reverse jitter scale (ms)", rev_jitter_ms);
    cli.AddValue("rev-preserve-order", "Reverse per-flow FIFO clamping under jitter (0|1)", rev_preserve_order);
    cli.AddValue("sine-period-s", "M7 periodic sinusoidal capacity period in seconds (0=off)", sine_period_s);
    cli.AddValue("sine-alpha", "M7 sinusoidal capacity modulation depth (default 0.5)", sine_alpha);
    cli.AddValue("bw-schedule", "M8 step capacity schedule: comma-separated t_ms:mbps pairs", bw_schedule);
    cli.AddValue("duration", "Total simulation duration in seconds (0=auto)", duration_s);
    cli.AddValue("steady", "Steady-state measurement start in seconds (0=auto)", steady_s);
    cli.AddValue("stagger-ms", "Launch interval between consecutive long flows (ms)", stagger_ms);
    cli.AddValue("mib", "Payload bytes per long flow in MiB", mib);
    cli.AddValue("tcp-buf-mib", "TCP SndBufSize/RcvBufSize in MiB (default 64)", tcp_buf_mib);
    cli.AddValue("mss", "TCP SegmentSize in bytes (0=match SSCP_MSS)", tcp_mss);
    cli.AddValue("kcp-wnd", "KCP snd_wnd in segments (default 2048)", kcp_wnd);
    cli.AddValue("run", "ns-3 RNG run number", run);
    cli.AddValue("csv", "Optional timeseries CSV path", csv_path);
    cli.AddValue("pcap", "Optional PCAP prefix on bottleneck link", pcap_prefix);
    cli.Parse(argc, argv);

    if (policer_burst > 0) qmode = "policer";
    if (!IsValidMode(mode)) { std::cerr << "Invalid --mode\n"; return 1; }
    if (!mode2.empty() && !IsValidMode(mode2)) { std::cerr << "Invalid --mode2\n"; return 1; }
    if (flows_n == 0 || flows_n > 256) { std::cerr << "Invalid --flows (1..256)\n"; return 1; }
    if ((!mode2.empty() || rtt2_ms) && flows_n % 2) {
        std::cerr << "Grouped tests require even flow counts\n"; return 1;
    }
    if (qmode != "droptail" && qmode != "fqcodel" && qmode != "pie" && qmode != "policer") return 1;
    if (qmode == "policer" && policer_burst == 0) policer_burst = 32768U;
    if (jitter_mode != "none" && jitter_mode != "uniform" && jitter_mode != "exp") return 1;
    if (rev_jitter_mode != "none" && rev_jitter_mode != "uniform" && rev_jitter_mode != "exp") return 1;
    if (loss_pct > 0 && ge_loss_pct > 0) return 1;
    if (rev_loss_pct > 0 && rev_ge_loss_pct > 0) return 1;
    if (sine_period_s > 0.0 && (sine_alpha <= 0.0 || sine_alpha >= 0.99 || qmode == "policer")) return 1;
    if (rev_mbps == 0) rev_mbps = mbps;
    if (tcp_mss == 0) tcp_mss = sscp_mss_bytes();

    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(tcp_buf_mib << 20));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(tcp_buf_mib << 20));
    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(tcp_mss));
    Config::SetDefault("ns3::TcpSocket::DelAckCount", UintegerValue(2));
    Config::SetDefault("ns3::TcpSocket::DelAckTimeout", TimeValue(MilliSeconds(40)));
    Config::SetDefault("ns3::TcpSocket::DataRetries", UintegerValue(15));
    Config::SetDefault("ns3::TcpSocketBase::MinRto", TimeValue(MilliSeconds(200)));
    Config::SetDefault("ns3::TcpSocketBase::ClockGranularity", TimeValue(MilliSeconds(200)));
    Config::SetDefault("ns3::TcpSocketBase::Sack", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::Timestamp", BooleanValue(true));
    Config::SetDefault("ns3::TcpSocketBase::WindowScaling", BooleanValue(true));

    uint32_t max_rtt = std::max(rtt_ms, rtt2_ms);
    if (duration_s == 0) {
        if (sine_period_s > 0.0) {
            duration_s = static_cast<uint32_t>(std::ceil(8.0 * sine_period_s));
        } else {
            duration_s = std::max<uint32_t>(60U, static_cast<uint32_t>(std::ceil(300.0 * max_rtt / 1000.0)));
        }
    }
    if (steady_s == 0) {
        if (sine_period_s > 0.0) {
            steady_s = static_cast<uint32_t>(std::ceil(2.0 * sine_period_s));
        } else {
            steady_s = std::max<uint32_t>(20U, duration_s / 3U);
        }
    }
    if (steady_s >= duration_s) { std::cerr << "--steady must be < --duration\n"; return 1; }
    g_steady_start_us = static_cast<uint64_t>(steady_s) * 1000000ULL;

    double bdp_bytes = (static_cast<double>(mbps) * 1e6 / 8.0) * (static_cast<double>(max_rtt) / 1000.0);
    double bdp_pkts = bdp_bytes / 1500.0;
    if (queue_pkts == 0) {
        queue_pkts = std::max<uint32_t>(4U, static_cast<uint32_t>(std::llround(bdp_pkts * qbdp)));
    }
    /* Scale minimum app backlog per flow safely to avoid 256-flow OOM while keeping >= 4*BDP/N */
    double bdp_per_flow = bdp_bytes / static_cast<double>(flows_n);
    uint64_t min_hw = static_cast<uint64_t>(std::clamp(4.0 * bdp_per_flow, 262144.0, 2097152.0));
    uint32_t sscp_backlog = (flows_n >= 32U)
        ? static_cast<uint32_t>(std::clamp(4.0 * bdp_per_flow, 262144.0, 4194304.0))
        : (4U << 20);
    /* Ensure per-flow byte budget always exceeds 2x peak link capacity over full duration */
    double peak_mbps = static_cast<double>(mbps) * (sine_period_s > 0.0 ? (1.0 + sine_alpha) : 1.0);
    uint64_t min_mib = static_cast<uint64_t>(std::ceil(2.0 * (peak_mbps * 1e6 / 8.0) * duration_s / 1048576.0)) + 256ULL;
    if (mib < min_mib) mib = min_mib;

    std::cout << "config,mode=" << mode
              << ",mode2=" << (mode2.empty() ? "none" : mode2)
              << ",flows=" << flows_n
              << ",mbps=" << mbps
              << ",rev_mbps=" << rev_mbps
              << ",rtt=" << rtt_ms
              << ",rtt2=" << rtt2_ms
              << ",qmode=" << qmode
              << ",queue_pkts=" << queue_pkts
              << ",policer_burst=" << policer_burst
              << ",bdp_pkts=" << std::fixed << std::setprecision(1) << bdp_pkts
              << ",loss=" << loss_pct
              << ",ge_loss=" << ge_loss_pct
              << ",ge_burst_ms=" << ge_burst_ms
              << ",rev_loss=" << rev_loss_pct
              << ",rev_ge_loss=" << rev_ge_loss_pct
              << ",jitter_mode=" << jitter_mode
              << ",jitter_ms=" << jitter_ms
              << ",preserve_order=" << preserve_order
              << ",rev_jitter_mode=" << rev_jitter_mode
              << ",rev_jitter_ms=" << rev_jitter_ms
              << ",sine_period_s=" << sine_period_s
              << ",sine_alpha=" << sine_alpha
              << ",duration=" << duration_s
              << ",steady=" << steady_s
              << ",sscp_cwnd_max=" << sscp_cwnd_max_bytes()
              << ",tcp_buf=" << (tcp_buf_mib << 20)
              << ",tcp_mss=" << tcp_mss
              << ",kcp_wnd=" << kcp_wnd
              << ",stagger_ms=" << stagger_ms
              << ",mib=" << mib
              << ",run=" << run << '\n';

    RngSeedManager::SetSeed(1);
    RngSeedManager::SetRun(run);

    NodeContainer routers{2};
    InternetStackHelper().Install(routers);
    Ipv4AddressHelper iph;
    iph.SetBase("10.0.0.0", "255.255.255.252");

    uint32_t base_bn_rtt = (rtt2_ms > 0) ? std::min(rtt_ms, rtt2_ms) : rtt_ms;
    bool use_qdisc = (qmode == "fqcodel" || qmode == "pie" || qmode == "policer");
    uint32_t dev_q = use_qdisc ? 1U : queue_pkts;
    uint32_t wire_mbps = (qmode == "policer") ? 10000U : mbps;
    auto bn = MakeP2P(routers.Get(0), routers.Get(1), wire_mbps, MilliSeconds(base_bn_rtt) / 2,
                      dev_q, !use_qdisc);
    auto tx_dev = DynamicCast<PointToPointNetDevice>(bn.Get(0));
    auto rx_dev = DynamicCast<PointToPointNetDevice>(bn.Get(1));
    if (rev_mbps != wire_mbps) {
        rx_dev->SetDataRate(DataRate(rev_mbps * 1000000ULL));
    }

    if (use_qdisc) {
        TrafficControlHelper tch;
        if (qmode == "fqcodel") {
            tch.SetRootQueueDisc("ns3::FqCoDelQueueDisc",
                                 "MaxSize", QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, queue_pkts)));
        } else if (qmode == "pie") {
            tch.SetRootQueueDisc("ns3::PieQueueDisc",
                                 "MaxSize", QueueSizeValue(QueueSize(QueueSizeUnit::PACKETS, queue_pkts)));
        } else {
            tch.SetRootQueueDisc("ns3::PolicerQueueDisc");
        }
        auto qdiscs = tch.Install(bn.Get(0));
        auto qd = qdiscs.Get(0);
        if (qmode == "policer") {
            DynamicCast<PolicerQueueDisc>(qd)->Configure(static_cast<double>(mbps),
                                                         static_cast<double>(policer_burst));
        }
        qd->TraceConnectWithoutContext("Enqueue", MakeCallback(&OnQDiscEnq));
        qd->TraceConnectWithoutContext("Dequeue", MakeCallback(&OnQDiscDeq));
        qd->TraceConnectWithoutContext("Drop", MakeCallback(&OnQDiscDrop));
        tx_dev->TraceConnectWithoutContext("PhyTxBegin", MakeBoundCallback(&OnWirePpp, 0));
        rx_dev->TraceConnectWithoutContext("PhyRxDrop", MakeBoundCallback(&OnWirePpp, 2));
    } else {
        if (routers.Get(0)->GetObject<TrafficControlLayer>()->GetRootQueueDiscOnDevice(bn.Get(0)))
            throw std::runtime_error("unexpected root qdisc on droptail bottleneck");
        tx_dev->TraceConnectWithoutContext("PhyTxBegin", MakeBoundCallback(&OnWirePpp, 0));
        tx_dev->TraceConnectWithoutContext("MacTxDrop", MakeBoundCallback(&OnWirePpp, 1));
        rx_dev->TraceConnectWithoutContext("PhyRxDrop", MakeBoundCallback(&OnWirePpp, 2));
        tx_dev->GetQueue()->TraceConnectWithoutContext("Enqueue", MakeCallback(&OnPktEnq));
        tx_dev->GetQueue()->TraceConnectWithoutContext("Dequeue", MakeCallback(&OnPktDeq));
        tx_dev->GetQueue()->TraceConnectWithoutContext("Drop", MakeCallback(&OnPktDrop));
    }

    auto core = iph.Assign(bn);
    if (!pcap_prefix.empty()) {
        PointToPointHelper().EnablePcap(pcap_prefix, bn.Get(0), true);
    }

    auto em = CreateObject<LinkErrorModel>();
    em->SetIidLoss(loss_pct / 100.0);
    if (ge_loss_pct > 0.0) em->SetGe(ge_loss_pct / 100.0, ge_burst_ms);
    rx_dev->SetReceiveErrorModel(em);

    if (rev_loss_pct > 0.0 || rev_ge_loss_pct > 0.0) {
        auto rev_em = CreateObject<LinkErrorModel>();
        rev_em->SetIidLoss(rev_loss_pct / 100.0);
        if (rev_ge_loss_pct > 0.0) rev_em->SetGe(rev_ge_loss_pct / 100.0, rev_ge_burst_ms);
        tx_dev->SetReceiveErrorModel(rev_em);
    }

    JitterHook fwd_jitter, rev_jitter;
    fwd_jitter.Install(rx_dev, jitter_mode, jitter_ms, preserve_order != 0);
    rev_jitter.Install(tx_dev, rev_jitter_mode, rev_jitter_ms, rev_preserve_order != 0);

    Lab lab;
    lab.duration_s = duration_s;
    lab.bn_tx_dev = tx_dev;
    if (sine_period_s > 0.0) {
        lab.sample_ms = std::max<uint32_t>(50U, std::min<uint32_t>(200U,
            static_cast<uint32_t>(std::floor(sine_period_s * 1000.0 / 32.0))));
        /* Make steady and duration exact multiples of sample_ms */
        while (lab.sample_ms > 10U &&
               ((steady_s * 1000U) % lab.sample_ms != 0U || (duration_s * 1000U) % lab.sample_ms != 0U)) {
            --lab.sample_ms;
        }
        lab.sine_base_mbps = static_cast<double>(mbps);
        lab.sine_alpha = sine_alpha;
        lab.sine_period_s = sine_period_s;
        lab.sine_step_ms = std::max<uint32_t>(10U, std::min<uint32_t>(50U,
            static_cast<uint32_t>(std::floor(sine_period_s * 1000.0 / 64.0))));
    } else if (!bw_schedule.empty() || stagger_ms > 0) {
        lab.sample_ms = 100U;
    } else {
        lab.sample_ms = std::max<uint32_t>(100U, std::min<uint32_t>(1000U, 10U * base_bn_rtt));
    }

    if (!csv_path.empty()) {
        lab.csv.open(csv_path);
        lab.csv << "us,flow_id,mode,received,drops,cwnd_bytes,tcp_inflight,tcp_rwnd\n";
    }

    bool any_sscp = (ModeKind(mode) == ProtoKind::SSCP) ||
                    (!mode2.empty() && ModeKind(mode2) == ProtoKind::SSCP);
    lab.any_kcp = (ModeKind(mode) == ProtoKind::KCP) ||
                  (!mode2.empty() && ModeKind(mode2) == ProtoKind::KCP);
    if (any_sscp && sscp_init(4 * flows_n + 32)) return 1;

    Ipv4StaticRoutingHelper routing;
    auto add_flow = [&](unsigned idx, const std::string &fmode, uint32_t frtt_ms,
                        uint64_t fstart_ms, uint64_t fbytes) {
        Flow &f = lab.flows.emplace_back();
        f.id = idx;
        f.mode = fmode;
        f.kind = ModeKind(fmode);
        f.rtt_ms = frtt_ms;
        f.start_ms = fstart_ms;
        f.target_bytes = fbytes;
        f.min_high_water = min_hw;
        f.sscp_backlog = sscp_backlog;
        f.kcp_wnd = kcp_wnd;
        f.tcp_buf_bytes = tcp_buf_mib << 20;
        f.tcp_mss = tcp_mss;
        f.port = static_cast<uint16_t>(5001 + idx);
        if (f.kind == ProtoKind::SSCP) {
            f.on_rx = [&lab](Flow *fl) { fl->UdpStep(); lab.ScheduleSscp(false); };
        } else if (f.kind == ProtoKind::KCP) {
            f.on_rx = [](Flow *fl) { fl->UdpStep(); };
        }

        NodeContainer leaves(2);
        InternetStackHelper().Install(leaves);
        uint32_t extra_rtt = (frtt_ms > base_bn_rtt) ? (frtt_ms - base_bn_rtt) : 0;
        Ipv4Address ip[2];
        for (unsigned s = 0; s < 2; ++s) {
            iph.NewNetwork();
            Time edge_delay = (s == 0 && extra_rtt > 0) ? (MilliSeconds(extra_rtt) / 2) : NanoSeconds(0);
            auto edge = iph.Assign(MakeP2P(leaves.Get(s), routers.Get(s), 10000, edge_delay, 8192, true));
            ip[s] = edge.GetAddress(0);
            routing.GetStaticRouting(leaves.Get(s)->GetObject<Ipv4>())->SetDefaultRoute(edge.GetAddress(1), 1);
            auto other = routers.Get(1 - s)->GetObject<Ipv4>();
            routing.GetStaticRouting(other)->AddHostRouteTo(
                ip[s], core.GetAddress(s), other->GetInterfaceForDevice(bn.Get(1 - s)));
        }
        g_wire[ip[0].Get()] = {};
        f.tx.ip = ip[0].Get();
        f.rx.ip = ip[1].Get();
        f.tx_node = leaves.Get(0);
        f.rx_node = leaves.Get(1);
        f.tx_ip = ip[0];
        f.rx_ip = ip[1];

        if (f.kind != ProtoKind::TCP) {
            auto bind_udp = [&](Endpoint &ep, Ptr<Node> n, Ipv4Address loc, Ipv4Address rem) {
                ep.peer = InetSocketAddress(rem, f.port);
                ep.sock = Socket::CreateSocket(n, UdpSocketFactory::GetTypeId());
                if (ep.sock->Bind(InetSocketAddress(loc, f.port)) < 0)
                    throw std::runtime_error("UDP bind failed");
                ep.sock->SetRecvCallback(MakeCallback(&Flow::UdpRead, &f));
            };
            bind_udp(f.tx, leaves.Get(0), ip[0], ip[1]);
            bind_udp(f.rx, leaves.Get(1), ip[1], ip[0]);
        }

        std::cout << "protocol," << idx << ',' << f.mode << ',' << f.rtt_ms << ','
                  << f.start_ms << ',' << f.target_bytes << '\n';
        Simulator::Schedule(MilliSeconds(fstart_ms), &Lab::StartFlow, &lab, idx);
    };

    for (unsigned i = 0; i < flows_n; ++i) {
        bool pick_second = !mode2.empty() && (i & 1U);
        std::string fmode = pick_second ? mode2 : mode;
        uint32_t frtt = (rtt2_ms > 0 && (i & 1U)) ? rtt2_ms : rtt_ms;
        uint64_t fstart = static_cast<uint64_t>(i) * stagger_ms;
        add_flow(i, fmode, frtt, fstart, mib << 20);
    }

    Simulator::Schedule(Seconds(steady_s), [&lab] {
        for (auto &f : lab.flows) {
            f.steady_base = f.received;
            f.prev_sample_rx = f.received;
        }
        for (auto &kv : g_wire) {
            kv.second.steady_tx_pkts = kv.second.tx_pkts;
            kv.second.steady_tx_bytes = kv.second.tx_bytes;
            kv.second.steady_qdrops = kv.second.qdrops;
            kv.second.steady_qdrop_bytes = kv.second.qdrop_bytes;
            kv.second.steady_rdrops = kv.second.rdrops;
        }
    });
    if (!bw_schedule.empty()) {
        size_t pos = 0;
        while (pos < bw_schedule.size()) {
            size_t comma = bw_schedule.find(',', pos);
            std::string part = bw_schedule.substr(pos, comma == std::string::npos ? comma : comma - pos);
            size_t colon = part.find(':');
            if (colon != std::string::npos) {
                uint64_t t_ms = std::stoull(part.substr(0, colon));
                double r_mbps = std::max(0.1, std::stod(part.substr(colon + 1)));
                Simulator::Schedule(MilliSeconds(t_ms), [tx_dev, r_mbps] {
                    tx_dev->SetDataRate(DataRate(static_cast<uint64_t>(r_mbps * 1e6)));
                });
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
    }
    if (lab.any_kcp) {
        lab.kcp_ev = Simulator::Schedule(MilliSeconds(10), &Lab::KcpTick, &lab);
    }
    if (sine_period_s > 0.0) {
        lab.sine_ev = Simulator::ScheduleNow(&Lab::SineTick, &lab);
    }
    Simulator::Schedule(MilliSeconds(lab.sample_ms), &Lab::Sample, &lab);
    Simulator::Stop(Seconds(duration_s));
    Simulator::Run();

    if (lab_now_us() != static_cast<uint64_t>(duration_s) * 1000000ULL)
        throw std::runtime_error("incomplete simulation");
    if (lab.last_sample_us < static_cast<uint64_t>(duration_s) * 1000000ULL &&
        duration_s * 1000ULL % lab.sample_ms == 0)
        lab.Sample();
    for (const auto &f : lab.flows) {
        if (!f.started || f.done || f.received >= f.target_bytes)
            throw std::runtime_error("long flow did not cover measurement interval");
        const auto &w = g_wire.at(f.tx.ip);
        uint64_t st_tx_pkts = (w.tx_pkts >= w.steady_tx_pkts) ? (w.tx_pkts - w.steady_tx_pkts) : w.tx_pkts;
        uint64_t st_tx_bytes = (w.tx_bytes >= w.steady_tx_bytes) ? (w.tx_bytes - w.steady_tx_bytes) : w.tx_bytes;
        uint64_t st_qdrops = (w.qdrops >= w.steady_qdrops) ? (w.qdrops - w.steady_qdrops) : w.qdrops;
        uint64_t st_qdrop_bytes = (w.qdrop_bytes >= w.steady_qdrop_bytes) ? (w.qdrop_bytes - w.steady_qdrop_bytes) : w.qdrop_bytes;
        uint64_t st_rdrops = (w.rdrops >= w.steady_rdrops) ? (w.rdrops - w.steady_rdrops) : w.rdrops;
        std::cout << "flow," << f.id << ',' << f.mode << ',' << f.rtt_ms << ','
                  << f.start_ms << ',' << f.steady_base << ',' << f.received << ','
                  << st_tx_pkts << ',' << st_tx_bytes << ',' << st_qdrops << ','
                  << st_qdrop_bytes << ',' << st_rdrops << ',' << std::setprecision(10)
                  << ComputeCoV(f.rate_samples_mbps) << ',' << f.max_stall_us / 1000.0 << '\n';
    }
    auto &qv = g_qdelays_steady_us;
    std::sort(qv.begin(), qv.end());
    std::cout << "queue_ms," << PctMs(qv, 0.50) << ',' << PctMs(qv, 0.95) << ','
              << PctMs(qv, 0.99) << ',' << lab_now_us() << ',' << qv.size() << '\n';
    Simulator::Cancel(lab.sscp_ev);
    Simulator::Cancel(lab.kcp_ev);
    Simulator::Cancel(lab.sine_ev);

    lab.flows.clear();
    if (any_sscp) sscp_deinit();
    Simulator::Destroy();
    g_enq_ptr_us.clear();
    g_wire.clear();
    return 0;
}
