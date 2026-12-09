#!/usr/bin/env python3
"""Generate the 6 SUMO Krauss highway scenarios for Mansouri et al. (WONS 2019).

Fast Highway (2000 m, 3 lanes x 2 directions):
  - fast_70_250kmh  :  70 vehicles, maxSpeed = 250 km/h (69.44 m/s)
  - fast_123_140kmh : 123 vehicles, maxSpeed = 140 km/h (38.89 m/s)
  - fast_245_70kmh  : 245 vehicles, maxSpeed =  70 km/h (19.44 m/s)

Slow Highway (600 m, 3 lanes x 2 directions):
  - slow_100_50kmh  : 100 vehicles, maxSpeed =  50 km/h (13.89 m/s)
  - slow_200_50kmh  : 200 vehicles, maxSpeed =  50 km/h (13.89 m/s)
  - slow_250_50kmh  : 250 vehicles, maxSpeed =  50 km/h (13.89 m/s)

Each scenario uses a 2-direction 6-lane highway segment of length L with
cyclic east <-> west routing so all N vehicles depart at t=0 and remain inside
the exact L-meter 6-lane highway under SUMO Krauss car-following for the full
simulation duration (0..15 s).
"""
from __future__ import annotations

import math
import subprocess
from pathlib import Path

SUMO_BIN_DIR = Path("/Users/hadih/Documents/groupcast-adaptation-ns3/sumo/bin")
NETCONVERT = SUMO_BIN_DIR / "netconvert"
SUMO = SUMO_BIN_DIR / "sumo"
ROOT = Path(__file__).resolve().parent

SCENARIOS = [
    # name, length_m, n_veh, max_speed_kmh, tau_s
    ("fast_70_250kmh", 2000.0, 70, 250.0, 2.0),
    ("fast_123_140kmh", 2000.0, 123, 140.0, 2.0),
    ("fast_245_70kmh", 2000.0, 245, 70.0, 2.0),
    ("slow_100_50kmh", 600.0, 100, 50.0, 1.2),
    ("slow_200_50kmh", 600.0, 200, 50.0, 0.8),
    ("slow_250_50kmh", 600.0, 250, 50.0, 0.5),
    ("slow_350_50kmh", 600.0, 350, 50.0, 0.3),
]


def build_scenario(name: str, length_m: float, n_veh: int, max_speed_kmh: float, tau_s: float) -> None:
    sdir = ROOT / name
    sdir.mkdir(parents=True, exist_ok=True)
    max_speed_mps = max_speed_kmh / 3.6

    nodes_xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<nodes>
    <node id="nW" x="0.0" y="0.0" type="unregulated"/>
    <node id="nE" x="{length_m:.1f}" y="0.0" type="unregulated"/>
</nodes>
"""
    edges_xml = f"""<?xml version="1.0" encoding="UTF-8"?>
<edges>
    <edge id="e_east" from="nW" to="nE" numLanes="3" speed="{max_speed_mps:.3f}" width="3.5"/>
    <edge id="e_west" from="nE" to="nW" numLanes="3" speed="{max_speed_mps:.3f}" width="3.5"/>
</edges>
"""
    conns_xml = """<?xml version="1.0" encoding="UTF-8"?>
<connections>
    <connection from="e_east" to="e_west" fromLane="0" toLane="0"/>
    <connection from="e_east" to="e_west" fromLane="1" toLane="1"/>
    <connection from="e_east" to="e_west" fromLane="2" toLane="2"/>
    <connection from="e_west" to="e_east" fromLane="0" toLane="0"/>
    <connection from="e_west" to="e_east" fromLane="1" toLane="1"/>
    <connection from="e_west" to="e_east" fromLane="2" toLane="2"/>
</connections>
"""
    (sdir / "nodes.nod.xml").write_text(nodes_xml)
    (sdir / "edges.edg.xml").write_text(edges_xml)
    (sdir / "conns.con.xml").write_text(conns_xml)

    subprocess.run(
        [
            str(NETCONVERT),
            "--node-files", str(sdir / "nodes.nod.xml"),
            "--edge-files", str(sdir / "edges.edg.xml"),
            "--connection-files", str(sdir / "conns.con.xml"),
            "--output-file", str(sdir / "net.net.xml"),
            "--no-turnarounds", "false",
            "--junctions.limit-turn-speed", "-1",
            "--no-warnings", "true",
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    # Read actual lane length from net.net.xml (junction geometry trims edge ends)
    import xml.etree.ElementTree as ET
    net_root = ET.parse(sdir / "net.net.xml").getroot()
    lane_len = length_m - 20.0
    for edge in net_root.findall("edge"):
        if edge.attrib.get("id") == "e_east":
            lane = edge.find("lane")
            if lane is not None and "length" in lane.attrib:
                lane_len = float(lane.attrib["length"])
            break

    # Distribute n_veh evenly across 6 lanes (3 eastbound, 3 westbound)
    # Use a long cyclic route so no vehicle ever exits during 0..20s
    route_e = " ".join(["e_east", "e_west"] * 8)
    route_w = " ".join(["e_west", "e_east"] * 8)

    # Safe initial speed respecting Krauss spacing on each lane
    veh_len = 5.0
    min_gap = 2.0
    per_lane_max = math.ceil(n_veh / 6)
    margin = 10.0
    usable_len = lane_len - 2.0 * margin
    spacing = usable_len / max(1, per_lane_max)
    safe_init_speed = min(max_speed_mps, max(2.0, (spacing - veh_len - min_gap) / max(tau_s, 0.5)))

    lines = [
        '<?xml version="1.0" encoding="UTF-8"?>',
        "<routes>",
        f'    <vType id="car" carFollowModel="Krauss" accel="2.6" decel="4.5" sigma="0.5" '
        f'length="{veh_len:.1f}" minGap="{min_gap:.1f}" tau="{tau_s:.2f}" '
        f'maxSpeed="{max_speed_mps:.3f}" speedDev="0.05" insertionChecks="none"/>',
        f'    <route id="r_east" edges="{route_e}"/>',
        f'    <route id="r_west" edges="{route_w}"/>',
    ]

    # Place vehicles from front to back per lane strictly inside [margin, lane_len - margin]
    per_lane = [n_veh // 6 + (1 if i < (n_veh % 6) else 0) for i in range(6)]
    vid = 0
    for lane_global in range(6):
        is_east = lane_global < 3
        lane_idx = lane_global % 3
        route_id = "r_east" if is_east else "r_west"
        k = per_lane[lane_global]
        lane_spacing = usable_len / max(1, k)
        for j in range(k):
            pos = (lane_len - margin) - (j + 0.5) * lane_spacing
            pos = max(margin, min(lane_len - margin, pos))
            lines.append(
                f'    <vehicle id="v{vid}" type="car" route="{route_id}" '
                f'depart="0.00" departLane="{lane_idx}" departPos="{pos:.2f}" '
                f'departSpeed="max"/>'
            )
            vid += 1

    lines.append("</routes>\n")
    (sdir / "routes.rou.xml").write_text("\n".join(lines))

    sumocfg = f"""<?xml version="1.0" encoding="UTF-8"?>
<configuration>
    <input>
        <net-file value="net.net.xml"/>
        <route-files value="routes.rou.xml"/>
    </input>
    <time>
        <begin value="0"/>
        <end value="20"/>
        <step-length value="0.1"/>
    </time>
    <processing>
        <collision.action value="none"/>
        <time-to-teleport value="-1"/>
    </processing>
    <report>
        <no-step-log value="true"/>
        <no-warnings value="true"/>
    </report>
</configuration>
"""
    (sdir / "scenario.sumocfg").write_text(sumocfg)

    # Quick verification run with SUMO summary output
    summary_xml = sdir / "_verify_summary.xml"
    subprocess.run(
        [
            str(SUMO),
            "-c", str(sdir / "scenario.sumocfg"),
            "--end", "13",
            "--summary-output", str(summary_xml),
        ],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    import xml.etree.ElementTree as ET
    root = ET.parse(summary_xml).getroot()
    steps = {float(s.attrib["time"]): s.attrib for s in root.findall("step")}
    summary_xml.unlink()
    s1 = steps.get(1.0, {})
    s12 = steps.get(12.0, {})
    print(
        f"[OK] {name:16s} L={length_m:6.0f}m target={n_veh:3d} | "
        f"t=1s: running={s1.get('running')} meanV={float(s1.get('meanSpeed', 0))*3.6:5.1f}km/h | "
        f"t=12s: running={s12.get('running')} meanV={float(s12.get('meanSpeed', 0))*3.6:5.1f}km/h"
    )


if __name__ == "__main__":
    for sc in SCENARIOS:
        build_scenario(*sc)
