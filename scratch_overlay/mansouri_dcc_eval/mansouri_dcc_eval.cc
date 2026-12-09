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
    uint64_t absSlot{0};
    uint16_t subChStart{0};
    uint16_t subChLen{1};
    double txTimeSec{0.0};
    std::vector<std::pair<uint32_t, double>> expectedRx; // (rxNodeIdx, distM)
    std::unordered_set<uint32_t> decodedRx;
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

class MansouriCollector
{
  public:
    double measStartSec{2.0};
    double measEndSec{12.0};
    double maxDistM{600.0};
    double binWidthM{25.0};
    uint32_t numBins{24};
    uint32_t probeNodeIdx{0};
    NodeContainer ueNodes;
    std::unordered_map<uint16_t, uint32_t> rntiToNodeIdx;
    std::unordered_map<uint64_t, std::vector<TxRecord>> txBySlot; // key: absSlot
    std::vector<DistBinStats> bins;
    std::vector<CbrSample> probeCbrSamples;
    std::map<uint64_t, std::pair<double, uint32_t>> meanCbrBySlot; // slot -> (sumCbr, count)
    uint64_t totalTxInMeas{0};
    uint64_t totalDccDropsInMeas{0};
    uint64_t reevalTriggersInMeas{0};
    uint64_t reevalReplacedInMeas{0};
    uint64_t preemptTriggersInMeas{0};
    uint64_t preemptReplacedInMeas{0};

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
    }

    void OnPsschTx(uint32_t txIdx, SlPsschUeMacStatParameters params)
    {
        const double tSec = params.timeMs * 1e-3;
        if (tSec < measStartSec || tSec > measEndSec)
        {
            return;
        }
        const uint64_t absSlot = static_cast<uint64_t>(std::llround(params.timeMs)); // mu=0: 1ms/slot
        const uint16_t subChStart =
            (params.subChannelSize > 0) ? (params.rbStart / params.subChannelSize) : 0;
        const uint16_t subChLen =
            (params.subChannelSize > 0) ? (params.rbLength / params.subChannelSize) : 1;

        Vector txPos = ueNodes.Get(txIdx)->GetObject<MobilityModel>()->GetPosition();
        if (txPos.x < -1e4)
        {
            return;
        }

        TxRecord rec;
        rec.txRnti = params.rnti;
        rec.txNodeIdx = txIdx;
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
                if (rec.txRnti == params.m_txRnti)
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
                for (const auto& rxEntry : tx.expectedRx)
                {
                    const uint32_t rxIdx = rxEntry.first;
                    const double d = rxEntry.second;
                    uint32_t b = static_cast<uint32_t>(d / binWidthM);
                    if (b >= numBins)
                    {
                        b = numBins - 1;
                    }
                    bins[b].expectedPairs++;
                    if (tx.decodedRx.count(rxIdx))
                    {
                        bins[b].decodedPairs++;
                    }
                    else if (txNodesInSlot.count(rxIdx) || hasCoChannelInterferer)
                    {
                        bins[b].collisionLostPairs++;
                    }
                    else
                    {
                        bins[b].outageLostPairs++;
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
    bool enableReEval = false;
    bool enablePreEmpt = false;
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
    cmd.AddValue("enableReEval", "Enable Mode 2 re-evaluation (TS 38.214 cl. 8.1.4)", enableReEval);
    cmd.AddValue("enablePreEmpt", "Enable Mode 2 pre-emption (TS 38.214 cl. 8.1.4)", enablePreEmpt);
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
    nrHelper->SetUeMacAttribute("ResourcePercentage", UintegerValue(20));
    nrHelper->SetUeMacAttribute("EnableReEvaluation", BooleanValue(enableReEval));
    nrHelper->SetUeMacAttribute("EnablePreEmption", BooleanValue(enablePreEmpt));
    nrHelper->SetUeMacAttribute("UseTxRntiAsRxSrcL2Id", BooleanValue(true));
    nrHelper->SetUeMacAttribute("EnableCbrMeasurement", BooleanValue(true));
    nrHelper->SetUeMacAttribute("EnableDcc", BooleanValue(enableDcc));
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

    // 4. Hook MAC TX, SpectrumPhy RX, and SL-CBR/DCC traces
    MansouriCollector collector;
    collector.measStartSec = measStartSec;
    collector.measEndSec = simTimeSec;
    collector.ueNodes = ueNodes;
    collector.probeNodeIdx = numUEs / 2;
    collector.Init();

    for (uint32_t u = 0; u < numUEs; ++u)
    {
        Ptr<NrUeNetDevice> dev = DynamicCast<NrUeNetDevice>(ueNetDev.Get(u));
        Ptr<NrSlUeMac> mac = DynamicCast<NrSlUeMac>(dev->GetMac(0));
        Ptr<NrUePhy> phy = dev->GetPhy(0);
        Ptr<NrSpectrumPhy> spec = phy->GetSpectrumPhy();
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

    {
        std::ofstream f(outDir + "/" + runTag + "_bins.csv");
        f << "dist_min_m,dist_max_m,dist_mid_m,expected_pairs,decoded_pairs,pdr,"
             "collision_lost_pairs,outage_lost_pairs,collision_ratio,outage_ratio\n";
        for (uint32_t b = 0; b < collector.numBins; ++b)
        {
            const auto& st = collector.bins[b];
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
    for (const auto& kv : collector.meanCbrBySlot)
    {
        if (kv.first >= static_cast<uint64_t>(measStartSec * 1000.0) && kv.second.second > 0)
        {
            sumCbr += kv.second.first / kv.second.second;
            ++nCbr;
        }
    }
    const double avgCbr = (nCbr > 0) ? (sumCbr / nCbr) : 0.0;
    auto binPdr = [&](double distM) {
        uint32_t b = std::min(collector.numBins - 1, static_cast<uint32_t>(distM / collector.binWidthM));
        const auto& st = collector.bins[b];
        return (st.expectedPairs > 0) ? (static_cast<double>(st.decodedPairs) / st.expectedPairs) : 0.0;
    };

    {
        std::ofstream f(outDir + "/" + runTag + "_summary.csv");
        f << "run_tag,num_ues,enable_sensing,enable_dcc,enable_reeval,enable_preempt,sim_time_s,"
             "total_tx,dcc_drops,reeval_triggers,reeval_replaced,preempt_triggers,preempt_replaced,"
             "avg_cbr,pdr_100m,pdr_200m,pdr_300m,pdr_400m\n";
        f << runTag << "," << numUEs << "," << enableSensing << "," << enableDcc << ","
          << enableReEval << "," << enablePreEmpt << "," << simTimeSec << ","
          << collector.totalTxInMeas << "," << collector.totalDccDropsInMeas << ","
          << collector.reevalTriggersInMeas << "," << collector.reevalReplacedInMeas << ","
          << collector.preemptTriggersInMeas << "," << collector.preemptReplacedInMeas << ","
          << std::fixed << std::setprecision(6) << avgCbr << "," << binPdr(100.0) << ","
          << binPdr(200.0) << "," << binPdr(300.0) << "," << binPdr(400.0) << "\n";
    }

    std::cout << "SUMMARY " << runTag << ": UEs=" << numUEs << " sensing=" << enableSensing
              << " dcc=" << enableDcc << " reeval=" << enableReEval << " preempt=" << enablePreEmpt
              << " tx=" << collector.totalTxInMeas << " drops=" << collector.totalDccDropsInMeas
              << " reeval(trig/repl)=" << collector.reevalTriggersInMeas << "/"
              << collector.reevalReplacedInMeas << " preempt=" << collector.preemptTriggersInMeas
              << " avgCBR=" << std::fixed << std::setprecision(3) << avgCbr
              << " PDR@100/200/300/400m=" << binPdr(100.0) << "/" << binPdr(200.0) << "/"
              << binPdr(300.0) << "/" << binPdr(400.0) << std::endl;
    return 0;
}
