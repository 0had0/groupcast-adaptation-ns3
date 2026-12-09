// molina_galan_eval.cc
//
// 5G-LENA ns-3 reproduction of Section VI & VII of:
//   A. Molina-Galan, J. Gozalvez, B. Coll-Perales,
//   "A Selective Re-Evaluation Mechanism for 5G NR V2X Mode 2 Communications,"
//   IEEE Trans. Vehicular Technology, vol. 75, no. 2, pp. 2939-2951, Feb. 2026.
//
// Builds an exact 5 km, 6-lane, 70 km/h highway with 50 or 100 veh/km (250 or 500 UEs),
// 20 MHz @ 5.9 GHz, mu=1 (30 kHz SCS), 4 subchannels x 12 RBs, MCS 13 (NrEesmIrT1),
// T0=2200 slots, Tproc0=1, T1=2, T2min=2, T2=PDB, T3=5, N=2 blind Retx, Pk=0, Min-RRI,
// and records PDR, PDR-Re-evaluation, WR (LRR/SR/URR), ReRR, PCR, +3 dB iterations,
// SRO quantiles, and latency CDF across (none | standard | selective) re-evaluation modes.

#include "ns3/antenna-module.h"
#include "ns3/applications-module.h"
#include "ns3/buildings-helper.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/lte-ue-rrc.h"
#include "ns3/mobility-module.h"
#include "ns3/nr-amc.h"
#include "ns3/nr-module.h"
#include "ns3/nr-sl-ue-mac-scheduler-fixed-mcs.h"
#include "ns3/point-to-point-epc-helper.h"
#include "ns3/three-gpp-propagation-loss-model.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <ns3/spectrum-channel.h>
#include <ns3/spectrum-transmit-filter.h>

#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("MolinaGalanEval");

/**
 * \brief Fast physical range filter for SpectrumChannel to skip channel matrix
 *        allocation/update for distant vehicle pairs (> maxRangeM).
 */
class RangeSpectrumTransmitFilter : public SpectrumTransmitFilter
{
  public:
    static TypeId GetTypeId()
    {
        static TypeId tid = TypeId("ns3::RangeSpectrumTransmitFilter")
                                .SetParent<SpectrumTransmitFilter>()
                                .AddConstructor<RangeSpectrumTransmitFilter>();
        return tid;
    }

    void SetMaxRange(double rangeM)
    {
        m_maxRangeM = rangeM;
        m_maxRangeSq = rangeM * rangeM;
    }

  protected:
    int64_t DoAssignStreams(int64_t stream) override
    {
        return 0;
    }

  private:
    bool DoFilter(Ptr<const SpectrumSignalParameters> params,
                  Ptr<const SpectrumPhy> receiverPhy) override
    {
        if (m_maxRangeM <= 0.0)
        {
            return false;
        }
        auto txMob = params->txPhy ? params->txPhy->GetMobility() : nullptr;
        auto rxMob = receiverPhy ? receiverPhy->GetMobility() : nullptr;
        if (!txMob || !rxMob)
        {
            return false;
        }
        const Vector a = txMob->GetPosition();
        const Vector b = rxMob->GetPosition();
        const double dx = a.x - b.x;
        if (std::abs(dx) > m_maxRangeM)
        {
            return true;
        }
        const double dy = a.y - b.y;
        const double dz = a.z - b.z;
        return (dx * dx + dy * dy + dz * dz) > m_maxRangeSq;
    }

    double m_maxRangeM{0.0};
    double m_maxRangeSq{0.0};
};

NS_OBJECT_ENSURE_REGISTERED(RangeSpectrumTransmitFilter);

// ---------------------------------------------------------------------------
// 1. Zero-wire-byte Tag carrying (txNodeId, seqNum, genTimeNs, appBytes)
// ---------------------------------------------------------------------------
class MolTbTag : public Tag
{
  public:
    MolTbTag() = default;
    MolTbTag(uint32_t txNode, uint32_t seq, int64_t genNs, uint32_t bytes)
        : m_txNode(txNode),
          m_seq(seq),
          m_genNs(genNs),
          m_bytes(bytes)
    {
    }

    static TypeId GetTypeId()
    {
        static TypeId tid =
            TypeId("ns3::MolTbTag").SetParent<Tag>().AddConstructor<MolTbTag>();
        return tid;
    }

    TypeId GetInstanceTypeId() const override
    {
        return GetTypeId();
    }

    uint32_t GetSerializedSize() const override
    {
        return 20;
    }

    void Serialize(TagBuffer i) const override
    {
        i.WriteU32(m_txNode);
        i.WriteU32(m_seq);
        i.WriteU64(static_cast<uint64_t>(m_genNs));
        i.WriteU32(m_bytes);
    }

    void Deserialize(TagBuffer i) override
    {
        m_txNode = i.ReadU32();
        m_seq = i.ReadU32();
        m_genNs = static_cast<int64_t>(i.ReadU64());
        m_bytes = i.ReadU32();
    }

    void Print(std::ostream& os) const override
    {
        os << "tx=" << m_txNode << " seq=" << m_seq << " genNs=" << m_genNs << " bytes=" << m_bytes;
    }

    uint32_t m_txNode{0};
    uint32_t m_seq{0};
    int64_t m_genNs{0};
    uint32_t m_bytes{0};
};

NS_OBJECT_ENSURE_REGISTERED(MolTbTag);

// ---------------------------------------------------------------------------
// 2. Traffic Generator App matching Section VI (aperiodic & periodic variable)
// ---------------------------------------------------------------------------
class MolinaTrafficApp : public Application
{
  public:
    using TxNotifyCb = std::function<void(uint32_t nodeId, uint32_t seq, Time genTime, uint32_t appBytes)>;

    MolinaTrafficApp() = default;

    void Setup(Address peer,
               bool isPeriodic,
               double baseOrPeriodMs,
               uint32_t nodeId,
               int64_t stream,
               TxNotifyCb onTx)
    {
        m_peer = peer;
        m_isPeriodic = isPeriodic;
        m_baseMs = baseOrPeriodMs;
        m_nodeId = nodeId;
        m_onTx = std::move(onTx);

        m_sizeRng = CreateObject<UniformRandomVariable>();
        m_sizeRng->SetStream(stream);
        m_expRng = CreateObject<ExponentialRandomVariable>();
        m_expRng->SetStream(stream + 1);
        m_expRng->SetAttribute("Mean", DoubleValue(m_baseMs));
        m_periodicIdx = m_sizeRng->GetInteger(0, 4);
    }

  private:
    void StartApplication() override
    {
        if (!m_socket)
        {
            m_socket = Socket::CreateSocket(GetNode(), UdpSocketFactory::GetTypeId());
            m_socket->Bind();
            m_socket->Connect(m_peer);
            m_socket->SetAllowBroadcast(true);
            m_socket->ShutdownRecv();
        }
        // First transmission immediately at staggered app start time
        ScheduleNext(Seconds(0));
    }

    void StopApplication() override
    {
        if (m_event.IsPending())
        {
            Simulator::Cancel(m_event);
        }
        if (m_socket)
        {
            m_socket->Close();
            m_socket = nullptr;
        }
    }

    void SendOne()
    {
        if (!m_socket)
        {
            return;
        }
        uint32_t bytes = 200;
        if (m_isPeriodic)
        {
            static constexpr uint32_t kPeriodicPattern[5] = {300, 190, 190, 190, 190};
            bytes = kPeriodicPattern[m_periodicIdx];
            m_periodicIdx = (m_periodicIdx + 1) % 5;
        }
        else
        {
            const uint32_t idx = m_sizeRng->GetInteger(0, 5);
            bytes = 200u * (idx + 1u); // {200, 400, 600, 800, 1000, 1200}
        }

        const uint32_t seq = m_nextSeq++;
        const Time now = Simulator::Now();
        Ptr<Packet> p = Create<Packet>(bytes);
        p->AddByteTag(MolTbTag(m_nodeId, seq, now.GetNanoSeconds(), bytes));
        m_socket->Send(p);
        if (m_onTx)
        {
            m_onTx(m_nodeId, seq, now, bytes);
        }

        double delayMs = m_baseMs;
        if (!m_isPeriodic)
        {
            delayMs += m_expRng->GetValue();
        }
        ScheduleNext(Seconds(delayMs / 1000.0));
    }

    void ScheduleNext(Time delay)
    {
        m_event = Simulator::Schedule(delay, &MolinaTrafficApp::SendOne, this);
    }

    Ptr<Socket> m_socket;
    Address m_peer;
    bool m_isPeriodic{false};
    double m_baseMs{50.0};
    uint32_t m_nodeId{0};
    uint32_t m_nextSeq{1};
    uint32_t m_periodicIdx{0};
    Ptr<UniformRandomVariable> m_sizeRng;
    Ptr<ExponentialRandomVariable> m_expRng;
    EventId m_event;
    TxNotifyCb m_onTx;
};

// ---------------------------------------------------------------------------
// 3. Metrics & Per-TB Lifecycle State (bounded RAM, O(1) RX deduplication)
// ---------------------------------------------------------------------------
struct PeriodRecord
{
    uint64_t origM1{0};
    uint64_t origM2{0};
    uint64_t curM1{0};
    uint64_t curM2{0};
    bool hasM2{false};
    bool reEvalDetected{false};
    bool replacedAny{false};
    bool wasReplaced1{false};
    bool wasReplaced2{false};
    bool spsRepeat{false}; // true if period >= 1 following an earlier TX in the same SPS grant
};

struct ActiveTbRecord
{
    uint32_t txNode{0};
    uint32_t seq{0};
    Time genTime{};
    Vector txPos{};
    bool inRoi{false};
    bool afterMeasStart{false};
    bool hadReEvalDetection{false};
    uint64_t origM1{0};
    uint64_t origM2{0};
    uint64_t tx1Slot{0};
    uint64_t tx2Slot{0};
    bool hasTx1{false};
    bool hasTx2{false};
    uint16_t subchStart1{0};
    uint16_t subchStart2{0};
    uint16_t subchLen{1};
    std::vector<uint8_t> rxFlags; // bit0=decodedOk, bit1=collidedTx1, bit2=collidedTx2, bit3=rxBusyOnSlot
    bool finalized{false};
};

struct SlotTxEntry
{
    uint32_t txNode{0};
    uint16_t subchStart{0};
    uint16_t subchLen{1};
};

struct PendingSpsExpectation
{
    uint64_t expectedNdiSlot{0};
    uint8_t harqId{0};
};

struct UeState
{
    uint32_t nodeId{0};
    uint16_t rnti{0};
    std::deque<std::pair<uint32_t, Time>> pendingAppTbs;
    std::map<uint8_t, std::deque<PeriodRecord>> periodsByHarq;
    std::map<uint8_t, std::shared_ptr<ActiveTbRecord>> activeTbByHarq;
    std::map<uint64_t, std::shared_ptr<ActiveTbRecord>> tbByTxSlot;
    std::deque<PendingSpsExpectation> expectedSpsRepeats;
    bool hasLastSpsExpectation{false};
    PendingSpsExpectation lastSpsExpectation{};
};

struct SimMetrics
{
    uint32_t numUEs{250};
    double highwayLenM{5000.0};
    double roiMinX{1000.0};
    double roiMaxX{4000.0};
    double measStartS{2.5};
    double slotPeriodMs{0.5};
    uint16_t rriSlots{100};
    bool isPeriodic{false};
    NodeContainer nodes;
    Ptr<ThreeGppPropagationLossModel> propagationLoss;

    std::vector<UeState> ues;
    std::vector<uint32_t> lastSeenSeqFlat; // size = numUEs * numUEs
    std::unordered_map<uint16_t, uint32_t> rntiToNode;
    std::unordered_map<uint64_t, std::vector<SlotTxEntry>> activeTxPerSlot;
    std::unordered_map<uint64_t, std::vector<uint32_t>> activeTxNodesInSlot;

    static constexpr int kNumDistBins = 10; // 0..100, ..., 900..1000 m
    std::array<uint64_t, kNumDistBins> expectedPairs{};
    std::array<uint64_t, kNumDistBins> decodedPairs{};
    std::array<uint64_t, kNumDistBins> reEvalExpectedPairs{};
    std::array<uint64_t, kNumDistBins> reEvalDecodedPairs{};
    std::array<uint64_t, kNumDistBins> collisionLostPairs{};
    std::array<uint64_t, kNumDistBins> outageLostPairs{};

    // Reservation / re-evaluation / SRO / relaxation / latency counters (after measStart)
    uint64_t totalSpsReservedNewTb{0};
    uint64_t lrrCount{0};
    uint64_t srCount{0};
    uint64_t urrCount{0};
    uint64_t utilizedReservedCount{0};

    uint64_t totalScheduledTbsRoi{0};
    uint64_t reEvalDetectedTbsRoi{0};
    uint64_t reEvalReplacedTbsRoi{0};
    uint64_t reEvalCheckEvents{0};
    uint64_t reEvalDetectionEvents{0};
    uint64_t reEvalExecutedEvents{0};
    uint64_t reEvalSuppressedEvents{0};

    std::vector<int> step6Iterations;
    std::vector<double> sroMsValues;
    std::vector<double> latenciesMs;

    static int DistBin(double distM)
    {
        if (distM <= 0.0 || distM >= 1000.0)
        {
            return -1;
        }
        return static_cast<int>(std::floor(distM / 100.0));
    }

    uint64_t NowNorm() const
    {
        return static_cast<uint64_t>(std::llround(Simulator::Now().GetSeconds() * 2000.0));
    }

    static uint64_t SfnToNorm(uint32_t frame, uint8_t sf, uint16_t slot, uint8_t mu)
    {
        return SfnSf(frame, sf, slot, mu).Normalize();
    }

    bool IsRxLinkAboveSensitivity(uint32_t txNode, uint32_t rxNode) const
    {
        if (!propagationLoss)
        {
            return true;
        }
        auto txMob = nodes.Get(txNode)->GetObject<MobilityModel>();
        auto rxMob = nodes.Get(rxNode)->GetObject<MobilityModel>();
        const double rxPowerDbm = propagationLoss->CalcRxPower(23.0, txMob, rxMob);
        // -103.5 dBm sensitivity threshold (Section VI)
        return rxPowerDbm >= -103.5;
    }

    void ResolveExpiredExpectations(UeState& u, uint64_t upToSlotNorm)
    {
        while (!u.expectedSpsRepeats.empty() &&
               u.expectedSpsRepeats.front().expectedNdiSlot < upToSlotNorm)
        {
            u.expectedSpsRepeats.pop_front();
            // If we reach here without matching a scheduled TX, SR, or LRR, it's an URR!
            ++urrCount;
        }
    }

    void OnAppTx(uint32_t nodeId, uint32_t seq, Time genTime, uint32_t)
    {
        ues[nodeId].pendingAppTbs.emplace_back(seq, genTime);
    }

    void OnSensingReport(uint32_t,
                         const NrSlUeMac::SensingTraceReport& report,
                         const std::list<SlResourceInfo>&,
                         const std::list<SensingData>&,
                         const std::list<SfnSf>&)
    {
        if (Simulator::Now().GetSeconds() < measStartS)
        {
            return;
        }
        const int iters = (report.m_finalRsrpThreshold - report.m_initialRsrpThreshold) / 3 + 1;
        step6Iterations.push_back(std::max(1, iters));
    }

    void OnGrantCreated(uint32_t nodeId, const NrSlUeMacScheduler::GrantInfo& grant, uint16_t)
    {
        if (grant.slotAllocations.empty())
        {
            return;
        }
        auto& q = ues[nodeId].periodsByHarq[grant.harqId];
        // Build period list cleanly from NDI=1 anchors
        auto it = grant.slotAllocations.begin();
        bool firstPeriod = true;
        while (it != grant.slotAllocations.end())
        {
            if (it->ndi != 1)
            {
                ++it;
                continue;
            }
            PeriodRecord pr;
            pr.origM1 = it->sfn.Normalize();
            pr.curM1 = pr.origM1;
            pr.spsRepeat = (!grant.isDynamic && !firstPeriod);
            auto nextIt = std::next(it);
            if (nextIt != grant.slotAllocations.end() && nextIt->ndi == 0)
            {
                pr.origM2 = nextIt->sfn.Normalize();
                pr.curM2 = pr.origM2;
                pr.hasM2 = true;
                ++nextIt;
            }
            while (nextIt != grant.slotAllocations.end() && nextIt->ndi == 0)
            {
                ++nextIt;
            }
            q.push_back(pr);
            firstPeriod = false;
            it = nextIt;
        }
    }

    void OnReEvalReport(uint32_t nodeId, const NrSlUeMac::ReEvalReport& rep)
    {
        if (rep.checkSfn.Normalize() * (slotPeriodMs / 1000.0) < measStartS)
        {
            return;
        }
        const uint64_t targetNorm = rep.targetSfn.Normalize();
        ++reEvalDetectionEvents;
        if (rep.selectiveSuppressed)
        {
            ++reEvalSuppressedEvents;
        }
        if (rep.replaced)
        {
            ++reEvalExecutedEvents;
        }

        auto& q = ues[nodeId].periodsByHarq[rep.harqId];
        for (auto& pr : q)
        {
            if (pr.curM1 == targetNorm)
            {
                pr.reEvalDetected = true;
                if (rep.replaced)
                {
                    pr.replacedAny = true;
                    pr.wasReplaced1 = true;
                    pr.curM1 = rep.replacementSfn.Normalize();
                    if (pr.hasM2 && pr.curM2 < pr.curM1)
                    {
                        std::swap(pr.curM1, pr.curM2);
                    }
                }
                break;
            }
            if (pr.hasM2 && pr.curM2 == targetNorm)
            {
                pr.reEvalDetected = true;
                if (rep.replaced)
                {
                    pr.replacedAny = true;
                    pr.wasReplaced2 = true;
                    pr.curM2 = rep.replacementSfn.Normalize();
                    if (pr.curM2 < pr.curM1)
                    {
                        std::swap(pr.curM1, pr.curM2);
                    }
                }
                break;
            }
        }
    }

    void OnSpsMisfit(uint32_t nodeId, uint8_t, uint32_t, uint32_t, uint32_t, bool reselected)
    {
        if (!reselected || Simulator::Now().GetSeconds() < measStartS)
        {
            return;
        }
        auto& u = ues[nodeId];
        const uint64_t now = NowNorm();
        ResolveExpiredExpectations(u, now);
        if (!u.expectedSpsRepeats.empty())
        {
            u.expectedSpsRepeats.pop_front();
            ++srCount;
        }
    }

    void OnSpsLatencyMisfit(uint32_t nodeId, uint8_t, Time, Time)
    {
        if (Simulator::Now().GetSeconds() < measStartS)
        {
            return;
        }
        auto& u = ues[nodeId];
        const uint64_t now = NowNorm();
        ResolveExpiredExpectations(u, now);
        if (!u.expectedSpsRepeats.empty())
        {
            u.expectedSpsRepeats.pop_front();
            ++lrrCount;
        }
    }

    void OnPsschScheduling(uint32_t nodeId, const SlPsschUeMacStatParameters& p)
    {
        const uint64_t slotNorm = SfnToNorm(p.frameNum, p.subframeNum, p.slotNum, 1);
        const uint16_t sbStart = p.rbStart / p.subChannelSize;
        const uint16_t sbLen = p.rbLength / p.subChannelSize;
        activeTxPerSlot[slotNorm].push_back({nodeId, sbStart, sbLen});
        activeTxNodesInSlot[slotNorm].push_back(nodeId);

        auto& u = ues[nodeId];
        if (u.rnti == 0 && p.rnti != 0)
        {
            u.rnti = p.rnti;
            rntiToNode[p.rnti] = nodeId;
        }

        const bool inMeas = (Simulator::Now().GetSeconds() >= measStartS);

        if (p.ndi == 1)
        {
            ResolveExpiredExpectations(u, slotNorm);
            while (!u.expectedSpsRepeats.empty() &&
                   u.expectedSpsRepeats.front().expectedNdiSlot <= slotNorm)
            {
                const auto exp = u.expectedSpsRepeats.front();
                u.expectedSpsRepeats.pop_front();
                if (exp.expectedNdiSlot == slotNorm || exp.harqId == p.harqId)
                {
                    if (inMeas)
                    {
                        ++utilizedReservedCount;
                    }
                    break;
                }
                if (inMeas)
                {
                    ++urrCount;
                }
            }

            if (u.pendingAppTbs.empty())
            {
                return;
            }
            const auto [seq, genTime] = u.pendingAppTbs.front();
            u.pendingAppTbs.pop_front();

            // Match PeriodRecord for SRO and re-eval status
            auto& pq = u.periodsByHarq[p.harqId];
            while (!pq.empty() && pq.front().curM1 < slotNorm)
            {
                pq.pop_front();
            }
            PeriodRecord matched{};
            bool hasPeriod = false;
            if (!pq.empty() && pq.front().curM1 == slotNorm)
            {
                matched = pq.front();
                pq.pop_front();
                hasPeriod = true;
            }
            // If another future period exists in pq, expect a future SPS new-TB reservation
            if (inMeas && !pq.empty() && pq.front().spsRepeat)
            {
                ++totalSpsReservedNewTb;
                PendingSpsExpectation exp{pq.front().origM1, p.harqId};
                u.expectedSpsRepeats.push_back(exp);
                u.lastSpsExpectation = exp;
                u.hasLastSpsExpectation = true;
            }

            const Vector txPos = nodes.Get(nodeId)->GetObject<MobilityModel>()->GetPosition();
            const bool inRoi = (txPos.x >= roiMinX && txPos.x <= roiMaxX);
            auto tb = std::make_shared<ActiveTbRecord>();
            tb->txNode = nodeId;
            tb->seq = seq;
            tb->genTime = genTime;
            tb->txPos = txPos;
            tb->inRoi = inRoi;
            tb->afterMeasStart = inMeas;
            tb->hasTx1 = true;
            tb->tx1Slot = slotNorm;
            tb->subchStart1 = sbStart;
            tb->subchLen = sbLen;
            tb->rxFlags.assign(numUEs, 0);
            if (hasPeriod)
            {
                tb->hadReEvalDetection = matched.reEvalDetected;
                tb->origM1 = matched.origM1;
                tb->origM2 = matched.origM2;
                if (inMeas && inRoi)
                {
                    ++totalScheduledTbsRoi;
                    if (matched.reEvalDetected)
                    {
                        ++reEvalDetectedTbsRoi;
                        const double sro1 =
                            (static_cast<double>(slotNorm) - static_cast<double>(matched.origM1)) *
                            slotPeriodMs;
                        sroMsValues.push_back(sro1);
                    }
                    if (matched.replacedAny)
                    {
                        ++reEvalReplacedTbsRoi;
                    }
                }
            }
            u.activeTbByHarq[p.harqId] = tb;
            u.tbByTxSlot[slotNorm] = tb;

            // Schedule finalization cleanly after Retx window (or up to 20 ms)
            Simulator::Schedule(MilliSeconds(20), &SimMetrics::FinalizeTb, this, tb);
        }
        else
        {
            auto itTb = u.activeTbByHarq.find(p.harqId);
            if (itTb != u.activeTbByHarq.end() && !itTb->second->finalized)
            {
                auto& tb = itTb->second;
                tb->hasTx2 = true;
                tb->tx2Slot = slotNorm;
                tb->subchStart2 = sbStart;
                u.tbByTxSlot[slotNorm] = tb;
                if (tb->afterMeasStart && tb->inRoi && tb->hadReEvalDetection && tb->origM2 > 0)
                {
                    const double sro2 =
                        (static_cast<double>(slotNorm) - static_cast<double>(tb->origM2)) *
                        slotPeriodMs;
                    sroMsValues.push_back(sro2);
                }
            }
        }
    }

    void OnRxPscch(uint32_t rxNodeId, const SlRxCtrlPacketTraceParams& p)
    {
        auto itTx = rntiToNode.find(p.m_txRnti);
        if (itTx == rntiToNode.end())
        {
            return;
        }
        const uint32_t txNode = itTx->second;
        const uint64_t slotNorm = SfnToNorm(p.m_frameNum, p.m_subframeNum, p.m_slotNum, 1);
        auto itTb = ues[txNode].tbByTxSlot.find(slotNorm);
        if (itTb == ues[txNode].tbByTxSlot.end() || itTb->second->finalized)
        {
            return;
        }
        auto& tb = itTb->second;
        if (p.m_corrupt)
        {
            const uint8_t bit = (tb->hasTx1 && slotNorm == tb->tx1Slot) ? 2 : 4;
            tb->rxFlags[rxNodeId] |= bit;
        }
    }

    void OnRxPssch(uint32_t rxNodeId, const SlRxDataPacketTraceParams& p)
    {
        auto itTx = rntiToNode.find(p.m_txRnti);
        if (itTx == rntiToNode.end())
        {
            return;
        }
        const uint32_t txNode = itTx->second;
        const uint64_t slotNorm = SfnToNorm(p.m_frameNum, p.m_subframeNum, p.m_slotNum, 1);
        auto itTb = ues[txNode].tbByTxSlot.find(slotNorm);
        if (itTb == ues[txNode].tbByTxSlot.end() || itTb->second->finalized)
        {
            return;
        }
        auto& tb = itTb->second;
        if (p.m_corrupt || p.m_sci2Corrupted)
        {
            const uint8_t bit = (tb->hasTx1 && slotNorm == tb->tx1Slot) ? 2 : 4;
            tb->rxFlags[rxNodeId] |= bit;
        }
    }

    void OnAppRx(uint32_t rxNodeId, Ptr<const Packet> pkt, const Address&)
    {
        MolTbTag tag;
        if (!pkt->FindFirstMatchingByteTag(tag))
        {
            return;
        }
        const uint32_t txNode = tag.m_txNode;
        if (txNode == rxNodeId || txNode >= numUEs || rxNodeId >= numUEs)
        {
            return;
        }
        const std::size_t flatIdx =
            static_cast<std::size_t>(rxNodeId) * numUEs + txNode;
        if (lastSeenSeqFlat[flatIdx] >= tag.m_seq)
        {
            return; // already counted this TB at this RX
        }
        lastSeenSeqFlat[flatIdx] = tag.m_seq;

        // Mark DECODED_OK in the active TB record if still live
        auto itLast = ues[txNode].tbByTxSlot.rbegin();
        for (; itLast != ues[txNode].tbByTxSlot.rend(); ++itLast)
        {
            if (itLast->second->seq == tag.m_seq)
            {
                auto& tb = itLast->second;
                if (!tb->finalized)
                {
                    tb->rxFlags[rxNodeId] |= 1;
                }
                if (tb->afterMeasStart && tb->inRoi)
                {
                    const Vector rxPos = nodes.Get(rxNodeId)->GetObject<MobilityModel>()->GetPosition();
                    const double d = CalculateDistance(tb->txPos, rxPos);
                    if (d > 0.0 && d < 1000.0)
                    {
                        const double latMs =
                            (Simulator::Now() - Time(NanoSeconds(tag.m_genNs))).GetSeconds() *
                            1000.0;
                        latenciesMs.push_back(latMs);
                    }
                }
                break;
            }
        }
    }

    bool HasRbOverlapCollision(uint32_t txNode, uint64_t slotNorm, uint16_t sbStart, uint16_t sbLen) const
    {
        auto it = activeTxPerSlot.find(slotNorm);
        if (it == activeTxPerSlot.end())
        {
            return false;
        }
        for (const auto& entry : it->second)
        {
            if (entry.txNode == txNode)
            {
                continue;
            }
            if (std::max(sbStart, entry.subchStart) <
                std::min<uint16_t>(sbStart + sbLen, entry.subchStart + entry.subchLen))
            {
                return true;
            }
        }
        return false;
    }

    bool WasRxTransmittingInSlot(uint32_t rxNode, uint64_t slotNorm) const
    {
        auto it = activeTxNodesInSlot.find(slotNorm);
        if (it == activeTxNodesInSlot.end())
        {
            return false;
        }
        for (const uint32_t id : it->second)
        {
            if (id == rxNode)
            {
                return true;
            }
        }
        return false;
    }

    void FinalizeTb(std::shared_ptr<ActiveTbRecord> tb)
    {
        if (!tb || tb->finalized)
        {
            return;
        }
        tb->finalized = true;
        // Prune slot table entries for this finished TB
        auto& sMap = ues[tb->txNode].tbByTxSlot;
        if (tb->hasTx1)
        {
            sMap.erase(tb->tx1Slot);
        }
        if (tb->hasTx2)
        {
            sMap.erase(tb->tx2Slot);
        }

        if (!tb->afterMeasStart || !tb->inRoi)
        {
            std::vector<uint8_t>().swap(tb->rxFlags);
            return;
        }

        const bool overlap1 =
            tb->hasTx1 && HasRbOverlapCollision(tb->txNode, tb->tx1Slot, tb->subchStart1, tb->subchLen);
        const bool overlap2 =
            tb->hasTx2 && HasRbOverlapCollision(tb->txNode, tb->tx2Slot, tb->subchStart2, tb->subchLen);

        for (uint32_t rx = 0; rx < numUEs; ++rx)
        {
            if (rx == tb->txNode)
            {
                continue;
            }
            const Vector rxPos = nodes.Get(rx)->GetObject<MobilityModel>()->GetPosition();
            const double d = CalculateDistance(tb->txPos, rxPos);
            const int bin = DistBin(d);
            if (bin < 0)
            {
                continue;
            }

            ++expectedPairs[bin];
            if (tb->hadReEvalDetection)
            {
                ++reEvalExpectedPairs[bin];
            }

            const uint8_t fl = tb->rxFlags[rx];
            if (fl & 1)
            {
                ++decodedPairs[bin];
                if (tb->hadReEvalDetection)
                {
                    ++reEvalDecodedPairs[bin];
                }
            }
            else
            {
                // Classify failed TB reception: collision vs propagation/half-duplex outage
                const bool hd1 = tb->hasTx1 && WasRxTransmittingInSlot(rx, tb->tx1Slot);
                const bool hd2 = tb->hasTx2 && WasRxTransmittingInSlot(rx, tb->tx2Slot);
                const bool bothHd = (hd1 && (!tb->hasTx2 || hd2));
                const bool hadColl1 = (!tb->hasTx1 || (overlap1 && (fl & 2)) || (overlap1 && hd1));
                const bool hadColl2 = (!tb->hasTx2 || (overlap2 && (fl & 4)) || (overlap2 && hd2));
                if (!bothHd && (overlap1 || overlap2) && (hadColl1 && hadColl2) &&
                    IsRxLinkAboveSensitivity(tb->txNode, rx))
                {
                    ++collisionLostPairs[bin];
                }
                else
                {
                    ++outageLostPairs[bin];
                }
            }
        }
        std::vector<uint8_t>().swap(tb->rxFlags);
    }
};

// ---------------------------------------------------------------------------
// 4. Periodic 5 km Highway Wrap-Around Maintenance
// ---------------------------------------------------------------------------
static void
MaintainHighwayWrap(NodeContainer nodes, double highwayLenM, Time period)
{
    for (uint32_t i = 0; i < nodes.GetN(); ++i)
    {
        auto mob = nodes.Get(i)->GetObject<ConstantVelocityMobilityModel>();
        Vector pos = mob->GetPosition();
        Vector vel = mob->GetVelocity();
        bool changed = false;
        while (pos.x >= highwayLenM)
        {
            pos.x -= highwayLenM;
            changed = true;
        }
        while (pos.x < 0.0)
        {
            pos.x += highwayLenM;
            changed = true;
        }
        if (changed)
        {
            mob->SetPosition(pos);
            mob->SetVelocity(vel);
        }
    }
    Simulator::Schedule(period, &MaintainHighwayWrap, nodes, highwayLenM, period);
}

static void
PrintTbSizingTable(uint16_t mcs, uint16_t subchSize, uint16_t symbolsPerSlot)
{
    Ptr<NrAmc> amc = CreateObject<NrAmc>();
    amc->SetDlMode();
    amc->SetAttribute("ErrorModelType", TypeIdValue(NrEesmIrT1::GetTypeId()));
    amc->SetAttribute("AmcModel", EnumValue(NrAmc::ErrorModel));

    std::cout << "=== NrAmc TB Size Check (MCS=" << mcs << ", subchSize=" << subchSize
              << " PRBs, symbols=" << symbolsPerSlot << ", NumRefScPerRb=" << +amc->GetNumRefScPerRb()
              << ") ===\n";
    std::array<uint32_t, 4> cap{};
    for (uint16_t l = 1; l <= 4; ++l)
    {
        uint32_t raw = amc->CalculateTbSize(mcs, 1, subchSize * l * symbolsPerSlot);
        cap[l - 1] = (raw > 5) ? (raw - 5) : 0;
        std::cout << "  L_subch=" << l << ": TB=" << raw << " B, after 5B SCI-2A=" << cap[l - 1]
                  << " B\n";
    }
    const std::array<uint32_t, 8> appSizes = {190, 200, 300, 400, 600, 800, 1000, 1200};
    for (uint32_t appB : appSizes)
    {
        // UDP (8) + IPv4 (20) + PDCP (2) + RLC UM (2) = 32 B
        const uint32_t rlcBuf = appB + 32;
        uint16_t chosen = 4;
        for (uint16_t l = 1; l <= 4; ++l)
        {
            if (cap[l - 1] >= rlcBuf)
            {
                chosen = l;
                break;
            }
        }
        std::cout << "  App=" << std::setw(4) << appB << " B -> RLC=" << std::setw(4) << rlcBuf
                  << " B -> L_subch=" << chosen << "\n";
    }
}

} // namespace ns3

int
main(int argc, char* argv[])
{
    using namespace ns3;
    uint32_t densityVehKm = 50; // 50 or 100 veh/km -> 250 or 500 UEs over 5 km
    std::string trafficType = "aperiodic"; // aperiodic | periodic
    std::string intensity = "medium";      // low | medium | high
    std::string reEvalMode = "selective";  // none | standard | selective
    double simTimeS = 5.0;                 // active measurement seconds after measStart
    double warmupS = 1.25;                 // > T0=1.10s (2200 slots @ mu=1)
    double measStartS = 2.5;               // steady-state measurement start
    uint32_t seed = 1;
    uint32_t numRefScPerRb = 3;
    uint32_t checkTbTable = 0;
    double maxChannelLossDb = 0.0; // optional SpectrumChannel MaxLossDb
    double maxRangeM = 0.0;        // optional TX-RX range cutoff in meters (0 = unlimited)
    std::string outDir = "/Users/hadih/Documents/psfch-dcc-release/results/molina_galan_2026/sim";
    std::string runTag;

    CommandLine cmd(__FILE__);
    cmd.AddValue("densityVehKm", "Vehicle density in veh/km (50 or 100)", densityVehKm);
    cmd.AddValue("trafficType", "aperiodic | periodic", trafficType);
    cmd.AddValue("intensity", "low | medium | high", intensity);
    cmd.AddValue("reEvalMode", "none | standard | selective", reEvalMode);
    cmd.AddValue("simTime", "Measurement duration in seconds", simTimeS);
    cmd.AddValue("warmup", "First traffic TX start time in seconds (>= 1.15)", warmupS);
    cmd.AddValue("measStart", "KPI measurement start time in seconds", measStartS);
    cmd.AddValue("seed", "RNG seed / run index", seed);
    cmd.AddValue("numRefScPerRb", "NrAmc::NumRefScPerRb (default 3 -> exact Fig 3-9 subch map)", numRefScPerRb);
    cmd.AddValue("checkTbTable", "Print TB sizing table and exit (1/0)", checkTbTable);
    cmd.AddValue("maxChannelLossDb", "Optional MultiModelSpectrumChannel MaxLossDb (0 = unlimited)", maxChannelLossDb);
    cmd.AddValue("maxRangeM", "Optional TX-RX physical range cutoff in meters (0 = unlimited)", maxRangeM);
    cmd.AddValue("outDir", "Output directory for CSV results", outDir);
    cmd.AddValue("runTag", "Optional custom output filename prefix", runTag);
    cmd.Parse(argc, argv);

    Config::SetDefault("ns3::NrAmc::NumRefScPerRb", UintegerValue(numRefScPerRb));

    if (checkTbTable)
    {
        PrintTbSizingTable(13, 12, 12);
        return 0;
    }

    const bool isPeriodic = (trafficType == "periodic");
    double baseOrPeriodMs = 50.0;
    uint16_t rriMs = 50;
    if (!isPeriodic)
    {
        if (intensity == "low")
        {
            baseOrPeriodMs = 100.0;
            rriMs = 100;
        }
        else if (intensity == "medium")
        {
            baseOrPeriodMs = 50.0;
            rriMs = 50;
        }
        else if (intensity == "high")
        {
            baseOrPeriodMs = 10.0;
            rriMs = 10;
        }
        else
        {
            NS_ABORT_MSG("Unknown intensity: " << intensity);
        }
    }
    else
    {
        if (intensity == "low")
        {
            baseOrPeriodMs = 200.0;
            rriMs = 200;
        }
        else if (intensity == "medium")
        {
            baseOrPeriodMs = 100.0;
            rriMs = 100;
        }
        else if (intensity == "high")
        {
            baseOrPeriodMs = 20.0;
            rriMs = 20;
        }
        else
        {
            NS_ABORT_MSG("Unknown intensity: " << intensity);
        }
    }

    if (runTag.empty())
    {
        runTag = trafficType + "_" + intensity + "_d" + std::to_string(densityVehKm) + "_" +
                 reEvalMode + "_s" + std::to_string(seed);
    }

    RngSeedManager::SetSeed(seed);
    RngSeedManager::SetRun(seed);

    const uint32_t numUEs = densityVehKm * 5u;
    const double highwayLenM = 5000.0;
    const double speedMs = 70.0 / 3.6; // 70 km/h = 19.4444 m/s
    const Time simStopTime = Seconds(measStartS + simTimeS);

    // Increase RLC UM buffer to ensure packets await reselection without dropping prematurely
    Config::SetDefault("ns3::LteRlcUm::MaxTxBufferSize", UintegerValue(100000));

    // 1. Nodes + 6-lane 5 km Highway Mobility
    NodeContainer ueNodes;
    ueNodes.Create(numUEs);
    MobilityHelper mobility;
    mobility.SetMobilityModel("ns3::ConstantVelocityMobilityModel");
    mobility.Install(ueNodes);

    Ptr<UniformRandomVariable> posRng = CreateObject<UniformRandomVariable>();
    posRng->SetStream(100 + seed * 17);
    const double laneY[6] = {0.0, 4.0, 8.0, 12.0, 16.0, 20.0};
    const double laneDir[6] = {1.0, 1.0, 1.0, -1.0, -1.0, -1.0};
    for (uint32_t i = 0; i < numUEs; ++i)
    {
        const uint32_t lane = i % 6;
        const uint32_t perLane = (numUEs + 5) / 6;
        const uint32_t idxInLane = i / 6;
        const double slotSpan = highwayLenM / static_cast<double>(perLane);
        const double jitter = posRng->GetValue(0.1 * slotSpan, 0.9 * slotSpan);
        const double x = std::fmod(idxInLane * slotSpan + jitter, highwayLenM);
        auto mob = ueNodes.Get(i)->GetObject<ConstantVelocityMobilityModel>();
        mob->SetPosition(Vector(x, laneY[lane], 1.6));
        mob->SetVelocity(Vector(laneDir[lane] * speedMs, 0.0, 0.0));
    }
    Simulator::Schedule(MilliSeconds(100), &MaintainHighwayWrap, ueNodes, highwayLenM, MilliSeconds(100));

    // 2. NR Band & 3GPP TR 37.885 V2V Highway Channel (20 MHz @ 5.9 GHz, mu=1)
    CcBwpCreator ccBwpCreator;
    CcBwpCreator::SimpleOperationBandConf bandConf(5.9e9, 200 /*20 MHz*/, 1, BandwidthPartInfo::V2V_Highway);
    OperationBandInfo bandSl = ccBwpCreator.CreateOperationBandContiguousCc(bandConf);

    Ptr<NrPointToPointEpcHelper> epcHelper = CreateObject<NrPointToPointEpcHelper>();
    Ptr<NrHelper> nrHelper = CreateObject<NrHelper>();
    nrHelper->SetEpcHelper(epcHelper);
    epcHelper->SetAttribute("S1uLinkDelay", TimeValue(MilliSeconds(0)));

    Config::SetDefault("ns3::ThreeGppChannelModel::UpdatePeriod", TimeValue(MilliSeconds(100)));
    nrHelper->SetChannelConditionModelAttribute("UpdatePeriod", TimeValue(MilliSeconds(100)));
    nrHelper->SetPathlossAttribute("ShadowingEnabled", BooleanValue(true));
    if (maxChannelLossDb > 0.0)
    {
        Config::SetDefault("ns3::SpectrumChannel::MaxLossDb", DoubleValue(maxChannelLossDb));
    }
    nrHelper->InitializeOperationBand(&bandSl);

    BandwidthPartInfoPtrVector allBwps = CcBwpCreator::GetAllBwps({bandSl});
    Ptr<ThreeGppPropagationLossModel> propLossModel;
    if (!allBwps.empty())
    {
        if (auto* bwp = allBwps[0].get().get())
        {
            propLossModel = DynamicCast<ThreeGppPropagationLossModel>(bwp->m_propagation);
            if (maxRangeM > 0.0 && bwp->m_channel)
            {
                Ptr<RangeSpectrumTransmitFilter> rangeFilter =
                    CreateObject<RangeSpectrumTransmitFilter>();
                rangeFilter->SetMaxRange(maxRangeM);
                bwp->m_channel->AddSpectrumTransmitFilter(rangeFilter);
            }
        }
    }

    // 3. Antenna, PHY, and MAC (Table I + Section VI exact settings)
    nrHelper->SetUeAntennaAttribute("NumRows", UintegerValue(1));
    nrHelper->SetUeAntennaAttribute("NumColumns", UintegerValue(2));
    nrHelper->SetUeAntennaAttribute("AntennaElement",
                                    PointerValue(CreateObject<IsotropicAntennaModel>()));
    nrHelper->SetUePhyAttribute("TxPower", DoubleValue(23.0));
    nrHelper->SetUePhyAttribute("NoiseFigure", DoubleValue(5.0)); // ~-103.5 dBm PSCCH sensitivity

    const bool enableReEval = (reEvalMode == "standard" || reEvalMode == "selective");
    const bool selectiveOnly = (reEvalMode == "selective");
    if (reEvalMode != "none" && !enableReEval)
    {
        NS_ABORT_MSG("Unknown reEvalMode: " << reEvalMode);
    }

    nrHelper->SetUeMacTypeId(NrSlUeMac::GetTypeId());
    nrHelper->SetUeMacAttribute("EnableSensing", BooleanValue(true));
    nrHelper->SetUeMacAttribute("Tproc0", UintegerValue(1));
    nrHelper->SetUeMacAttribute("T1", UintegerValue(2));
    nrHelper->SetUeMacAttribute("T2", UintegerValue(400)); // up to 200 ms PDB @ mu=1
    nrHelper->SetUeMacAttribute("ActivePoolId", UintegerValue(0));
    nrHelper->SetUeMacAttribute("SlThresPsschRsrp", IntegerValue(-128));
    nrHelper->SetUeMacAttribute("ResourcePercentage", UintegerValue(20));
    nrHelper->SetUeMacAttribute("T3", UintegerValue(5));
    nrHelper->SetUeMacAttribute("EnableReEvaluation", BooleanValue(enableReEval));
    nrHelper->SetUeMacAttribute("EnablePreEmption", BooleanValue(false));
    nrHelper->SetUeMacAttribute("SelectiveReEvaluationRetxOnly", BooleanValue(selectiveOnly));
    nrHelper->SetUeMacAttribute("ReEvalSingleSlotReplacement", BooleanValue(true));
    nrHelper->SetUeMacAttribute("SpsReselectOnMisfit", BooleanValue(true));
    nrHelper->SetUeMacAttribute("SpsReselectOnLatencyMisfit", BooleanValue(true));
    nrHelper->SetUeMacAttribute("SlProjectAnnounced", BooleanValue(true));
    nrHelper->SetUeMacAttribute("SlDynExclusion", BooleanValue(false));
    nrHelper->SetUeMacAttribute("UseTxRntiAsRxSrcL2Id", BooleanValue(true));

    const uint8_t bwpIdSl = 0;
    nrHelper->SetBwpManagerTypeId(TypeId::LookupByName("ns3::NrSlBwpManagerUe"));
    nrHelper->SetUeBwpManagerAlgorithmAttribute("GBR_MC_PUSH_TO_TALK", UintegerValue(bwpIdSl));
    std::set<uint8_t> bwpIdContainer{bwpIdSl};

    BuildingsHelper::Install(ueNodes);
    NetDeviceContainer ueNetDev = nrHelper->InstallUeDevice(ueNodes, allBwps);
    for (auto it = ueNetDev.Begin(); it != ueNetDev.End(); ++it)
    {
        DynamicCast<NrUeNetDevice>(*it)->UpdateConfig();
    }

    int64_t stream = 1000 + static_cast<int64_t>(seed) * 10000;
    stream += nrHelper->AssignStreams(ueNetDev, stream);

    // 4. NrSlHelper: NrEesmIrT1 + MCS 13 + N=2 Blind Retx + Dedicated 100% SL carrier (4x12 RBs)
    Ptr<NrSlHelper> nrSlHelper = CreateObject<NrSlHelper>();
    nrSlHelper->SetEpcHelper(epcHelper);
    nrSlHelper->SetSlErrorModel("ns3::NrEesmIrT1");
    nrSlHelper->SetUeSlAmcAttribute("AmcModel", EnumValue(NrAmc::ErrorModel));
    nrSlHelper->SetNrSlSchedulerTypeId(NrSlUeMacSchedulerFixedMcs::GetTypeId());
    nrSlHelper->SetUeSlSchedulerAttribute("Mcs", UintegerValue(13));
    nrSlHelper->SetUeSlSchedulerAttribute("SciOnEveryTx", BooleanValue(true));
    nrSlHelper->SetUeSlSchedulerAttribute("EnforceSciMax31SlotGap", BooleanValue(true));
    nrSlHelper->SetUeSlSchedulerAttribute("Use12SymbolsWithoutPsfch", BooleanValue(true));
    nrSlHelper->PrepareUeForSidelink(ueNetDev, bwpIdContainer);
    stream += nrSlHelper->AssignStreams(ueNetDev, stream);

    Ptr<NrSlCommResourcePoolFactory> poolFactory = Create<NrSlCommResourcePoolFactory>();
    std::vector<std::bitset<1>> slBitmap(10, std::bitset<1>(1));
    poolFactory->SetSlTimeResources(slBitmap);
    poolFactory->SetSlSensingWindow(1100); // T0 = 2200 slots @ mu=1
    poolFactory->SetSlSelectionWindow(1);  // T2min = 2 slots @ mu=1
    poolFactory->SetSlFreqResourcePscch(10);
    poolFactory->SetSlSubchannelSize(12);  // 4 subchannels x 12 RBs in 20 MHz (55 RBs)
    poolFactory->SetSlMaxNumPerReserve(2); // N=2 TX per TB
    poolFactory->SetSlPsfchPeriod(0);      // blind retransmission (no PSFCH)
    std::list<uint16_t> rriList = {0, 10, 20, 50, 100, 200};
    poolFactory->SetSlResourceReservePeriodList(rriList);
    LteRrcSap::SlResourcePoolNr slPool = poolFactory->CreatePool();

    LteRrcSap::SlResourcePoolIdNr poolId;
    poolId.id = 0;
    LteRrcSap::SlResourcePoolConfigNr poolCfg;
    poolCfg.haveSlResourcePoolConfigNr = true;
    poolCfg.slResourcePoolId = poolId;
    poolCfg.slResourcePool = slPool;
    LteRrcSap::SlBwpPoolConfigCommonNr bwpPoolCfg;
    bwpPoolCfg.slTxPoolSelectedNormal[poolId.id] = poolCfg;

    LteRrcSap::Bwp bwp;
    bwp.numerology = 1;
    bwp.symbolsPerSlots = 14;
    bwp.rbPerRbg = 1;
    bwp.bandwidth = 200;

    LteRrcSap::SlBwpGeneric slBwpGeneric;
    slBwpGeneric.bwp = bwp;
    slBwpGeneric.slLengthSymbols = LteRrcSap::GetSlLengthSymbolsEnum(14);
    slBwpGeneric.slStartSymbol = LteRrcSap::GetSlStartSymbolEnum(0);

    LteRrcSap::SlBwpConfigCommonNr slBwpCfg;
    slBwpCfg.haveSlBwpGeneric = true;
    slBwpCfg.slBwpGeneric = slBwpGeneric;
    slBwpCfg.haveSlBwpPoolConfigCommonNr = true;
    slBwpCfg.slBwpPoolConfigCommonNr = bwpPoolCfg;

    LteRrcSap::SlFreqConfigCommonNr slFreqCfg;
    slFreqCfg.slBwpList[bwpIdSl] = slBwpCfg;

    LteRrcSap::TddUlDlConfigCommon tddCfg;
    tddCfg.tddPattern = "UL|UL|UL|UL|UL|UL|UL|UL|UL|UL|";
    LteRrcSap::SlPreconfigGeneralNr slPreGen;
    slPreGen.slTddConfig = tddCfg;

    LteRrcSap::SlPsschTxParameters psschParams;
    psschParams.slMaxTxTransNumPssch = 2;
    LteRrcSap::SlPsschTxConfigList psschTxList;
    psschTxList.slPsschTxParameters[0] = psschParams;

    LteRrcSap::SlUeSelectedConfig slUeSel;
    slUeSel.slProbResourceKeep = 0.0; // Pk = 0
    slUeSel.slPsschTxConfigList = psschTxList;

    LteRrcSap::SidelinkPreconfigNr slPreConfig;
    slPreConfig.slPreconfigGeneral = slPreGen;
    slPreConfig.slUeSelectedPreConfig = slUeSel;
    slPreConfig.slPreconfigFreqInfoList[0] = slFreqCfg;

    nrSlHelper->InstallNrSlPreConfiguration(ueNetDev, slPreConfig);

    // 5. IP Stack + SL Bearer Activation (single groupcast L2 ID = 254, HARQ disabled -> N=2 blind)
    InternetStackHelper internet;
    internet.Install(ueNodes);
    stream += internet.AssignStreams(ueNodes, stream);
    epcHelper->AssignUeIpv4Address(ueNetDev);

    Ipv4StaticRoutingHelper ipv4RoutingHelper;
    for (uint32_t u = 0; u < numUEs; ++u)
    {
        Ptr<Ipv4StaticRouting> sr =
            ipv4RoutingHelper.GetStaticRouting(ueNodes.Get(u)->GetObject<Ipv4>());
        sr->SetDefaultRoute(epcHelper->GetUeDefaultGatewayAddress(), 1);
    }

    Ipv4Address groupAddr("225.63.63.1");
    const uint16_t port = 8000;
    SidelinkInfo slInfo;
    slInfo.m_castType = SidelinkInfo::CastType::Broadcast;
    slInfo.m_dstL2Id = 254;
    slInfo.m_rri = MilliSeconds(rriMs);
    slInfo.m_dynamic = false;
    slInfo.m_pdb = MilliSeconds(rriMs);
    slInfo.m_priority = 2;
    slInfo.m_harqEnabled = false;
    Ptr<LteSlTft> tft = Create<LteSlTft>(LteSlTft::Direction::BIDIRECTIONAL, groupAddr, port, slInfo);
    nrSlHelper->ActivateNrSlBearer(MilliSeconds(50), ueNetDev, tft);

    // 6. Initialize Metrics Collector & Trace Connections
    SimMetrics metrics;
    metrics.numUEs = numUEs;
    metrics.highwayLenM = highwayLenM;
    metrics.measStartS = measStartS;
    metrics.slotPeriodMs = 0.5;
    metrics.rriSlots = rriMs * 2u;
    metrics.isPeriodic = isPeriodic;
    metrics.nodes = ueNodes;
    metrics.propagationLoss = propLossModel;
    metrics.ues.resize(numUEs);
    metrics.lastSeenSeqFlat.assign(static_cast<std::size_t>(numUEs) * numUEs, 0);

    for (uint32_t i = 0; i < numUEs; ++i)
    {
        metrics.ues[i].nodeId = i;
        auto dev = DynamicCast<NrUeNetDevice>(ueNetDev.Get(i));
        auto mac = dev->GetMac(0)->GetObject<NrSlUeMac>();
        PointerValue schedPtr;
        mac->GetAttribute("NrSlUeMacScheduler", schedPtr);
        auto sched = schedPtr.Get<NrSlUeMacScheduler>();
        auto specPhy = dev->GetPhy(0)->GetSpectrumPhy();

        mac->TraceConnectWithoutContext(
            "SensingAlgorithm",
            MakeBoundCallback(
                +[](SimMetrics* m,
                    uint32_t nid,
                    const NrSlUeMac::SensingTraceReport& r,
                    const std::list<SlResourceInfo>& a,
                    const std::list<SensingData>& b,
                    const std::list<SfnSf>& c) { m->OnSensingReport(nid, r, a, b, c); },
                &metrics,
                i));
        mac->TraceConnectWithoutContext(
            "ReEvaluationTrace",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, const NrSlUeMac::ReEvalReport& r) {
                    m->OnReEvalReport(nid, r);
                },
                &metrics,
                i));
        mac->TraceConnectWithoutContext(
            "SlPsschScheduling",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, const SlPsschUeMacStatParameters p) {
                    m->OnPsschScheduling(nid, p);
                },
                &metrics,
                i));
        sched->TraceConnectWithoutContext(
            "GrantCreated",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, const NrSlUeMacScheduler::GrantInfo& g, uint16_t p) {
                    m->OnGrantCreated(nid, g, p);
                },
                &metrics,
                i));
        sched->TraceConnectWithoutContext(
            "SpsMisfit",
            MakeBoundCallback(
                +[](SimMetrics* m,
                    uint32_t nid,
                    uint32_t dstL2Id,
                    uint8_t lc,
                    uint32_t buf,
                    uint32_t alloc,
                    uint32_t cap,
                    bool resel) { m->OnSpsMisfit(nid, lc, buf, alloc, cap, resel); },
                &metrics,
                i));
        sched->TraceConnectWithoutContext(
            "SpsLatencyMisfit",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, uint32_t dstL2Id, uint8_t lc, Time ed, Time pdb) {
                    m->OnSpsLatencyMisfit(nid, lc, ed, pdb);
                },
                &metrics,
                i));
        specPhy->TraceConnectWithoutContext(
            "RxPscchTraceUe",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, const SlRxCtrlPacketTraceParams p) {
                    m->OnRxPscch(nid, p);
                },
                &metrics,
                i));
        specPhy->TraceConnectWithoutContext(
            "RxPsschTraceUe",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, const SlRxDataPacketTraceParams p) {
                    m->OnRxPssch(nid, p);
                },
                &metrics,
                i));
    }

    // 7. Install MolinaTrafficApp + PacketSink on every UE with staggered initial start
    Ptr<UniformRandomVariable> startRng = CreateObject<UniformRandomVariable>();
    startRng->SetStream(stream++);
    Address remoteAddr = InetSocketAddress(groupAddr, port);
    PacketSinkHelper sinkHelper("ns3::UdpSocketFactory",
                                InetSocketAddress(Ipv4Address::GetAny(), port));
    sinkHelper.SetAttribute("EnableSeqTsSizeHeader", BooleanValue(false));

    for (uint32_t i = 0; i < numUEs; ++i)
    {
        ApplicationContainer sinkApps = sinkHelper.Install(ueNodes.Get(i));
        sinkApps.Start(Seconds(0.05));
        sinkApps.Stop(simStopTime);
        sinkApps.Get(0)->TraceConnectWithoutContext(
            "Rx",
            MakeBoundCallback(
                +[](SimMetrics* m, uint32_t nid, Ptr<const Packet> p, const Address& a) {
                    m->OnAppRx(nid, p, a);
                },
                &metrics,
                i));

        Ptr<MolinaTrafficApp> txApp = CreateObject<MolinaTrafficApp>();
        txApp->Setup(
            remoteAddr,
            isPeriodic,
            baseOrPeriodMs,
            i,
            stream,
            [&metrics](uint32_t nid, uint32_t seq, Time gt, uint32_t bytes) {
                metrics.OnAppTx(nid, seq, gt, bytes);
            });
        stream += 2;
        const double jitterS = startRng->GetValue(0.0, baseOrPeriodMs / 1000.0);
        txApp->SetStartTime(Seconds(warmupS + jitterS));
        txApp->SetStopTime(simStopTime - MilliSeconds(25));
        ueNodes.Get(i)->AddApplication(txApp);
    }

    Simulator::Stop(simStopTime);
    Simulator::Run();

    // Resolve any expired expectations up to end slot
    const uint64_t endNorm = metrics.NowNorm();
    for (uint32_t i = 0; i < numUEs; ++i)
    {
        metrics.ResolveExpiredExpectations(metrics.ues[i], endNorm);
    }

    // 8. Write Summary + Bins + Distributions to outDir
    std::filesystem::create_directories(outDir);

    const std::string binsCsv = outDir + "/" + runTag + "_bins.csv";
    {
        std::ofstream f(binsCsv);
        f << "dist_min_m,dist_max_m,dist_mid_m,expected_pairs,decoded_pairs,pdr,"
             "reeval_expected_pairs,reeval_decoded_pairs,pdr_reeval,"
             "collision_lost_pairs,outage_lost_pairs,pcr_pct\n";
        for (int b = 0; b < SimMetrics::kNumDistBins; ++b)
        {
            const uint64_t exp = metrics.expectedPairs[b];
            const uint64_t dec = metrics.decodedPairs[b];
            const uint64_t reExp = metrics.reEvalExpectedPairs[b];
            const uint64_t reDec = metrics.reEvalDecodedPairs[b];
            const uint64_t col = metrics.collisionLostPairs[b];
            const uint64_t outg = metrics.outageLostPairs[b];
            const double pdr = exp > 0 ? static_cast<double>(dec) / exp : 0.0;
            const double pdrRe = reExp > 0 ? static_cast<double>(reDec) / reExp : 0.0;
            const double pcrPct = exp > 0 ? 100.0 * static_cast<double>(col) / exp : 0.0;
            f << (b * 100) << "," << ((b + 1) * 100) << "," << (b * 100 + 50) << ","
              << exp << "," << dec << "," << std::fixed << std::setprecision(6) << pdr << ","
              << reExp << "," << reDec << "," << pdrRe << ","
              << col << "," << outg << "," << pcrPct << "\n";
        }
    }

    const std::string summaryCsv = outDir + "/" + runTag + "_summary.csv";
    {
        const uint64_t wrDen = metrics.totalSpsReservedNewTb;
        const uint64_t wrNum = metrics.lrrCount + metrics.srCount + metrics.urrCount;
        const double wrPct = wrDen > 0 ? 100.0 * static_cast<double>(wrNum) / wrDen : 0.0;
        const double lrrPct = wrDen > 0 ? 100.0 * static_cast<double>(metrics.lrrCount) / wrDen : 0.0;
        const double srPct = wrDen > 0 ? 100.0 * static_cast<double>(metrics.srCount) / wrDen : 0.0;
        const double urrPct = wrDen > 0 ? 100.0 * static_cast<double>(metrics.urrCount) / wrDen : 0.0;

        const double rerrPerDetectPct =
            metrics.reEvalDetectionEvents > 0
                ? 100.0 * static_cast<double>(metrics.reEvalExecutedEvents) /
                      metrics.reEvalDetectionEvents
                : 0.0;
        const double rerrPerTbPct =
            metrics.totalScheduledTbsRoi > 0
                ? 100.0 * static_cast<double>(metrics.reEvalReplacedTbsRoi) /
                      metrics.totalScheduledTbsRoi
                : 0.0;

        double avgStep6Iters = 0.0;
        uint32_t maxStep6Iters = 0;
        for (int it : metrics.step6Iterations)
        {
            avgStep6Iters += it;
            maxStep6Iters = std::max<uint32_t>(maxStep6Iters, it);
        }
        if (!metrics.step6Iterations.empty())
        {
            avgStep6Iters /= static_cast<double>(metrics.step6Iterations.size());
        }

        auto quantile = [](std::vector<double>& v, double q) -> double {
            if (v.empty())
            {
                return 0.0;
            }
            const std::size_t idx = static_cast<std::size_t>(
                std::min<double>(v.size() - 1, std::floor(q * (v.size() - 1))));
            return v[idx];
        };
        std::sort(metrics.sroMsValues.begin(), metrics.sroMsValues.end());
        std::sort(metrics.latenciesMs.begin(), metrics.latenciesMs.end());

        std::ofstream f(summaryCsv);
        f << "run_tag,traffic_type,intensity,density_veh_km,re_eval_mode,seed,"
             "total_tbs_roi,reeval_detected_tbs_roi,reeval_replaced_tbs_roi,"
             "reeval_det_events,reeval_exec_events,reeval_suppressed_events,"
             "rerr_per_detect_pct,rerr_per_tb_pct,"
             "sps_reserved_new_tb,lrr_count,sr_count,urr_count,utilized_count,"
             "wr_pct,lrr_pct,sr_pct,urr_pct,"
             "step6_avg_iters,step6_max_iters,"
             "sro_count,sro_p05_ms,sro_p25_ms,sro_p50_ms,sro_p75_ms,sro_p95_ms,"
             "lat_count,lat_p50_ms,lat_p90_ms,lat_p95_ms,lat_p99_ms\n";
        f << runTag << "," << trafficType << "," << intensity << "," << densityVehKm << ","
          << reEvalMode << "," << seed << ","
          << metrics.totalScheduledTbsRoi << "," << metrics.reEvalDetectedTbsRoi << ","
          << metrics.reEvalReplacedTbsRoi << "," << metrics.reEvalDetectionEvents << ","
          << metrics.reEvalExecutedEvents << "," << metrics.reEvalSuppressedEvents << ","
          << std::fixed << std::setprecision(4) << rerrPerDetectPct << "," << rerrPerTbPct << ","
          << wrDen << "," << metrics.lrrCount << "," << metrics.srCount << "," << metrics.urrCount
          << "," << metrics.utilizedReservedCount << ","
          << wrPct << "," << lrrPct << "," << srPct << "," << urrPct << ","
          << avgStep6Iters << "," << maxStep6Iters << ","
          << metrics.sroMsValues.size() << ","
          << quantile(metrics.sroMsValues, 0.05) << ","
          << quantile(metrics.sroMsValues, 0.25) << ","
          << quantile(metrics.sroMsValues, 0.50) << ","
          << quantile(metrics.sroMsValues, 0.75) << ","
          << quantile(metrics.sroMsValues, 0.95) << ","
          << metrics.latenciesMs.size() << ","
          << quantile(metrics.latenciesMs, 0.50) << ","
          << quantile(metrics.latenciesMs, 0.90) << ","
          << quantile(metrics.latenciesMs, 0.95) << ","
          << quantile(metrics.latenciesMs, 0.99) << "\n";

        std::cout << "SUMMARY " << runTag << ": TBs_ROI=" << metrics.totalScheduledTbsRoi
                  << " WR=" << std::setprecision(2) << wrPct << "% (LRR=" << lrrPct
                  << "% SR=" << srPct << "% URR=" << urrPct << "%)"
                  << " ReRR(det)=" << rerrPerDetectPct << "% ReRR(tb)=" << rerrPerTbPct << "%"
                  << " Step6Max=" << maxStep6Iters
                  << " SRO50/95=" << quantile(metrics.sroMsValues, 0.50) << "/"
                  << quantile(metrics.sroMsValues, 0.95) << "ms\n";
    }

    // Downsampled latency & SRO raw arrays (up to 5000 sorted quantiles each for crisp CDF/boxplots)
    const std::string samplesCsv = outDir + "/" + runTag + "_samples.csv";
    {
        std::ofstream f(samplesCsv);
        f << "kind,value_ms\n";
        const std::size_t maxOut = 2000;
        auto emitDownsampled = [&](const char* label, const std::vector<double>& sorted) {
            if (sorted.empty())
            {
                return;
            }
            const std::size_t n = sorted.size();
            const std::size_t step = std::max<std::size_t>(1, n / maxOut);
            for (std::size_t i = 0; i < n; i += step)
            {
                f << label << "," << std::fixed << std::setprecision(4) << sorted[i] << "\n";
            }
        };
        emitDownsampled("sro", metrics.sroMsValues);
        emitDownsampled("latency", metrics.latenciesMs);
    }

    Simulator::Destroy();
    return 0;
}
