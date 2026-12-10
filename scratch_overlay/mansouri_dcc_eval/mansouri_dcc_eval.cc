/* -*- Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil; -*- */
/**
 * mansouri_dcc_eval.cc
 *
 * 3GPP Rel-16 5G NR-V2X Mode 2 reproduction of:
 *   A. Mansouri, V. Martinez, and J. Harri,
 *   "A First Investigation of Congestion Control for LTE-V2X Mode 4",
 *   IEEE/IFIP WONS 2019 (DOI: 10.23919/WONS.2019.8795500).
 *
 * Uses SUMO/TraCI Krauss mobility (Fast Highway 2000 m & Slow Highway 600 m),
 * 5G-LENA NR-V2X Mode 2 (mu=0, 10 MHz, 3 subchannels x 15 RBs, MCS 7, N_tx=1,
 * 190 B @ 10 Hz, RSRP_init = -110 dBm, WINNER B1 LOS), and 3GPP TS 38.215 /
 * TS 38.214 cl. 8.1.6 SL-CBR / SL-CR / Packet-Drop DCC.
 */

#include "ns3/antenna-module.h"
#include "ns3/applications-module.h"
#include "ns3/config-store-module.h"
#include "ns3/core-module.h"
#include "ns3/internet-module.h"
#include "ns3/mobility-module.h"
#include "ns3/network-module.h"
#include "ns3/nr-module.h"
#include "ns3/point-to-point-module.h"
#include "ns3/propagation-loss-model.h"
#include "ns3/spectrum-module.h"
#include "ns3/traci-client.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace ns3;

NS_LOG_COMPONENT_DEFINE("MansouriDccEval");

namespace
{

/**
 * WINNER II B1 LOS pathloss model (5.89 GHz, h_BS = h_UT = 1.5 m),
 * matching Mansouri et al. (WONS 2019) Sec. V-A.
 */
class WinnerB1LosPropagationLossModel : public PropagationLossModel
{
  public:
    static TypeId GetTypeId()
    {
        static TypeId tid =
            TypeId("ns3::WinnerB1LosPropagationLossModel")
                .SetParent<PropagationLossModel>()
                .SetGroupName("Propagation")
                .AddConstructor<WinnerB1LosPropagationLossModel>()
                .AddAttribute("Frequency",
                              "Carrier frequency in Hz",
                              DoubleValue(5.89e9),
                              MakeDoubleAccessor(&WinnerB1LosPropagationLossModel::m_freqHz),
                              MakeDoubleChecker<double>())
                .AddAttribute("ShadowingSigmaDb",
                              "Log-normal shadowing std dev in dB (0 disables shadowing)",
                              DoubleValue(3.0),
                              MakeDoubleAccessor(&WinnerB1LosPropagationLossModel::m_sigmaDb),
                              MakeDoubleChecker<double>());
        return tid;
    }

    WinnerB1LosPropagationLossModel()
    {
        m_normRv = CreateObject<NormalRandomVariable>();
    }

  private:
    double DoCalcRxPower(double txPowerDbm,
                         Ptr<MobilityModel> a,
                         Ptr<MobilityModel> b) const override
    {
        const double d = std::max(1.0, a->GetDistanceFrom(b));
        const double fcGhz = m_freqHz * 1e-9;
        // Effective antenna heights h'_BS = h'_MS = 1.5 - 1.0 = 0.5 m
        const double hPrime = 0.5;
        const double dBp = 4.0 * hPrime * hPrime * m_freqHz / 3.0e8;
        double plDb = 0.0;
        if (d <= dBp)
        {
            plDb = 22.7 * std::log10(d) + 27.0 + 20.0 * std::log10(fcGhz);
        }
        else
        {
            plDb = 40.0 * std::log10(d) + 7.56 - 17.3 * std::log10(hPrime) -
                   17.3 * std::log10(hPrime) + 2.7 * std::log10(fcGhz);
        }
        if (m_sigmaDb > 0.0)
        {
            plDb += m_normRv->GetValue(0.0, m_sigmaDb * m_sigmaDb);
        }
        return txPowerDbm - plDb;
    }

    int64_t DoAssignStreams(int64_t stream) override
    {
        m_normRv->SetStream(stream);
        return 1;
    }

    double m_freqHz{5.89e9};
    double m_sigmaDb{3.0};
    Ptr<NormalRandomVariable> m_normRv;
};

struct TxRecord
{
    uint16_t txRnti{0};
    uint32_t txNodeIdx{0};
    uint32_t dstL2Id{254};
    uint64_t absSlot{0};
    uint16_t subChStart{0};
    uint16_t subChLen{1};
    double txTimeSec{0.0};
    std::vector<std::pair<uint32_t, double>> expectedRx; // (rxNodeIdx, distM)
    std::unordered_set<uint32_t> decodedRx;
};

/**
 * Aperiodic DENM burst generator: transmits dynamic packets with exponential
 * inter-arrival times (clamped to [minIntervalMs, maxIntervalMs]) between
 * Application::StartTime and Application::StopTime.
 */
class DenmBurstApp : public Application
{
  public:
    void Setup(Address peer,
               uint32_t pktSizeBytes,
               double meanIntervalMs,
               double minIntervalMs,
               double maxIntervalMs,
               int64_t streamBase)
    {
        m_peer = peer;
        m_pktSize = pktSizeBytes;
        m_meanMs = meanIntervalMs;
        m_minMs = minIntervalMs;
        m_maxMs = maxIntervalMs;
        m_streamBase = streamBase;
    }

  private:
    void DoDispose() override
    {
        m_socket = nullptr;
        Application::DoDispose();
    }

    void StartApplication() override
    {
        if (!m_socket)
        {
            m_socket = Socket::CreateSocket(GetNode(), UdpSocketFactory::GetTypeId());
            m_socket->Connect(m_peer);
        }
        m_initRv = CreateObject<UniformRandomVariable>();
        m_initRv->SetStream(m_streamBase);
        m_expRv = CreateObject<ExponentialRandomVariable>();
        m_expRv->SetAttribute("Mean", DoubleValue(m_meanMs));
        m_expRv->SetAttribute("Bound", DoubleValue(m_maxMs));
        m_expRv->SetStream(m_streamBase + 1000);
        const double delayMs = m_initRv->GetValue(0.0, m_meanMs);
        m_sendEvent = Simulator::Schedule(MilliSeconds(delayMs), &DenmBurstApp::SendPacket, this);
    }

    void StopApplication() override
    {
        Simulator::Cancel(m_sendEvent);
        if (m_socket)
        {
            m_socket->Close();
        }
    }

    void SendPacket()
    {
        if (!m_socket)
        {
            return;
        }
        m_socket->Send(Create<Packet>(m_pktSize));
        double nextMs = m_expRv->GetValue();
        nextMs = std::max(m_minMs, std::min(m_maxMs, nextMs));
        m_sendEvent = Simulator::Schedule(MilliSeconds(nextMs), &DenmBurstApp::SendPacket, this);
    }

    Ptr<Socket> m_socket;
    Address m_peer;
    uint32_t m_pktSize{190};
    double m_meanMs{100.0};
    double m_minMs{20.0};
    double m_maxMs{300.0};
    int64_t m_streamBase{5000};
    Ptr<UniformRandomVariable> m_initRv;
    Ptr<ExponentialRandomVariable> m_expRv;
    EventId m_sendEvent;
};

struct DistBinStats
{
    uint64_t expectedPairs{0};
    uint64_t decodedPairs{0};
    uint64_t collisionLostPairs{0};
    uint64_t outageLostPairs{0};
};

struct CbrSample
{
    double timeMs{0.0};
    uint16_t rnti{0};
    double cbr{0.0};
    double cr{0.0};
    double crLimit{1.0};
    bool dropped{false};
};

struct DccDropEvent
{
    uint32_t nodeIdx{0};
    uint64_t absSlot{0};
    uint16_t subChStart{0};
    uint16_t subChLen{1};
    bool announcedByPrevTx{false};
};

class MansouriCollector
{
  public:
    double measStartSec{2.0};
    double measEndSec{12.0};
    double maxDistM{600.0};
    double binWidthM{25.0};
    uint64_t rriSlots{100};
    uint32_t numBins{24};
    uint32_t probeNodeIdx{0};
    uint32_t camDstL2Id{254};
    uint32_t denmDstL2Id{253};
    bool enableDenm{false};
    double denmStartSec{4.0};
    double denmEndSec{8.0};
    NodeContainer ueNodes;
    std::unordered_map<uint16_t, uint32_t> rntiToNodeIdx;
    std::unordered_map<uint64_t, std::vector<TxRecord>> txBySlot; // key: absSlot
    std::unordered_map<uint32_t, std::vector<std::pair<uint64_t, uint16_t>>> txHistoryByNode; // node -> (slot, sbStart)
    std::vector<DccDropEvent> dccDrops;
    std::vector<DistBinStats> bins;
    std::vector<DistBinStats> camBins;
    std::vector<DistBinStats> camBurstBins;
    std::vector<DistBinStats> denmBins;
    std::vector<CbrSample> probeCbrSamples;
    std::map<uint64_t, std::pair<double, uint32_t>> meanCbrBySlot; // slot -> (sumCbr, count)
    uint64_t totalTxInMeas{0};
    uint64_t camTxInMeas{0};
    uint64_t denmTxInMeas{0};
    uint64_t denmReclaimedDrops{0};
    uint64_t totalDccDropsInMeas{0};
    uint64_t reevalTriggersInMeas{0};
    uint64_t reevalReplacedInMeas{0};
    uint64_t preemptTriggersInMeas{0};
    uint64_t preemptReplacedInMeas{0};
    uint64_t grantsCreatedInMeas{0};
    // Silent-skip wasted resources & post-drop resume collision metrics
    uint64_t dccAnnouncedDrops{0};
    uint64_t ghostWastedSlots{0};
    uint64_t slotsStolenAfterDrop{0};
    uint64_t postDropNextTxs{0};
    uint64_t postDropNextTxCollided{0};
    uint64_t postDropNextTxLostPairs{0};
    uint64_t resumeSameSlotTxs{0};
    uint64_t resumeSameSlotCollided{0};
    uint64_t resumeSameSlotLostPairs{0};
    uint64_t psfchCancelTxInMeas{0};
    uint64_t psfchCancelRxInMeas{0};
    std::vector<Ptr<NrSlUeMac>> ueMacs;
    std::unordered_map<uint32_t, uint64_t> lastTxAbsSlotByNode;
    Ptr<PropagationLossModel> psfchPlModel;
    double psfchTxPowerDbm{23.0};
    double psfchRxThresDbm{-110.0};
    uint32_t psfchCancelPeriod{4};
    uint32_t dccEarlyLeadSlots{15};

    void OnPsfchCancelTx(uint32_t txNodeIdx,
                         uint16_t txRnti,
                         uint64_t /*txSlotNorm*/,
                         uint64_t cancelledSlotNorm,
                         uint16_t sbStart,
                         uint16_t sbLen)
    {
        const double tSec = Simulator::Now().GetSeconds();
        const uint64_t nowAbsSlot = static_cast<uint64_t>(std::llround(tSec * 1000.0));
        const uint64_t psfchDelaySlots =
            (psfchCancelPeriod > 1)
                ? ((psfchCancelPeriod - (nowAbsSlot % psfchCancelPeriod)) % psfchCancelPeriod)
                : 0;
        if (psfchDelaySlots + 3 >= dccEarlyLeadSlots)
        {
            return;
        }
        const uint64_t deliverAbsSlot = nowAbsSlot + psfchDelaySlots;
        Simulator::Schedule(MilliSeconds(psfchDelaySlots),
                            &MansouriCollector::DeliverPsfchCancel,
                            this,
                            txNodeIdx,
                            txRnti,
                            deliverAbsSlot,
                            cancelledSlotNorm,
                            sbStart,
                            sbLen);
    }

    void DeliverPsfchCancel(uint32_t txNodeIdx,
                            uint16_t txRnti,
                            uint64_t deliverAbsSlot,
                            uint64_t cancelledSlotNorm,
                            uint16_t sbStart,
                            uint16_t sbLen)
    {
        const double tSec = Simulator::Now().GetSeconds();
        const bool inMeas = (tSec >= measStartSec && tSec <= measEndSec);
        if (inMeas)
        {
            ++psfchCancelTxInMeas;
        }
        Ptr<MobilityModel> txMob = ueNodes.Get(txNodeIdx)->GetObject<MobilityModel>();
        if (!txMob || txMob->GetPosition().x < -1e4)
        {
            return;
        }
        for (uint32_t rxIdx = 0; rxIdx < ueNodes.GetN(); ++rxIdx)
        {
            if (rxIdx == txNodeIdx || rxIdx >= ueMacs.size() || !ueMacs[rxIdx])
            {
                continue;
            }
            // Half-duplex check: UE transmitting PSSCH in this slot cannot receive PSFCH
            auto itTx = lastTxAbsSlotByNode.find(rxIdx);
            if (itTx != lastTxAbsSlotByNode.end() && itTx->second == deliverAbsSlot)
            {
                continue;
            }
            Ptr<MobilityModel> rxMob = ueNodes.Get(rxIdx)->GetObject<MobilityModel>();
            if (!rxMob || rxMob->GetPosition().x < -1e4)
            {
                continue;
            }
            if (psfchPlModel)
            {
                const double rxPwrDbm = psfchPlModel->CalcRxPower(psfchTxPowerDbm, txMob, rxMob);
                if (rxPwrDbm < psfchRxThresDbm)
                {
                    continue;
                }
            }
            ueMacs[rxIdx]->ReceivePsfchCancellation(txRnti, cancelledSlotNorm, sbStart, sbLen);
            if (inMeas)
            {
                ++psfchCancelRxInMeas;
            }
        }
    }

    void OnGrantCreated(const NrSlUeMacScheduler::GrantInfo& /*grant*/, uint16_t /*psfchPeriod*/)
    {
        const double tSec = Simulator::Now().GetSeconds();
        if (tSec >= measStartSec && tSec <= measEndSec)
        {
            ++grantsCreatedInMeas;
        }
    }

    void OnDccDrop(uint32_t nodeIdx,
                   uint16_t /*rnti*/,
                   uint64_t slotNorm,
                   uint16_t subChStart,
                   uint16_t subChLen,
                   bool /*forcedRcZero*/)
    {
        const double tSec = Simulator::Now().GetSeconds();
        const uint64_t nowAbsSlot = static_cast<uint64_t>(std::llround(tSec * 1000.0));
        const uint64_t leadDiff = (slotNorm + 10240u - (nowAbsSlot % 10240u)) % 10240u;
        const uint64_t absSlot = (leadDiff <= 1000u) ? (nowAbsSlot + leadDiff) : nowAbsSlot;
        const double dropSec = absSlot * 1e-3;
        if (dropSec < measStartSec || dropSec > measEndSec)
        {
            return;
        }
        bool prevAnnounced = false;
        auto itHist = txHistoryByNode.find(nodeIdx);
        if (itHist != txHistoryByNode.end() && absSlot >= rriSlots)
        {
            const uint64_t prevSlot = absSlot - rriSlots;
            for (auto rit = itHist->second.rbegin(); rit != itHist->second.rend(); ++rit)
            {
                if (rit->first == prevSlot && rit->second == subChStart)
                {
                    prevAnnounced = true;
                    break;
                }
                if (rit->first + rriSlots < absSlot)
                {
                    break;
                }
            }
        }
        dccDrops.push_back(DccDropEvent{nodeIdx, absSlot, subChStart, subChLen, prevAnnounced});
    }

    void OnReEvalReport(const NrSlUeMac::ReEvalReport& rep)
    {
        const double tSec = Simulator::Now().GetSeconds();
        if (tSec < measStartSec || tSec > measEndSec)
        {
            return;
        }
        if (rep.triggerKind == NrSlUeMac::REEVAL_NOT_SIGNALLED)
        {
            ++reevalTriggersInMeas;
            if (rep.replaced)
            {
                ++reevalReplacedInMeas;
            }
        }
        else if (rep.triggerKind == NrSlUeMac::REEVAL_PREEMPTION)
        {
            ++preemptTriggersInMeas;
            if (rep.replaced)
            {
                ++preemptReplacedInMeas;
            }
        }
    }

    void Init()
    {
        numBins = static_cast<uint32_t>(std::ceil(maxDistM / binWidthM));
        bins.assign(numBins, DistBinStats{});
        camBins.assign(numBins, DistBinStats{});
        camBurstBins.assign(numBins, DistBinStats{});
        denmBins.assign(numBins, DistBinStats{});
    }

    void OnPsschTx(uint32_t txIdx, SlPsschUeMacStatParameters params)
    {
        const double tSec = params.timeMs * 1e-3;
        const uint64_t absSlot = static_cast<uint64_t>(std::llround(params.timeMs)); // mu=0: 1ms/slot
        const uint16_t subChStart =
            (params.subChannelSize > 0) ? (params.rbStart / params.subChannelSize) : 0;
        const uint16_t subChLen =
            (params.subChannelSize > 0) ? (params.rbLength / params.subChannelSize) : 1;
        lastTxAbsSlotByNode[txIdx] = absSlot;
        // Record CAM SPS TX history only so dynamic DENMs do not distort prevAnnounced checks
        if (params.dstL2Id == camDstL2Id &&
            tSec >= std::max(0.0, measStartSec - 0.5) && tSec <= measEndSec)
        {
            txHistoryByNode[txIdx].emplace_back(absSlot, subChStart);
        }
        if (tSec < measStartSec || tSec > measEndSec)
        {
            return;
        }

        Vector txPos = ueNodes.Get(txIdx)->GetObject<MobilityModel>()->GetPosition();
        if (txPos.x < -1e4)
        {
            return;
        }

        TxRecord rec;
        rec.txRnti = params.rnti;
        rec.txNodeIdx = txIdx;
        rec.dstL2Id = params.dstL2Id;
        rec.absSlot = absSlot;
        rec.subChStart = subChStart;
        rec.subChLen = subChLen;
        rec.txTimeSec = tSec;

        for (uint32_t rxIdx = 0; rxIdx < ueNodes.GetN(); ++rxIdx)
        {
            if (rxIdx == txIdx)
            {
                continue;
            }
            Vector rxPos = ueNodes.Get(rxIdx)->GetObject<MobilityModel>()->GetPosition();
            if (rxPos.x < -1e4)
            {
                continue;
            }
            const double d = CalculateDistance(txPos, rxPos);
            if (d <= maxDistM)
            {
                rec.expectedRx.emplace_back(rxIdx, d);
            }
        }
        txBySlot[absSlot].push_back(std::move(rec));
        ++totalTxInMeas;
        if (params.dstL2Id == denmDstL2Id)
        {
            ++denmTxInMeas;
        }
        else
        {
            ++camTxInMeas;
        }
    }

    void OnPsschRx(uint32_t rxNodeIdx, SlRxDataPacketTraceParams params)
    {
        const double tSec = Simulator::Now().GetSeconds();
        if (tSec < measStartSec || tSec > measEndSec + 0.01)
        {
            return;
        }
        if (params.m_corrupt)
        {
            return;
        }
        const uint64_t absSlot = static_cast<uint64_t>(std::floor(tSec * 1000.0 + 1e-6));
        for (int64_t delta : {0, -1, 1})
        {
            const uint64_t s = static_cast<uint64_t>(std::max<int64_t>(0, static_cast<int64_t>(absSlot) + delta));
            auto itSlot = txBySlot.find(s);
            if (itSlot == txBySlot.end())
            {
                continue;
            }
            for (auto& rec : itSlot->second)
            {
                if (rec.txRnti == params.m_txRnti &&
                    (params.m_dstL2Id == 0 || rec.dstL2Id == params.m_dstL2Id))
                {
                    rec.decodedRx.insert(rxNodeIdx);
                    return;
                }
            }
        }
    }

    void OnSlCbr(uint32_t nodeIdx,
                 uint16_t rnti,
                 uint64_t slotNorm,
                 double cbr,
                 double cr,
                 double crLimit,
                 bool dropped)
    {
        const double tMs = Simulator::Now().GetSeconds() * 1000.0;
        if (dropped)
        {
            if (tMs * 1e-3 >= measStartSec && tMs * 1e-3 <= measEndSec)
            {
                ++totalDccDropsInMeas;
            }
            return;
        }
        if (nodeIdx == probeNodeIdx)
        {
            probeCbrSamples.push_back(CbrSample{tMs, rnti, cbr, cr, crLimit, dropped});
        }
        auto& agg = meanCbrBySlot[slotNorm];
        agg.first += cbr;
        agg.second += 1;
    }

    void FinalizeBins()
    {
        for (const auto& kv : txBySlot)
        {
            const auto& slotTxs = kv.second;
            std::unordered_set<uint32_t> txNodesInSlot;
            for (const auto& tx : slotTxs)
            {
                txNodesInSlot.insert(tx.txNodeIdx);
            }
            for (std::size_t i = 0; i < slotTxs.size(); ++i)
            {
                const auto& tx = slotTxs[i];
                // Check if any other TX overlaps this TX's subchannels in the same slot
                bool hasCoChannelInterferer = false;
                for (std::size_t j = 0; j < slotTxs.size(); ++j)
                {
                    if (i == j)
                    {
                        continue;
                    }
                    const auto& other = slotTxs[j];
                    const uint16_t s1 = tx.subChStart;
                    const uint16_t e1 = tx.subChStart + tx.subChLen;
                    const uint16_t s2 = other.subChStart;
                    const uint16_t e2 = other.subChStart + other.subChLen;
                    if (std::max(s1, s2) < std::min(e1, e2))
                    {
                        hasCoChannelInterferer = true;
                        break;
                    }
                }
                auto accum = [&](std::vector<DistBinStats>& targetBins,
                                 uint32_t b,
                                 bool decoded,
                                 bool collided) {
                    targetBins[b].expectedPairs++;
                    if (decoded)
                    {
                        targetBins[b].decodedPairs++;
                    }
                    else if (collided)
                    {
                        targetBins[b].collisionLostPairs++;
                    }
                    else
                    {
                        targetBins[b].outageLostPairs++;
                    }
                };
                const bool isDenm = (tx.dstL2Id == denmDstL2Id);
                const bool inBurst =
                    (enableDenm && tx.txTimeSec >= denmStartSec && tx.txTimeSec <= denmEndSec);
                for (const auto& rxEntry : tx.expectedRx)
                {
                    const uint32_t rxIdx = rxEntry.first;
                    const double d = rxEntry.second;
                    uint32_t b = static_cast<uint32_t>(d / binWidthM);
                    if (b >= numBins)
                    {
                        b = numBins - 1;
                    }
                    const bool decoded = (tx.decodedRx.count(rxIdx) > 0);
                    const bool collided = (txNodesInSlot.count(rxIdx) > 0) || hasCoChannelInterferer;
                    accum(bins, b, decoded, collided);
                    if (isDenm)
                    {
                        accum(denmBins, b, decoded, collided);
                    }
                    else
                    {
                        accum(camBins, b, decoded, collided);
                        if (inBurst)
                        {
                            accum(camBurstBins, b, decoded, collided);
                        }
                    }
                }
            }
        }

        // Compute silent-skip wasted resources (ghost slots) and post-drop resume collisions
        std::unordered_map<uint32_t, std::vector<const TxRecord*>> txRecsByNode;
        for (const auto& kv : txBySlot)
        {
            for (const auto& tx : kv.second)
            {
                txRecsByNode[tx.txNodeIdx].push_back(&tx);
            }
        }
        for (auto& kv : txRecsByNode)
        {
            std::sort(kv.second.begin(), kv.second.end(), [](const TxRecord* a, const TxRecord* b) {
                return a->absSlot < b->absSlot;
            });
        }

        auto hasTxOverlapAt = [&](uint64_t slot,
                                  uint16_t sbStart,
                                  uint16_t sbLen,
                                  uint32_t excludeNode,
                                  uint32_t filterDstL2Id = 0) {
            auto itS = txBySlot.find(slot);
            if (itS == txBySlot.end())
            {
                return false;
            }
            for (const auto& tx : itS->second)
            {
                if (tx.txNodeIdx == excludeNode)
                {
                    continue;
                }
                if (filterDstL2Id != 0 && tx.dstL2Id != filterDstL2Id)
                {
                    continue;
                }
                if (std::max<uint16_t>(sbStart, tx.subChStart) <
                    std::min<uint16_t>(sbStart + sbLen, tx.subChStart + tx.subChLen))
                {
                    return true;
                }
            }
            return false;
        };

        std::unordered_map<uint32_t, std::vector<const DccDropEvent*>> dropsByNode;
        for (const auto& drop : dccDrops)
        {
            if (drop.announcedByPrevTx)
            {
                ++dccAnnouncedDrops;
                if (!hasTxOverlapAt(drop.absSlot, drop.subChStart, drop.subChLen, drop.nodeIdx))
                {
                    ++ghostWastedSlots;
                }
                else if (enableDenm &&
                         hasTxOverlapAt(drop.absSlot,
                                        drop.subChStart,
                                        drop.subChLen,
                                        drop.nodeIdx,
                                        denmDstL2Id))
                {
                    ++denmReclaimedDrops;
                }
            }
            if (hasTxOverlapAt(drop.absSlot + rriSlots, drop.subChStart, drop.subChLen, drop.nodeIdx))
            {
                ++slotsStolenAfterDrop;
            }
            dropsByNode[drop.nodeIdx].push_back(&drop);
        }

        // Unique post-drop resume TX tracking: for each UE, collapse consecutive DCC drops
        // (recording the last dropped (absSlot, subChStart)) and count its very next TX once.
        for (auto& kv : dropsByNode)
        {
            const uint32_t nodeIdx = kv.first;
            auto& nodeDrops = kv.second;
            std::sort(nodeDrops.begin(),
                      nodeDrops.end(),
                      [](const DccDropEvent* a, const DccDropEvent* b) {
                          return a->absSlot < b->absSlot;
                      });
            auto itTx = txRecsByNode.find(nodeIdx);
            if (itTx == txRecsByNode.end())
            {
                continue;
            }
            const auto& nodeTxs = itTx->second;
            std::size_t di = 0;
            std::size_t ti = 0;
            bool hasPendingDrop = false;
            uint64_t lastDropSlot = 0;
            uint16_t lastDropSbStart = 0;

            while (di < nodeDrops.size() || ti < nodeTxs.size())
            {
                const bool takeDrop =
                    (di < nodeDrops.size()) &&
                    (ti >= nodeTxs.size() || nodeDrops[di]->absSlot < nodeTxs[ti]->absSlot);
                if (takeDrop)
                {
                    hasPendingDrop = true;
                    lastDropSlot = nodeDrops[di]->absSlot;
                    lastDropSbStart = nodeDrops[di]->subChStart;
                    ++di;
                }
                else
                {
                    const TxRecord* nextTx = nodeTxs[ti++];
                    if (nextTx->dstL2Id != camDstL2Id)
                    {
                        continue;
                    }
                    if (!hasPendingDrop)
                    {
                        continue;
                    }
                    hasPendingDrop = false;
                    ++postDropNextTxs;
                    const bool samePeriodicSlot =
                        ((nextTx->absSlot - lastDropSlot) % rriSlots == 0) &&
                        (nextTx->subChStart == lastDropSbStart);
                    if (samePeriodicSlot)
                    {
                        ++resumeSameSlotTxs;
                    }
                    const bool collided = hasTxOverlapAt(nextTx->absSlot,
                                                         nextTx->subChStart,
                                                         nextTx->subChLen,
                                                         nextTx->txNodeIdx);
                    if (collided)
                    {
                        ++postDropNextTxCollided;
                        if (samePeriodicSlot)
                        {
                            ++resumeSameSlotCollided;
                        }
                        uint64_t lostPairs = 0;
                        for (const auto& rxEntry : nextTx->expectedRx)
                        {
                            if (!nextTx->decodedRx.count(rxEntry.first))
                            {
                                ++lostPairs;
                            }
                        }
                        postDropNextTxLostPairs += lostPairs;
                        if (samePeriodicSlot)
                        {
                            resumeSameSlotLostPairs += lostPairs;
                        }
                    }
                }
            }
        }
    }
};

} // namespace

int
main(int argc, char* argv[])
{
    std::string sumoCfg;
    std::string sumoBinary = "/Users/hadih/Documents/groupcast-adaptation-ns3/sumo/bin/";
    uint32_t sumoPort = 3400;
    double sumoSyncInterval = 0.1;
    uint32_t numUEs = 100;
    bool enableSensing = true;
    bool enableDcc = false;
    uint32_t dccDropMode = 0;
    uint32_t dccEarlyLeadSlots = 15;
    uint32_t psfchCancelPeriod = 4;
    bool enableReEval = false;
    bool enablePreEmpt = false;
    bool reEvalShiftChain = false;
    bool enableDenm = false;
    double denmStartMs = 4000.0;
    double denmDurationMs = 4000.0;
    double denmUeFraction = 0.20;
    double denmMeanIntervalMs = 100.0;
    uint32_t denmPacketSizeBytes = 190;
    uint32_t denmPriority = 7;
    double denmPdbMs = 20.0;
    bool enablePerPrioRsrp = false;
    int perPrioRsrpStepDb = 3;
    bool enablePerPrioDcc = false;
    double cbrRssiThresDbm = -94.0;
    double rsrpThresDbm = -110.0;
    double txPowerDbm = 23.0;
    double noiseFigureDb = 5.0;
    uint16_t mcs = 7;
    uint32_t packetSizeBytes = 190;
    double rriMs = 100.0;
    double simTimeSec = 12.0;
    double measStartSec = 2.0;
    double shadowingSigmaDb = 3.0;
    uint32_t seed = 1;
    std::string runTag = "mansouri_test";
    std::string outDir = "/tmp/mansouri_eval";

    CommandLine cmd(__FILE__);
    cmd.AddValue("sumoCfg", "Path to SUMO .sumocfg file", sumoCfg);
    cmd.AddValue("sumoBinary", "Path to sumo binary", sumoBinary);
    cmd.AddValue("sumoPort", "Unique TraCI TCP port for this run", sumoPort);
    cmd.AddValue("sumoSyncInterval", "SUMO/TraCI sync step (s)", sumoSyncInterval);
    cmd.AddValue("numUEs", "Number of vehicles/UEs", numUEs);
    cmd.AddValue("enableSensing", "Enable sensing-based Mode 2 (false=Random)", enableSensing);
    cmd.AddValue("enableDcc", "Enable TS 38.214 cl. 8.1.6 packet-drop DCC", enableDcc);
    cmd.AddValue("dccDropMode", "0 = SilentSkip, 1 = ForceRcZero, 2 = PsfchEarlyCancel", dccDropMode);
    cmd.AddValue("dccEarlyLeadSlots", "Lead time in slots before TX for DccDropMode=2", dccEarlyLeadSlots);
    cmd.AddValue("psfchCancelPeriod", "PSFCH cancellation broadcast period in slots (1, 2, or 4)", psfchCancelPeriod);
    cmd.AddValue("enableReEval", "Enable Mode 2 re-evaluation (TS 38.214 cl. 8.1.4)", enableReEval);
    cmd.AddValue("enablePreEmpt", "Enable Mode 2 pre-emption (TS 38.214 cl. 8.1.4)", enablePreEmpt);
    cmd.AddValue("reEvalShiftChain", "Shift remaining SPS chain on Pass-1 re-eval move", reEvalShiftChain);
    cmd.AddValue("enableDenm", "Enable high-priority aperiodic DENM burst traffic", enableDenm);
    cmd.AddValue("denmStartMs", "DENM burst start time (ms)", denmStartMs);
    cmd.AddValue("denmDurationMs", "DENM burst active duration (ms)", denmDurationMs);
    cmd.AddValue("denmUeFraction", "Fraction of UEs generating aperiodic DENMs", denmUeFraction);
    cmd.AddValue("denmMeanIntervalMs", "Mean DENM exponential inter-arrival time (ms)", denmMeanIntervalMs);
    cmd.AddValue("denmPacketSizeBytes", "DENM payload size (bytes)", denmPacketSizeBytes);
    cmd.AddValue("denmPriority", "DENM L2 priority (larger = higher, CAM=4)", denmPriority);
    cmd.AddValue("denmPdbMs", "DENM packet delay budget / dynamic T2 cap (ms)", denmPdbMs);
    cmd.AddValue("enablePerPrioRsrp", "Enable 3GPP 8x8 per-priority SL-RSRP threshold list", enablePerPrioRsrp);
    cmd.AddValue("perPrioRsrpStepDb", "dB step per priority delta in SlThresRsrpList", perPrioRsrpStepDb);
    cmd.AddValue("enablePerPrioDcc", "Enable per-priority cumulative SL-CR & tiered CR_limit(k)", enablePerPrioDcc);
    cmd.AddValue("cbrRssiThresDbm", "SL-RSSI busy threshold for SL-CBR (dBm)", cbrRssiThresDbm);
    cmd.AddValue("rsrpThresDbm", "Initial SL-RSRP exclusion threshold (dBm)", rsrpThresDbm);
    cmd.AddValue("txPowerDbm", "UE TX power (dBm)", txPowerDbm);
    cmd.AddValue("noiseFigureDb", "UE RX noise figure (dB)", noiseFigureDb);
    cmd.AddValue("mcs", "Fixed PSSCH MCS index", mcs);
    cmd.AddValue("packetSizeBytes", "CAM payload size (bytes)", packetSizeBytes);
    cmd.AddValue("rriMs", "Resource reservation interval (ms)", rriMs);
    cmd.AddValue("simTime", "Total simulation duration (s)", simTimeSec);
    cmd.AddValue("measStart", "KPI measurement start time (s)", measStartSec);
    cmd.AddValue("shadowingSigmaDb", "WINNER B1 LOS shadowing std dev (dB)", shadowingSigmaDb);
    cmd.AddValue("seed", "RNG run number", seed);
    cmd.AddValue("runTag", "Output file prefix", runTag);
    cmd.AddValue("outDir", "Output directory", outDir);
    cmd.Parse(argc, argv);

    NS_ABORT_MSG_IF(sumoCfg.empty(), "--sumoCfg must be specified");

    RngSeedManager::SetSeed(1);
    RngSeedManager::SetRun(seed);

    // 1. Create UE nodes and attach SUMO/TraCI Krauss mobility
    NodeContainer ueNodes;
    ueNodes.Create(numUEs);

    MobilityHelper mob;
    mob.SetMobilityModel("ns3::ConstantPositionMobilityModel");
    mob.Install(ueNodes);
    for (uint32_t i = 0; i < numUEs; ++i)
    {
        ueNodes.Get(i)
            ->GetObject<ConstantPositionMobilityModel>()
            ->SetPosition(Vector(-1e5 + static_cast<double>(i) * 10.0, -1e5, 1.5));
    }

    Ptr<TraciClient> traci = CreateObject<TraciClient>();
    traci->SetAttribute("SumoConfigPath", StringValue(sumoCfg));
    traci->SetAttribute("SumoBinaryPath", StringValue(sumoBinary));
    traci->SetAttribute("SynchInterval", TimeValue(Seconds(sumoSyncInterval)));
    traci->SetAttribute("StartTime", TimeValue(Seconds(0)));
    traci->SetAttribute("SumoGUI", BooleanValue(false));
    traci->SetAttribute("SumoPort", UintegerValue(sumoPort));
    traci->SetAttribute("PenetrationRate", DoubleValue(1.0));
    traci->SetAttribute("SumoLogFile", BooleanValue(false));
    traci->SetAttribute("SumoStepLog", BooleanValue(false));
    traci->SetAttribute("SumoSeed", IntegerValue(static_cast<int>(seed)));
    traci->SetAttribute("SumoWaitForSocket", TimeValue(Seconds(1)));

    auto cursor = std::make_shared<uint32_t>(0);
    STARTUP_FCN includeNode = [ueNodes, cursor](std::string) -> Ptr<Node> {
        if (*cursor >= ueNodes.GetN())
        {
            return nullptr;
        }
        return ueNodes.Get((*cursor)++);
    };
    SHUTDOWN_FCN excludeNode = [](Ptr<Node>, std::string) {};
    traci->SumoSetup(includeNode, excludeNode);

    // 2. NR-V2X Mode 2 stack (3GPP Rel-16: mu=0, 10 MHz, 3 subch x 15 RB, MCS 7, N_tx=1)
    Config::SetDefault("ns3::LteRlcUm::MaxTxBufferSize", UintegerValue(999999999));

    Ptr<NrPointToPointEpcHelper> epcHelper = CreateObject<NrPointToPointEpcHelper>();
    Ptr<NrHelper> nrHelper = CreateObject<NrHelper>();
    nrHelper->SetEpcHelper(epcHelper);

    BandwidthPartInfoPtrVector allBwps;
    CcBwpCreator ccBwpCreator;
    const uint8_t numCcPerBand = 1;
    CcBwpCreator::SimpleOperationBandConf bandConfSl(5.89e9,
                                                     10e6,
                                                     numCcPerBand,
                                                     BandwidthPartInfo::V2V_Highway);
    OperationBandInfo bandSl = ccBwpCreator.CreateOperationBandContiguousCc(bandConfSl);

    nrHelper->SetChannelConditionModelAttribute("UpdatePeriod", TimeValue(MilliSeconds(0)));
    nrHelper->SetPathlossAttribute("ShadowingEnabled", BooleanValue(false));
    nrHelper->InitializeOperationBand(&bandSl);
    allBwps = CcBwpCreator::GetAllBwps({bandSl});

    // Replace channel with a clean WINNER II B1 LOS channel (5.89 GHz, zero prop delay)
    Ptr<WinnerB1LosPropagationLossModel> winnerPl = CreateObject<WinnerB1LosPropagationLossModel>();
    winnerPl->SetAttribute("Frequency", DoubleValue(5.89e9));
    winnerPl->SetAttribute("ShadowingSigmaDb", DoubleValue(shadowingSigmaDb));
    Ptr<MultiModelSpectrumChannel> cleanChan = CreateObject<MultiModelSpectrumChannel>();
    cleanChan->AddPropagationLossModel(winnerPl);
    cleanChan->SetAttribute("MaxLossDb", DoubleValue(180.0));
    bandSl.m_cc[0]->m_bwp[0]->m_channel = cleanChan;
    allBwps = CcBwpCreator::GetAllBwps({bandSl});

    nrHelper->SetUePhyAttribute("TxPower", DoubleValue(txPowerDbm));
    nrHelper->SetUePhyAttribute("NoiseFigure", DoubleValue(noiseFigureDb));
    nrHelper->SetUeAntennaAttribute("NumRows", UintegerValue(1));
    nrHelper->SetUeAntennaAttribute("NumColumns", UintegerValue(1));
    nrHelper->SetUeAntennaAttribute("AntennaElement",
                                    PointerValue(CreateObject<IsotropicAntennaModel>()));

    nrHelper->SetUeBwpManagerAlgorithmAttribute("GBR_MC_PUSH_TO_TALK", UintegerValue(0));
    nrHelper->SetUeMacTypeId(NrSlUeMac::GetTypeId());
    nrHelper->SetUeMacAttribute("EnableSensing", BooleanValue(enableSensing));
    nrHelper->SetUeMacAttribute("T1", UintegerValue(2));
    nrHelper->SetUeMacAttribute("T2", UintegerValue(100));
    nrHelper->SetUeMacAttribute("Tproc0", UintegerValue(1));
    nrHelper->SetUeMacAttribute("ActivePoolId", UintegerValue(0));
    nrHelper->SetUeMacAttribute("SlThresPsschRsrp", IntegerValue(static_cast<int>(rsrpThresDbm)));
    nrHelper->SetUeMacAttribute("HigherPriorityValueIsHigher", BooleanValue(true));
    if (enableDenm)
    {
        nrHelper->SetUeMacAttribute("SlDynExclusion", BooleanValue(true));
        nrHelper->SetUeMacAttribute("SlProjectAnnounced", BooleanValue(true));
    }
    if (enablePerPrioRsrp)
    {
        const int baseDbm = static_cast<int>(std::llround(rsrpThresDbm));
        std::ostringstream oss;
        for (int rxP = 1; rxP <= 8; ++rxP)
        {
            for (int txP = 1; txP <= 8; ++txP)
            {
                if (rxP != 1 || txP != 1)
                {
                    oss << ",";
                }
                const int val = std::clamp(baseDbm + perPrioRsrpStepDb * (txP - rxP), -128, 0);
                oss << val;
            }
        }
        nrHelper->SetUeMacAttribute("SlThresRsrpList", StringValue(oss.str()));
    }
    nrHelper->SetUeMacAttribute("EnablePerPriorityDccCrLimit", BooleanValue(enablePerPrioDcc));
    nrHelper->SetUeMacAttribute("ResourcePercentage", UintegerValue(20));
    nrHelper->SetUeMacAttribute("EnableReEvaluation", BooleanValue(enableReEval));
    nrHelper->SetUeMacAttribute("EnablePreEmption", BooleanValue(enablePreEmpt));
    nrHelper->SetUeMacAttribute("ReEvalShiftChainOnSpsConflict", BooleanValue(reEvalShiftChain));
    nrHelper->SetUeMacAttribute("UseTxRntiAsRxSrcL2Id", BooleanValue(true));
    nrHelper->SetUeMacAttribute("EnableCbrMeasurement", BooleanValue(true));
    nrHelper->SetUeMacAttribute("EnableDcc", BooleanValue(enableDcc));
    nrHelper->SetUeMacAttribute("DccDropMode", UintegerValue(dccDropMode));
    nrHelper->SetUeMacAttribute("DccEarlyLeadSlots", UintegerValue(dccEarlyLeadSlots));
    nrHelper->SetUeMacAttribute("DccCbrRssiThresholdDbm", DoubleValue(cbrRssiThresDbm));
    nrHelper->SetUeMacAttribute("DccCbrWindowSlots", UintegerValue(100));
    nrHelper->SetUeMacAttribute("DccCrWindowPastSlots", UintegerValue(999));
    nrHelper->SetUeMacAttribute("DccCrWindowFutureSlots", UintegerValue(0));
    nrHelper->SetUeMacAttribute("DccCbrReportPeriodSlots", UintegerValue(100));

    nrHelper->SetBwpManagerTypeId(TypeId::LookupByName("ns3::NrSlBwpManagerUe"));

    std::set<uint8_t> bwpIdContainer{0};
    NetDeviceContainer ueNetDev = nrHelper->InstallUeDevice(ueNodes, allBwps);

    for (auto it = ueNetDev.Begin(); it != ueNetDev.End(); ++it)
    {
        DynamicCast<NrUeNetDevice>(*it)->UpdateConfig();
    }

    Ptr<NrSlHelper> nrSlHelper = CreateObject<NrSlHelper>();
    nrSlHelper->SetEpcHelper(epcHelper);
    nrSlHelper->SetSlErrorModel("ns3::NrEesmIrT1");
    nrSlHelper->SetUeSlAmcAttribute("AmcModel", EnumValue(NrAmc::ErrorModel));
    nrSlHelper->SetNrSlSchedulerTypeId(NrSlUeMacSchedulerFixedMcs::GetTypeId());
    nrSlHelper->SetUeSlSchedulerAttribute("Mcs", UintegerValue(mcs));
    nrSlHelper->SetUeSlSchedulerAttribute("Use12SymbolsWithoutPsfch", BooleanValue(true));
    nrSlHelper->SetUeSlSchedulerAttribute("SciOnEveryTx", BooleanValue(true));

    nrSlHelper->PrepareUeForSidelink(ueNetDev, bwpIdContainer);

    // 3GPP Rel-16 Sidelink Resource Pool: mu=0, 10 MHz (52 RB), 3 subch x 15 RB = 45 RB
    LteRrcSap::SlResourcePoolNr slResourcePoolNr;
    Ptr<NrSlCommResourcePoolFactory> ptrFactory = Create<NrSlCommResourcePoolFactory>();
    std::vector<std::bitset<1>> slBitmap(10, std::bitset<1>(1));
    ptrFactory->SetSlTimeResources(slBitmap);
    ptrFactory->SetSlSensingWindow(1100); // 3GPP TS 38.331 sl-SensingWindow = ms1100
    ptrFactory->SetSlSelectionWindow(5);
    ptrFactory->SetSlFreqResourcePscch(10);
    ptrFactory->SetSlSubchannelSize(15); // 3 subchannels in 10 MHz (52 RBs)
    ptrFactory->SetSlMaxNumPerReserve(2);
    ptrFactory->SetSlPsfchPeriod(0); // HARQ retransmissions disabled
    std::list<uint16_t> rriList = {static_cast<uint16_t>(rriMs)};
    ptrFactory->SetSlResourceReservePeriodList(rriList);
    slResourcePoolNr = ptrFactory->CreatePool();

    LteRrcSap::SlResourcePoolConfigNr slresoPoolConfigNr;
    slresoPoolConfigNr.haveSlResourcePoolConfigNr = true;
    slresoPoolConfigNr.slResourcePoolId.id = 0;
    slresoPoolConfigNr.slResourcePool = slResourcePoolNr;

    LteRrcSap::SlBwpPoolConfigCommonNr slBwpPoolConfigCommonNr;
    slBwpPoolConfigCommonNr.slTxPoolSelectedNormal[0] = slresoPoolConfigNr;

    LteRrcSap::Bwp bwp;
    bwp.numerology = 0; // 15 kHz SCS -> 1 ms slots -> 300 candidate resources / 100 ms
    bwp.symbolsPerSlots = 14;
    bwp.rbPerRbg = 1;
    bwp.bandwidth = 10000000 / 100000; // 100 (in units of 100 kHz = 10 MHz)

    LteRrcSap::SlBwpGeneric slBwpGeneric;
    slBwpGeneric.bwp = bwp;
    slBwpGeneric.slLengthSymbols = LteRrcSap::GetSlLengthSymbolsEnum(14);
    slBwpGeneric.slStartSymbol = LteRrcSap::GetSlStartSymbolEnum(0);

    LteRrcSap::SlBwpConfigCommonNr slBwpConfigCommonNr;
    slBwpConfigCommonNr.haveSlBwpGeneric = true;
    slBwpConfigCommonNr.slBwpGeneric = slBwpGeneric;
    slBwpConfigCommonNr.haveSlBwpPoolConfigCommonNr = true;
    slBwpConfigCommonNr.slBwpPoolConfigCommonNr = slBwpPoolConfigCommonNr;

    LteRrcSap::SlFreqConfigCommonNr slFreConfigCommonNr;
    slFreConfigCommonNr.slBwpList[0] = slBwpConfigCommonNr;

    LteRrcSap::TddUlDlConfigCommon tddUlDlConfigCommon;
    tddUlDlConfigCommon.tddPattern = "UL|UL|UL|UL|UL|UL|UL|UL|UL|UL|";

    LteRrcSap::SlPreconfigGeneralNr slPreconfigGeneralNr;
    slPreconfigGeneralNr.slTddConfig = tddUlDlConfigCommon;

    LteRrcSap::SlUeSelectedConfig slUeSelectedPreConfig;
    slUeSelectedPreConfig.slProbResourceKeep = 0.0;
    LteRrcSap::SlPsschTxParameters psschParams;
    psschParams.slMaxTxTransNumPssch = 1; // N_tx = 1 (HARQ retx disabled)
    LteRrcSap::SlPsschTxConfigList pscchTxConfigList;
    pscchTxConfigList.slPsschTxParameters[0] = psschParams;
    slUeSelectedPreConfig.slPsschTxConfigList = pscchTxConfigList;

    LteRrcSap::SidelinkPreconfigNr slPreConfigNr;
    slPreConfigNr.slPreconfigGeneral = slPreconfigGeneralNr;
    slPreConfigNr.slUeSelectedPreConfig = slUeSelectedPreConfig;
    slPreConfigNr.slPreconfigFreqInfoList[0] = slFreConfigCommonNr;

    nrSlHelper->InstallNrSlPreConfiguration(ueNetDev, slPreConfigNr);

    // 3. Internet stack + Broadcast SL Bearers + 10 Hz 190-byte CAM traffic
    InternetStackHelper internet;
    internet.Install(ueNodes);
    Ipv4InterfaceContainer ueIpIface = epcHelper->AssignUeIpv4Address(ueNetDev);

    Ipv4StaticRoutingHelper ipv4RoutingHelper;
    for (uint32_t u = 0; u < ueNodes.GetN(); ++u)
    {
        Ptr<Ipv4StaticRouting> ueStaticRouting =
            ipv4RoutingHelper.GetStaticRouting(ueNodes.Get(u)->GetObject<Ipv4>());
        ueStaticRouting->SetDefaultRoute(epcHelper->GetUeDefaultGatewayAddress(), 1);
    }

    const uint32_t dstL2Id = 254;
    const Ipv4Address groupAddress4("225.0.0.1");
    const uint16_t port = 8000;

    SidelinkInfo slInfo;
    slInfo.m_castType = SidelinkInfo::CastType::Broadcast;
    slInfo.m_dstL2Id = dstL2Id;
    slInfo.m_rri = MilliSeconds(static_cast<uint64_t>(rriMs));
    slInfo.m_dynamic = false;
    slInfo.m_pdb = MilliSeconds(static_cast<uint64_t>(rriMs));
    slInfo.m_harqEnabled = false;
    slInfo.m_priority = 4;

    Ptr<LteSlTft> tftTx =
        Create<LteSlTft>(LteSlTft::Direction::BIDIRECTIONAL, groupAddress4, slInfo);
    nrSlHelper->ActivateNrSlBearer(Seconds(0.1), ueNetDev, tftTx);

    Ptr<UniformRandomVariable> startRv = CreateObject<UniformRandomVariable>();
    startRv->SetStream(100 + seed);

    for (uint32_t u = 0; u < numUEs; ++u)
    {
        UdpClientHelper client(groupAddress4, port);
        client.SetAttribute("MaxPackets", UintegerValue(0xFFFFFFFF));
        client.SetAttribute("Interval", TimeValue(MilliSeconds(static_cast<uint64_t>(rriMs))));
        client.SetAttribute("PacketSize", UintegerValue(packetSizeBytes));
        ApplicationContainer txApp = client.Install(ueNodes.Get(u));
        const double tStart = 0.5 + startRv->GetValue(0.0, rriMs * 1e-3);
        txApp.Start(Seconds(tStart));
        txApp.Stop(Seconds(simTimeSec));

        PacketSinkHelper sink("ns3::UdpSocketFactory",
                              InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer rxApp = sink.Install(ueNodes.Get(u));
        rxApp.Start(Seconds(0.2));
        rxApp.Stop(Seconds(simTimeSec));
    }

    const uint32_t denmDstL2Id = 253;
    const double denmStartSec = denmStartMs * 1e-3;
    const double denmEndSec = (denmStartMs + denmDurationMs) * 1e-3;
    if (enableDenm)
    {
        const Ipv4Address denmGroupAddress4("225.0.0.2");
        const uint16_t denmPort = 8001;

        SidelinkInfo slDenmInfo;
        slDenmInfo.m_castType = SidelinkInfo::CastType::Broadcast;
        slDenmInfo.m_dstL2Id = denmDstL2Id;
        slDenmInfo.m_rri = MilliSeconds(0);
        slDenmInfo.m_dynamic = true;
        slDenmInfo.m_pdb = MilliSeconds(static_cast<uint64_t>(denmPdbMs));
        slDenmInfo.m_harqEnabled = false;
        slDenmInfo.m_priority = static_cast<uint8_t>(denmPriority);

        Ptr<LteSlTft> tftDenm = Create<LteSlTft>(LteSlTft::Direction::BIDIRECTIONAL,
                                                 denmGroupAddress4,
                                                 denmPort,
                                                 slDenmInfo);
        nrSlHelper->ActivateNrSlBearer(Seconds(0.1), ueNetDev, tftDenm);

        uint32_t denmRank = 0;
        const uint32_t targetDenmUes =
            static_cast<uint32_t>(std::llround(static_cast<double>(numUEs) * denmUeFraction));
        for (uint32_t u = 0; u < numUEs; ++u)
        {
            PacketSinkHelper denmSink("ns3::UdpSocketFactory",
                                      InetSocketAddress(Ipv4Address::GetAny(), denmPort));
            ApplicationContainer denmRxApp = denmSink.Install(ueNodes.Get(u));
            denmRxApp.Start(Seconds(0.2));
            denmRxApp.Stop(Seconds(simTimeSec));

            const uint32_t curB =
                static_cast<uint32_t>(std::floor(static_cast<double>(u + 1) * denmUeFraction + 1e-9));
            const uint32_t prevB =
                static_cast<uint32_t>(std::floor(static_cast<double>(u) * denmUeFraction + 1e-9));
            if (curB > prevB && denmRank < targetDenmUes)
            {
                Ptr<DenmBurstApp> app = CreateObject<DenmBurstApp>();
                app->Setup(InetSocketAddress(denmGroupAddress4, denmPort),
                           denmPacketSizeBytes,
                           denmMeanIntervalMs,
                           20.0,
                           300.0,
                           5000 + static_cast<int64_t>(seed) * 500 + denmRank);
                app->SetStartTime(Seconds(denmStartSec));
                app->SetStopTime(Seconds(denmEndSec));
                ueNodes.Get(u)->AddApplication(app);
                ++denmRank;
            }
        }
    }

    // 4. Hook MAC TX, SpectrumPhy RX, and SL-CBR/DCC traces
    MansouriCollector collector;
    collector.measStartSec = measStartSec;
    collector.measEndSec = simTimeSec;
    collector.camDstL2Id = dstL2Id;
    collector.denmDstL2Id = denmDstL2Id;
    collector.enableDenm = enableDenm;
    collector.denmStartSec = denmStartSec;
    collector.denmEndSec = denmEndSec;
    collector.rriSlots = static_cast<uint64_t>(std::llround(rriMs));
    collector.ueNodes = ueNodes;
    collector.probeNodeIdx = numUEs / 2;
    collector.psfchPlModel = winnerPl;
    collector.psfchTxPowerDbm = txPowerDbm;
    collector.psfchRxThresDbm = rsrpThresDbm;
    collector.psfchCancelPeriod = psfchCancelPeriod;
    collector.dccEarlyLeadSlots = dccEarlyLeadSlots;
    collector.ueMacs.resize(numUEs);
    collector.Init();

    for (uint32_t u = 0; u < numUEs; ++u)
    {
        Ptr<NrUeNetDevice> dev = DynamicCast<NrUeNetDevice>(ueNetDev.Get(u));
        Ptr<NrSlUeMac> mac = DynamicCast<NrSlUeMac>(dev->GetMac(0));
        collector.ueMacs[u] = mac;
        Ptr<NrUePhy> phy = dev->GetPhy(0);
        Ptr<NrSpectrumPhy> spec = phy->GetSpectrumPhy();
        PointerValue schedPtr;
        mac->GetAttribute("NrSlUeMacScheduler", schedPtr);
        Ptr<NrSlUeMacScheduler> sched = schedPtr.Get<NrSlUeMacScheduler>();
        if (sched)
        {
            sched->TraceConnectWithoutContext(
                "GrantCreated",
                MakeCallback(&MansouriCollector::OnGrantCreated, &collector));
        }
        mac->TraceConnectWithoutContext(
            "SlPsfchCancelTxTrace",
            MakeBoundCallback(
                +[](MansouriCollector* col,
                    uint32_t nodeIdx,
                    uint16_t txRnti,
                    uint64_t txSlotNorm,
                    uint64_t cancelledSlotNorm,
                    uint16_t sbStart,
                    uint16_t sbLen) {
                    col->OnPsfchCancelTx(nodeIdx,
                                         txRnti,
                                         txSlotNorm,
                                         cancelledSlotNorm,
                                         sbStart,
                                         sbLen);
                },
                &collector,
                u));
        mac->TraceConnectWithoutContext(
            "SlDccDropTrace",
            MakeBoundCallback(
                +[](MansouriCollector* col,
                    uint32_t nodeIdx,
                    uint16_t rnti,
                    uint64_t slotNorm,
                    uint16_t sbStart,
                    uint16_t sbLen,
                    bool forcedRc0) {
                    col->OnDccDrop(nodeIdx, rnti, slotNorm, sbStart, sbLen, forcedRc0);
                },
                &collector,
                u));
        mac->TraceConnectWithoutContext(
            "SlPsschScheduling",
            MakeBoundCallback(
                +[](MansouriCollector* col, uint32_t txIdx, SlPsschUeMacStatParameters p) {
                    col->OnPsschTx(txIdx, p);
                },
                &collector,
                u));
        mac->TraceConnectWithoutContext(
            "SlCbrTrace",
            MakeBoundCallback(
                +[](MansouriCollector* col,
                    uint32_t nodeIdx,
                    uint16_t rnti,
                    uint64_t slotNorm,
                    double cbr,
                    double cr,
                    double crLimit,
                    bool dropped) {
                    col->OnSlCbr(nodeIdx, rnti, slotNorm, cbr, cr, crLimit, dropped);
                },
                &collector,
                u));
        mac->TraceConnectWithoutContext(
            "ReEvaluationTrace",
            MakeCallback(&MansouriCollector::OnReEvalReport, &collector));
        spec->TraceConnectWithoutContext(
            "RxPsschTraceUe",
            MakeBoundCallback(
                +[](MansouriCollector* col, uint32_t rxIdx, SlRxDataPacketTraceParams p) {
                    col->OnPsschRx(rxIdx, p);
                },
                &collector,
                u));
    }

    Simulator::Stop(Seconds(simTimeSec + 0.05));
    Simulator::Run();
    Simulator::Destroy();

    // 5. Finalize & write CSVs
    collector.FinalizeBins();
    std::filesystem::create_directories(outDir);

    auto writeBinsCsv = [&](const std::string& path, const std::vector<DistBinStats>& vec) {
        std::ofstream f(path);
        f << "dist_min_m,dist_max_m,dist_mid_m,expected_pairs,decoded_pairs,pdr,"
             "collision_lost_pairs,outage_lost_pairs,collision_ratio,outage_ratio\n";
        for (uint32_t b = 0; b < collector.numBins; ++b)
        {
            const auto& st = vec[b];
            const double dMin = b * collector.binWidthM;
            const double dMax = (b + 1) * collector.binWidthM;
            const double dMid = 0.5 * (dMin + dMax);
            const double pdr =
                (st.expectedPairs > 0) ? (static_cast<double>(st.decodedPairs) / st.expectedPairs) : 0.0;
            const double colR =
                (st.expectedPairs > 0)
                    ? (static_cast<double>(st.collisionLostPairs) / st.expectedPairs)
                    : 0.0;
            const double outR =
                (st.expectedPairs > 0)
                    ? (static_cast<double>(st.outageLostPairs) / st.expectedPairs)
                    : 0.0;
            f << std::fixed << std::setprecision(6) << dMin << "," << dMax << "," << dMid << ","
              << st.expectedPairs << "," << st.decodedPairs << "," << pdr << ","
              << st.collisionLostPairs << "," << st.outageLostPairs << "," << colR << "," << outR
              << "\n";
        }
    };

    writeBinsCsv(outDir + "/" + runTag + "_bins.csv", collector.bins);
    if (enableDenm)
    {
        writeBinsCsv(outDir + "/" + runTag + "_cam_bins.csv", collector.camBins);
        writeBinsCsv(outDir + "/" + runTag + "_cam_burst_bins.csv", collector.camBurstBins);
        writeBinsCsv(outDir + "/" + runTag + "_denm_bins.csv", collector.denmBins);
    }

    {
        std::ofstream f(outDir + "/" + runTag + "_cbr.csv");
        f << "time_ms,probe_rnti,probe_cbr,mean_cbr,cr,cr_limit\n";
        for (const auto& s : collector.probeCbrSamples)
        {
            const uint64_t slot = static_cast<uint64_t>(std::llround(s.timeMs));
            double meanCbr = s.cbr;
            auto it = collector.meanCbrBySlot.find(slot);
            if (it != collector.meanCbrBySlot.end() && it->second.second > 0)
            {
                meanCbr = it->second.first / it->second.second;
            }
            f << std::fixed << std::setprecision(6) << s.timeMs << "," << s.rnti << "," << s.cbr
              << "," << meanCbr << "," << s.cr << "," << s.crLimit << "\n";
        }
    }

    double sumCbr = 0.0;
    uint32_t nCbr = 0;
    double sumBurstCbr = 0.0;
    uint32_t nBurstCbr = 0;
    for (const auto& kv : collector.meanCbrBySlot)
    {
        if (kv.first >= static_cast<uint64_t>(measStartSec * 1000.0) && kv.second.second > 0)
        {
            const double meanSlotCbr = kv.second.first / kv.second.second;
            sumCbr += meanSlotCbr;
            ++nCbr;
            if (enableDenm &&
                kv.first >= static_cast<uint64_t>(std::llround(denmStartMs)) &&
                kv.first <= static_cast<uint64_t>(std::llround(denmStartMs + denmDurationMs)))
            {
                sumBurstCbr += meanSlotCbr;
                ++nBurstCbr;
            }
        }
    }
    const double avgCbr = (nCbr > 0) ? (sumCbr / nCbr) : 0.0;
    const double burstAvgCbr = (nBurstCbr > 0) ? (sumBurstCbr / nBurstCbr) : avgCbr;
    auto binPdrOf = [&](const std::vector<DistBinStats>& vec, double distM) {
        uint32_t b = std::min(collector.numBins - 1, static_cast<uint32_t>(distM / collector.binWidthM));
        const auto& st = vec[b];
        return (st.expectedPairs > 0) ? (static_cast<double>(st.decodedPairs) / st.expectedPairs) : 0.0;
    };
    auto binPdr = [&](double distM) { return binPdrOf(collector.bins, distM); };

    {
        std::ofstream f(outDir + "/" + runTag + "_summary.csv");
        f << "run_tag,num_ues,enable_sensing,enable_dcc,dcc_drop_mode,enable_reeval,enable_preempt,"
             "sim_time_s,total_tx,dcc_drops,grants_created,dcc_announced_drops,ghost_wasted_slots,"
             "slots_stolen_after_drop,post_drop_next_txs,post_drop_next_tx_collided,"
             "post_drop_next_tx_lost_pairs,resume_same_slot_txs,resume_same_slot_collided,"
             "resume_same_slot_lost_pairs,reeval_triggers,reeval_replaced,preempt_triggers,"
             "preempt_replaced,psfch_cancel_tx,psfch_cancel_rx,avg_cbr,pdr_100m,pdr_200m,pdr_300m,pdr_400m,"
             "cam_tx,denm_tx,denm_reclaimed_drops,cam_pdr_100m,cam_pdr_200m,cam_pdr_300m,"
             "cam_burst_pdr_100m,cam_burst_pdr_200m,cam_burst_pdr_300m,"
             "denm_pdr_100m,denm_pdr_200m,denm_pdr_300m,burst_avg_cbr\n";
        f << runTag << "," << numUEs << "," << enableSensing << "," << enableDcc << ","
          << dccDropMode << "," << enableReEval << "," << enablePreEmpt << "," << simTimeSec << ","
          << collector.totalTxInMeas << "," << collector.totalDccDropsInMeas << ","
          << collector.grantsCreatedInMeas << "," << collector.dccAnnouncedDrops << ","
          << collector.ghostWastedSlots << "," << collector.slotsStolenAfterDrop << ","
          << collector.postDropNextTxs << "," << collector.postDropNextTxCollided << ","
          << collector.postDropNextTxLostPairs << "," << collector.resumeSameSlotTxs << ","
          << collector.resumeSameSlotCollided << "," << collector.resumeSameSlotLostPairs << ","
          << collector.reevalTriggersInMeas << "," << collector.reevalReplacedInMeas << ","
          << collector.preemptTriggersInMeas << "," << collector.preemptReplacedInMeas << ","
          << collector.psfchCancelTxInMeas << "," << collector.psfchCancelRxInMeas << ","
          << std::fixed << std::setprecision(6) << avgCbr << "," << binPdr(100.0) << ","
          << binPdr(200.0) << "," << binPdr(300.0) << "," << binPdr(400.0) << ","
          << collector.camTxInMeas << "," << collector.denmTxInMeas << ","
          << collector.denmReclaimedDrops << "," << binPdrOf(collector.camBins, 100.0) << ","
          << binPdrOf(collector.camBins, 200.0) << "," << binPdrOf(collector.camBins, 300.0) << ","
          << binPdrOf(collector.camBurstBins, 100.0) << "," << binPdrOf(collector.camBurstBins, 200.0) << ","
          << binPdrOf(collector.camBurstBins, 300.0) << "," << binPdrOf(collector.denmBins, 100.0) << ","
          << binPdrOf(collector.denmBins, 200.0) << "," << binPdrOf(collector.denmBins, 300.0) << ","
          << burstAvgCbr << "\n";
    }

    std::cout << "SUMMARY " << runTag << ": UEs=" << numUEs << " dcc=" << enableDcc
              << " mode=" << dccDropMode << " reeval=" << enableReEval << " tx="
              << collector.totalTxInMeas << " (cam=" << collector.camTxInMeas
              << ", denm=" << collector.denmTxInMeas << ") drops=" << collector.totalDccDropsInMeas
              << " grants=" << collector.grantsCreatedInMeas
              << " ghost=" << collector.ghostWastedSlots << "/" << collector.dccAnnouncedDrops
              << " (denmReclaim=" << collector.denmReclaimedDrops << ")"
              << " stolen=" << collector.slotsStolenAfterDrop
              << " postDropColl=" << collector.postDropNextTxCollided << "/"
              << collector.postDropNextTxs << " (sameSlot=" << collector.resumeSameSlotCollided
              << "/" << collector.resumeSameSlotTxs << ", lostPairs="
              << collector.postDropNextTxLostPairs << ")"
              << " reeval=" << collector.reevalTriggersInMeas << "/"
              << collector.reevalReplacedInMeas
              << " psfchCancel=" << collector.psfchCancelTxInMeas << "/"
              << collector.psfchCancelRxInMeas
              << " avgCBR=" << std::fixed
              << std::setprecision(3) << avgCbr << " (burstCBR=" << burstAvgCbr << ")"
              << " PDR@100/200/300m=" << binPdr(100.0) << "/"
              << binPdr(200.0) << "/" << binPdr(300.0);
    if (enableDenm)
    {
        std::cout << " DENM@100/200/300m=" << binPdrOf(collector.denmBins, 100.0) << "/"
                  << binPdrOf(collector.denmBins, 200.0) << "/"
                  << binPdrOf(collector.denmBins, 300.0)
                  << " CAM_burst@100/200/300m=" << binPdrOf(collector.camBurstBins, 100.0) << "/"
                  << binPdrOf(collector.camBurstBins, 200.0) << "/"
                  << binPdrOf(collector.camBurstBins, 300.0);
    }
    std::cout << std::endl;
    return 0;
}
