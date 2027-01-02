#!/usr/bin/env python3
"""
run_wan_baseline.py — Real-WAN Golden Dataset Benchmark & CI Regression Runner

Zero external dependencies (Python 3 stdlib only).
Compiles wan_bench.c directly against repo ../../sscp.c, executes the 53-case
normal-first real-WAN (28 normal + 20 extreme) + 5 safety/multi-flow suite in
parallel, writes JSON/CSV/MD reports, and optionally compares against a previous
run's results.json.
"""
import argparse
import concurrent.futures
import csv
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from typing import Optional

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
TRACES = HERE / 'traces'

SCENARIOS = [
    # =========================================================================
    # TIER 1 — Normal Everyday Real-WAN Primary Baseline (28 cases, FIRST!)
    # Primary optimization target: 18 RFC 6534 bi-packet + 10 classic normal
    # regimes spanning 0.0%–13.5% everyday trans-Pacific links.
    # =========================================================================
    # --- 1A. RFC 6534 Bi-Packet Verified Normal Regimes (18 cases) ---
    {'id': 'R62_bipkt_morning_clean',    'tier': 'normal', 'kind': 'single', 'trace': 'R62_bipkt_morning_clean.csv',           'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Clean Morning Fast-Lane (0.0% DL, 188/201ms)'},
    {'id': 'R92_bipkt_direct_usb_clean', 'tier': 'normal', 'kind': 'single', 'trace': 'R92_bipkt_direct_usb_clean.csv',        'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Direct USB 5G No-TUN Clean (0.03%, 3.5% OOO)'},
    {'id': 'R83_bipkt_direct_wifi_ooo',  'tier': 'normal', 'kind': 'single', 'trace': 'R83_bipkt_direct_wifi_ooo.csv',         'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Direct WiFi No-TUN Low-Loss (0.9%, 5.6% OOO)'},
    {'id': 'R96_bipkt_morning_ge2pct',   'tier': 'normal', 'kind': 'single', 'trace': 'R96_bipkt_newyear_morning_ge2pct.csv',  'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Morning Low-Loss GE Burst (2.0% DL, 181/197ms)'},
    {'id': 'R78_bipkt_afternoon_2pct',   'tier': 'normal', 'kind': 'single', 'trace': 'R78_bipkt_afternoon_fast2pct.csv',      'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Afternoon Fast-Lane (2.5% DL / 0.3% UL, 189/211ms)'},
    {'id': 'R77_bipkt_ecmp_fast6pct',    'tier': 'normal', 'kind': 'single', 'trace': 'R77_bipkt_ecmp_fast6pct.csv',           'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Afternoon ECMP Fast-Lane (2.5% DL / 0.3% UL, 169/191ms)'},
    {'id': 'R91_bipkt_midnight_5pct',    'tier': 'normal', 'kind': 'single', 'trace': 'R91_bipkt_midnight_fast5pct.csv',       'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Midnight Fast-Lane (3.6% DL / 0.5% UL, 191/211ms)'},
    {'id': 'R87_bipkt_late_fast5pct',    'tier': 'normal', 'kind': 'single', 'trace': 'R87_bipkt_late_fast5pct.csv',           'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Late-Night Fast-Lane Zero-OOO (5.5% DL, 182/204ms)'},
    {'id': 'R97_bipkt_ny_aft_fast6pct',  'tier': 'normal', 'kind': 'single', 'trace': 'R97_bipkt_newyear_aft_fast6pct.csv',    'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Jan-1 Afternoon Fast-Lane w/ OOO (5.3% DL / 0.7% UL)'},
    {'id': 'R98_bipkt_ny_aft_0ooo_6pct', 'tier': 'normal', 'kind': 'single', 'trace': 'R98_bipkt_newyear_aft_0ooo_6pct.csv',   'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Jan-1 Afternoon Zero-OOO Fast-Lane (5.3% DL / 0.4% UL)'},
    {'id': 'R95_bipkt_ny_mid_ge6pct',    'tier': 'normal', 'kind': 'single', 'trace': 'R95_bipkt_newyear_mid_ge6pct.csv',      'dur': 140, 'cap': 100, 'desc': 'Bi-Packet New-Year Midnight Loaded Fast-Lane (4.4% DL / 1.4% UL)'},
    {'id': 'R72_bipkt_direct_wifi_7pct', 'tier': 'normal', 'kind': 'single', 'trace': 'R72_bipkt_direct_wifi_7pct.csv',        'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Direct WiFi No-TUN Control (7.7% DL, 0% OOO, Tight RTT)'},
    {'id': 'R75_bipkt_midnight_7pct',    'tier': 'normal', 'kind': 'single', 'trace': 'R75_bipkt_midnight_fast7pct.csv',       'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Midnight Fast-Lane (7.9% DL / 0.6% UL, 208/227ms)'},
    {'id': 'R63_bipkt_peak_ge24ms',      'tier': 'normal', 'kind': 'single', 'trace': 'R63_bipkt_peak_ge24ms.csv',             'dur': 120, 'cap': 100, 'desc': 'Bi-Packet Peak CTMC-GE Fast-Lane (8.6%, tau=24ms)'},
    {'id': 'R86_bipkt_peak_ge13ms_subp', 'tier': 'normal', 'kind': 'single', 'trace': 'R86_bipkt_peak_ge13ms_subp.csv',        'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Peak Periodic Short-Burst (8.5% DL, tau=13ms)'},
    {'id': 'R99_bipkt_ny_prepeak_10pct', 'tier': 'normal', 'kind': 'single', 'trace': 'R99_bipkt_newyear_prepeak_ge10pct.csv', 'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Jan-1 Pre-Peak Pure-DL GE (9.3% DL, 0% UL, tau=20ms)'},
    {'id': 'R65_bipkt_peak_periodic10',  'tier': 'normal', 'kind': 'single', 'trace': 'R65_bipkt_peak_periodic10pct.csv',      'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Peak Quasi-Periodic Fast-Lane (9.6% DL, tau=15ms)'},
    {'id': 'R82_bipkt_peak_ge7ms',       'tier': 'normal', 'kind': 'single', 'trace': 'R82_bipkt_peak_ge7ms.csv',              'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Peak Short-Burst Dropper (10.2% DL, tau=7ms)'},
    # --- 1B. Classic Everyday Normal Regimes (10 cases) ---
    {'id': 'R01_clean_5g',               'tier': 'normal', 'kind': 'single', 'trace': 'R01_clean_5g.csv',                      'dur': 120, 'cap': 100, 'desc': 'Clean 5G (0.0% loss, 195ms)'},
    {'id': 'R19_phone_morning',          'tier': 'normal', 'kind': 'single', 'trace': 'R19_phone_morning.csv',                 'dur': 120, 'cap': 100, 'desc': 'Phone Hotspot Morning (0.2% loss)'},
    {'id': 'R14_home_wifi_ripple',       'tier': 'normal', 'kind': 'single', 'trace': 'R14_home_wifi_ripple.csv',              'dur': 120, 'cap': 100, 'desc': 'Home WiFi 50ms Ripple (3.7%)'},
    {'id': 'R24_subpoisson_7pct',        'tier': 'normal', 'kind': 'single', 'trace': 'R24_subpoisson_7pct.csv',               'dur': 120, 'cap': 100, 'desc': 'Sub-Poisson 7.5% Dropper (0.34x iid)'},
    {'id': 'R32_usb_subpoisson_7pct',    'tier': 'normal', 'kind': 'single', 'trace': 'R32_usb_subpoisson_7pct.csv',           'dur': 120, 'cap': 100, 'desc': 'USB 5G Extreme Sub-Poisson 8.1% (maxB=2)'},
    {'id': 'R07_usb_peak',               'tier': 'normal', 'kind': 'single', 'trace': 'R07_usb_peak.csv',                      'dur': 120, 'cap': 100, 'desc': 'Home USB 5G Peak (22:00, ~8.5%)'},
    {'id': 'R26_peak_9pct',              'tier': 'normal', 'kind': 'single', 'trace': 'R26_peak_9pct.csv',                     'dur': 120, 'cap': 100, 'desc': 'Evening Peak 9.4% Fast Lane'},
    {'id': 'R08_office_wifi_peak',       'tier': 'normal', 'kind': 'single', 'trace': 'R08_office_wifi_peak.csv',              'dur': 120, 'cap': 100, 'desc': 'Office WiFi Peak (9.6% bursty)'},
    {'id': 'R46_office_wifi_peak10pct',  'tier': 'normal', 'kind': 'single', 'trace': 'R46_office_wifi_peak10pct.csv',         'dur': 120, 'cap': 100, 'desc': 'Office 5G WiFi Peak Low-Jitter (10.1%)'},
    {'id': 'R44_office_wifi_iid14pct',   'tier': 'normal', 'kind': 'single', 'trace': 'R44_office_wifi_iid14pct.csv',          'dur': 120, 'cap': 100, 'desc': 'Office 5G WiFi Pure i.i.d. 13.5% DL'},

    # =========================================================================
    # TIER 2 — Extreme / Anomaly Real-WAN Regimes (20 cases, Stress Reference)
    # Rare/severe events: 20:00/23:00 steps, 20%-63% slow buckets, 3-10s
    # blackouts, and 1.0-2.7s deep bufferbloat waves.
    # =========================================================================
    {'id': 'R17_2000_step_onset',        'tier': 'extreme', 'kind': 'single', 'trace': 'R17_2000_step_onset.csv',              'dur': 130, 'cap': 100, 'desc': '20:00 Exact Step-Onset (+89ms, 0->47%)'},
    {'id': 'R21_2300_step_off',          'tier': 'extreme', 'kind': 'single', 'trace': 'R21_2300_step_off.csv',                'dur': 170, 'cap': 100, 'desc': '23:00 Exact Step-Off (-92ms, 47->0%)'},
    {'id': 'R38_home_wifi_stepoff',      'tier': 'extreme', 'kind': 'single', 'trace': 'R38_home_wifi_stepoff.csv',            'dur': 170, 'cap': 100, 'desc': 'Home WiFi 23:00 Step-Off (-93ms, 48->3%)'},
    {'id': 'R39_overnight_tier2_to_1',   'tier': 'extreme', 'kind': 'single', 'trace': 'R39_overnight_tier2_to_1.csv',         'dur': 170, 'cap': 100, 'desc': 'Overnight SlowBucket Step-Down (58->33%)'},
    {'id': 'R55_inverse_step_onset',     'tier': 'extreme', 'kind': 'single', 'trace': 'R55_inverse_step_onset.csv',           'dur': 170, 'cap': 100, 'desc': 'Post-23:00 Inverse Step-Onset (+119ms, 2->38%)'},
    {'id': 'R57_tier1_to_tier2_61pct',   'tier': 'extreme', 'kind': 'single', 'trace': 'R57_tier1_to_tier2_61pct.csv',         'dur': 170, 'cap': 100, 'desc': '20:00 Tier-1->Tier-2 Step-Onset (+80ms, 37->61%)'},
    {'id': 'R40_predawn_lowjitter_21pct','tier': 'extreme', 'kind': 'single', 'trace': 'R40_predawn_lowjitter_21pct.csv',      'dur': 120, 'cap': 100, 'desc': 'Pre-Dawn Low-Jitter Pure Loss (26.0%)'},
    {'id': 'R25_usb_1s_bloat',           'tier': 'extreme', 'kind': 'single', 'trace': 'R25_usb_1s_bloat.csv',                 'dur': 120, 'cap': 100, 'desc': 'Extreme 1.0-2.4s Cellular Bufferbloat'},
    {'id': 'R43_office_wifi_ul_burst',   'tier': 'extreme', 'kind': 'single', 'trace': 'R43_office_wifi_ul_burst.csv',         'dur': 120, 'cap': 100, 'desc': 'Office 5G WiFi UL Burst Stalls (5.1%, 1.75s)'},
    {'id': 'R61_bipkt_overnight_blk9s',  'tier': 'extreme', 'kind': 'single', 'trace': 'R61_bipkt_overnight_blk9s.csv',        'dur': 140, 'cap': 100, 'desc': 'Bi-Packet 1ms-i.i.d. 20% + 9.5s Blackout'},
    {'id': 'R64_bipkt_tier1_to_2_exc',   'tier': 'extreme', 'kind': 'single', 'trace': 'R64_bipkt_tier1_to_2_excursion.csv',   'dur': 300, 'cap': 100, 'desc': 'Bi-Packet 1ms-i.i.d. 36% +/-84ms Excursion'},
    {'id': 'R67_bipkt_midnight_ge14ms',  'tier': 'extreme', 'kind': 'single', 'trace': 'R67_bipkt_midnight_ge14ms.csv',        'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Midnight CTMC-GE (8.4%, tau=14ms) + 3.4s Blackout'},
    {'id': 'R69_bipkt_clean_ul_blk3s',   'tier': 'extreme', 'kind': 'single', 'trace': 'R69_bipkt_clean_ul_blk3s.csv',         'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Clean 0% DL + Periodic 3.2s UL Freeze'},
    {'id': 'R70_bipkt_clean_dlbloat',    'tier': 'extreme', 'kind': 'single', 'trace': 'R70_bipkt_clean_dlbloat1460ms.csv',    'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Clean 0% DL + 1.5-2.7s DL Bufferbloat Waves'},
    {'id': 'R71_bipkt_midday_step_ge20', 'tier': 'extreme', 'kind': 'single', 'trace': 'R71_bipkt_midday_step_ge20ms.csv',     'dur': 180, 'cap': 100, 'desc': 'Bi-Packet Midday 13:12 Step (+50ms, 0->7%, tau=22ms) + 2.8s UL Blackout'},
    {'id': 'R73_bipkt_peak_step_onset',  'tier': 'extreme', 'kind': 'single', 'trace': 'R73_bipkt_peak_step_onset.csv',        'dur': 170, 'cap': 100, 'desc': 'Bi-Packet 20:00 Exact Step-Onset (+92ms, 2->47% DL)'},
    {'id': 'R74_bipkt_peak_step_off',    'tier': 'extreme', 'kind': 'single', 'trace': 'R74_bipkt_peak_step_off.csv',          'dur': 170, 'cap': 100, 'desc': 'Bi-Packet 23:00 Exact Step-Off (-95ms, 48->0% DL)'},
    {'id': 'R76_bipkt_daytime_slow37',   'tier': 'extreme', 'kind': 'single', 'trace': 'R76_bipkt_daytime_slow37_step.csv',    'dur': 170, 'cap': 100, 'desc': 'Bi-Packet Daytime 1ms-i.i.d. 39% Slow-Bucket (+83ms Step)'},
    {'id': 'R84_bipkt_peak_boxcar_63',   'tier': 'extreme', 'kind': 'single', 'trace': 'R84_bipkt_peak_boxcar_36to63.csv',     'dur': 170, 'cap': 100, 'desc': 'Bi-Packet 20:00 1ms-i.i.d. Boxcar Step (36->63% DL)'},
    {'id': 'R85_bipkt_morning_ul_frz',   'tier': 'extreme', 'kind': 'single', 'trace': 'R85_bipkt_morning_ul_freeze.csv',      'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Morning UL-Dominant Freeze (9.4s UL Blackout)'},

    # =========================================================================
    # TIER 3 — Synthetic Policer, Shallow-Buffer & Multi-Flow Safety (5 cases)
    # =========================================================================
    {'id': 'P1_policer_1F_30M',          'tier': 'safety', 'kind': 'policer',   'nflows': 1, 'dur': 90, 'cap': 30, 'rtt': 180, 'burst': 32, 'desc': 'Zero-Buffer Policer 1F 30M'},
    {'id': 'P2_policer_2F_30M',          'tier': 'safety', 'kind': 'policer',   'nflows': 2, 'dur': 90, 'cap': 30, 'rtt': 180, 'burst': 32, 'desc': 'Zero-Buffer Policer 2F 30M'},
    {'id': 'S1_shallow_8ms_2F',          'tier': 'safety', 'kind': 'shallow',   'nflows': 2, 'dur': 90, 'cap': 50, 'rtt': 180, 'maxq': 8,   'desc': 'Shallow 8ms Drop-Tail 2F 50M'},
    {'id': 'M1_mixed_fct_R14',           'tier': 'safety', 'kind': 'mixed',     'trace': 'R14_home_wifi_ripple.csv', 'dur': 120, 'cap': 100, 'desc': 'Mixed 8 Long + 50x256KiB Short (R14)'},
    {'id': 'M2_16f_conv_R14',            'tier': 'safety', 'kind': 'multiflow', 'trace': 'R14_home_wifi_ripple.csv', 'nflows': 16, 'dur': 110, 'cap': 150, 'desc': '16-Flow Staggered Convergence (R14)'},
]


def find_cc():
    for cand in [os.environ.get('CC'), 'gcc', 'clang', 'cc',
                 r'C:\Program Files\JetBrains\CLion 2024.1.5\bin\mingw\bin\gcc.exe']:
        if not cand:
            continue
        found = shutil.which(cand) or (cand if os.path.exists(cand) else None)
        if found:
            return found
    raise RuntimeError('No C compiler (gcc/clang) found in PATH')


def build_bench(out_dir: Path, tick_scale: int, sscp_dir: Path = REPO) -> Path:
    cc = find_cc()
    ext = '.exe' if platform.system() == 'Windows' else ''
    exe = out_dir / f'wan_bench{ext}'
    sim_dir = REPO / 'test' / 'sim'
    sscp_hdr = (sscp_dir / 'sscp.h').read_text(encoding='utf-8', errors='ignore')
    cmd = [
        cc, '-std=gnu99', '-O3', '-DNDEBUG',
        f'-I{sscp_dir}', f'-I{sscp_dir / "lib" / "include"}', f'-I{sim_dir}',
        f'-DSSCP_TICK_SCALE={tick_scale}U',
        '-DSSCP_MTU=1280', '-DSSCP_CWND_WIN_MAX=67108864U', '-DSSCP_RECV_LIMIT=134217728U',
        '-DSSCP_SEND_WIN_INIT=SSCP_RECV_LIMIT', '-DSSCP_RECV_WIN_INIT=SSCP_RECV_LIMIT',
    ]
    if 'SSCP_MTU' not in sscp_hdr:
        cmd += [
            '-DSSCP_LEGACY_CORE=1', '-DMTU=1280', '-DCWND_WIN_MAX=67108864U',
            '-DSEND_WIN_INIT=134217728U', '-DRECV_WIN_INIT=134217728U',
        ]
    if platform.system() == 'Windows':
        cmd.append(f'-I{REPO / "test" / "virtual" / "compat"}')
    cmd += [
        str(HERE / 'wan_bench.c'),
        str(sim_dir / 'trace.c'),
        str(sim_dir / 'netlink.c'),
        str(sim_dir / 'vnet.c'),
        str(sscp_dir / 'lib' / 'src' / 'hashmap.c'),
        str(sscp_dir / 'lib' / 'src' / 'link_list.c'),
        str(sscp_dir / 'lib' / 'src' / 'queue.c'),
        str(sscp_dir / 'lib' / 'src' / 'rbtree.c'),
        '-lm',
    ]
    if platform.system() == 'Windows':
        cmd.append('-lws2_32')
    cmd += ['-o', str(exe)]

    env = os.environ.copy()
    if platform.system() == 'Windows':
        cc_dir = str(Path(cc).parent)
        env['PATH'] = cc_dir + os.pathsep + env.get('PATH', '')

    subprocess.run(cmd, env=env, check=True)
    return exe


def build_args(exe: Path, sc: dict, cc_mode: str):
    k = sc['kind']
    if k == 'single':
        return [str(exe), 'single', str(TRACES / sc['trace']), str(sc['dur']), str(sc['cap']), cc_mode]
    if k == 'policer':
        return [str(exe), 'policer', str(sc['nflows']), str(sc['dur']), str(sc['cap']), str(sc['rtt']), str(sc['burst']), cc_mode]
    if k == 'shallow':
        return [str(exe), 'shallow', str(sc['nflows']), str(sc['dur']), str(sc['cap']), str(sc['rtt']), str(sc['maxq']), cc_mode]
    if k == 'mixed':
        return [str(exe), 'mixed', str(TRACES / sc['trace']), str(sc['dur']), str(sc['cap']), cc_mode]
    if k == 'multiflow':
        return [str(exe), 'multiflow', str(TRACES / sc['trace']), str(sc['nflows']), str(sc['dur']), str(sc['cap']), cc_mode]
    raise ValueError(k)


def parse_kv(line: str) -> dict:
    out = {}
    for k, v in re.findall(r'(\w+)=([0-9.\-/]+)', line):
        if '/' in v:
            out[k] = v
        else:
            out[k] = float(v) if '.' in v else int(v)
    return out


def run_job(task):
    sc, cc_mode, cmd = task
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, universal_newlines=True, check=True)
    for line in r.stdout.splitlines():
        if line.startswith('RESULT ') or line.startswith('MIXED '):
            return sc['id'], cc_mode, parse_kv(line)
    raise RuntimeError(f"No RESULT/MIXED line for {sc['id']}/{cc_mode}: {r.stdout} {r.stderr}")


def git_rev(repo_dir: Path = REPO) -> str:
    try:
        return subprocess.check_output(['git', '-C', str(repo_dir), 'rev-parse', '--short', 'HEAD'], universal_newlines=True).strip()
    except Exception:
        return 'unknown'


def _agg_metrics(res_map: dict, cc: str, tier: Optional[str] = None) -> dict:
    gps, wires, q95s, jains, fcts = [], [], [], [], []
    incomplete = []
    for sc in SCENARIOS:
        if tier is not None and sc.get('tier') != tier:
            continue
        d = res_map.get(sc['id'], {}).get(cc)
        if not d:
            continue
        k_m = 'long_mbps' if sc['kind'] == 'mixed' else 'goodput_mbps'
        gp = float(d.get(k_m, 0.0))
        gps.append(gp)
        min_key = 'min_long_mbps' if sc['kind'] == 'mixed' else 'min_flow_mbps'
        min_gp = float(d.get(min_key, gp))
        if min_gp < 0.01:
            incomplete.append(f"{sc['id']}(min={min_gp:.2f}M)")
        if 'wire_amp' in d:
            wires.append(float(d['wire_amp']))
        if 'q95_ms' in d:
            q95s.append(float(d['q95_ms']))
        j_key = 'long_jain' if sc['kind'] == 'mixed' else 'jain'
        if j_key in d and (sc['kind'] == 'mixed' or sc.get('nflows', 1) > 1):
            jains.append(float(d[j_key]))
        if 'fct_p95_ms' in d:
            fcts.append(float(d['fct_p95_ms']))
        if 'short_comp' in d and isinstance(d['short_comp'], str) and '/' in d['short_comp']:
            done_s, tot_s = d['short_comp'].split('/', 1)
            if int(done_s) < int(tot_s):
                incomplete.append(f"{sc['id']}({d['short_comp']})")
    avg = lambda xs: sum(xs) / len(xs) if xs else 0.0
    return {
        'goodput': avg(gps),
        'wire': avg(wires),
        'q95': avg(q95s),
        'jain': avg(jains),
        'fct_p95': avg(fcts),
        'incomplete': incomplete,
    }


def render_markdown(results: dict, ccs: list, baseline: Optional[dict], base_label: str, rev: str, failed_tasks=None):
    failed_tasks = failed_tasks or []
    n_norm = sum(1 for sc in SCENARIOS if sc.get('tier') == 'normal')
    n_ext = sum(1 for sc in SCENARIOS if sc.get('tier') == 'extreme')
    n_safe = sum(1 for sc in SCENARIOS if sc.get('tier') == 'safety')
    lines = [
        f'## Real-WAN Dataset Benchmark (`commit {rev}`, {len(SCENARIOS)} cases: {n_norm} normal primary + {n_ext} extreme + {n_safe} safety)',
        '',
    ]
    if failed_tasks:
        lines += [
            f'> [!CAUTION]\n> {len(failed_tasks)} scenario run(s) failed; partial results are preserved below.',
            '',
            '| Scenario | CC | Error |',
            '|:---|:---|:---|',
        ]
        for ft in failed_tasks:
            err = str(ft['error']).replace('\n', ' ').replace('|', '/')
            lines.append(f"| **{ft['scenario']}** | `{ft['cc']}` | `{err}` |")
        lines.append('')

    # Always show Tier Summary (Normal Primary first!)
    lines += [
        '### Tier Summary (Normal Primary First)',
        '',
        '| CC | Tier | Avg Goodput (Mbps) | Avg Wire Amp | Avg Queue P95 (ms) |',
        '|:---|:---|---:|---:|---:|',
    ]
    for cc in ccs:
        for tkey, tlabel in [
            ('normal', f'**Normal Primary ({n_norm})**'),
            ('extreme', f'Extreme / Anomaly ({n_ext})'),
            (None, f'Overall ({len(SCENARIOS)})'),
        ]:
            m = _agg_metrics(results, cc, tier=tkey)
            lines.append(f"| `{cc}` | {tlabel} | {m['goodput']:.2f} | {m['wire']:.3f}x | {m['q95']:.1f} |")
    lines.append('')

    if baseline:
        lines.append(
            f'Baseline comparison against **{base_label}** '
            f'(same dataset, same harness, observation only).\n'
        )
        base_res = baseline.get('results', {})
        lines += [
            '### Version Summary',
            '',
            f'| CC | Metric | {base_label} | `{rev}` | Δ |',
            '|:---|:---|---:|---:|---:|',
        ]
        for cc in ccs:
            c_n = _agg_metrics(results, cc, tier='normal')
            b_n = _agg_metrics(base_res, cc, tier='normal')
            c_e = _agg_metrics(results, cc, tier='extreme')
            b_e = _agg_metrics(base_res, cc, tier='extreme')
            c_m = _agg_metrics(results, cc)
            b_m = _agg_metrics(base_res, cc)
            def pct_s(c, b):
                return f'{(c / b - 1.0) * 100.0:+.1f}%' if b > 1e-6 else '-'
            lines.append(f"| `{cc}` | **Normal Primary ({n_norm}) Avg Goodput (Mbps)** | {b_n['goodput']:.2f} | {c_n['goodput']:.2f} | {pct_s(c_n['goodput'], b_n['goodput'])} |")
            lines.append(f"| `{cc}` | Extreme ({n_ext}) Avg Goodput (Mbps) | {b_e['goodput']:.2f} | {c_e['goodput']:.2f} | {pct_s(c_e['goodput'], b_e['goodput'])} |")
            lines.append(f"| `{cc}` | Overall Avg Goodput (Mbps) | {b_m['goodput']:.2f} | {c_m['goodput']:.2f} | {pct_s(c_m['goodput'], b_m['goodput'])} |")
            lines.append(f"| `{cc}` | Avg Wire Amp | {b_m['wire']:.3f}x | {c_m['wire']:.3f}x | {c_m['wire'] - b_m['wire']:+.3f}x |")
            lines.append(f"| `{cc}` | Avg Queue P95 (ms) | {b_m['q95']:.1f} | {c_m['q95']:.1f} | {c_m['q95'] - b_m['q95']:+.1f} |")
            lines.append(f"| `{cc}` | Avg Multi-Flow Jain | {b_m['jain']:.3f} | {c_m['jain']:.3f} | {c_m['jain'] - b_m['jain']:+.3f} |")
            lines.append(f"| `{cc}` | Mixed Short FCT P95 (ms) | {b_m['fct_p95']:.0f} | {c_m['fct_p95']:.0f} | {c_m['fct_p95'] - b_m['fct_p95']:+.0f} |")
            inc_b = ', '.join(b_m['incomplete']) or 'none'
            inc_c = ', '.join(c_m['incomplete']) or 'none'
            lines.append(f"| `{cc}` | Incomplete / Zero-Flow | {inc_b} | {inc_c} | - |")
        lines.append('')

    all_regressions = []
    primary_regressions = []
    tier_sections = [
        ('normal', f'### 1. Normal Everyday Real-WAN Primary Baseline ({n_norm} cases)'),
        ('extreme', f'### 2. Extreme / Anomaly Real-WAN Reference ({n_ext} cases)'),
        ('safety', f'### 3. Synthetic Policer, Shallow-Buffer & Multi-Flow Safety ({n_safe} cases)'),
    ]
    for tkey, heading in tier_sections:
        lines.append(heading)
        lines.append('')
        hdr = ['Scenario', 'Description'] + [f'`{cc}`' for cc in ccs]
        lines.append('| ' + ' | '.join(hdr) + ' |')
        lines.append('|' + '|'.join(['---'] * len(hdr)) + '|')
        for sc in SCENARIOS:
            if sc.get('tier') != tkey:
                continue
            sid = sc['id']
            row = [f'**{sid}**', sc['desc']]
            k_m = 'long_mbps' if sc['kind'] == 'mixed' else 'goodput_mbps'
            for cc in ccs:
                d = results.get(sid, {}).get(cc)
                if not d:
                    row.append('`FAIL`')
                    continue
                delta = ''
                if baseline:
                    prev = baseline.get('results', {}).get(sid, {}).get(cc)
                    if prev and k_m in prev:
                        c_val, p_val = d[k_m], prev[k_m]
                        if p_val >= 1.0:
                            pct = (c_val / p_val - 1.0) * 100.0
                            delta = f' ({pct:+.1f}%)'
                            if pct < -15.0:
                                msg = f'{sid} ({cc}): {p_val:.1f}M -> {c_val:.1f}M ({pct:+.1f}%)'
                                all_regressions.append(msg)
                                if cc == ccs[0]:
                                    primary_regressions.append(msg)
                        else:
                            delta = f' ({p_val:.1f}->{c_val:.1f}M)'
                    else:
                        delta = ' (new)'

                if sc['kind'] == 'mixed':
                    row.append(f"`{d['long_mbps']:.1f}M`{delta} J={d['long_jain']:.3f} p95=`{d['fct_p95_ms']:.0f}ms` ({d['short_comp']})")
                elif sc['kind'] in ('policer', 'shallow', 'multiflow') and sc.get('nflows', 1) > 1:
                    row.append(f"`{d['goodput_mbps']:.1f}M`{delta} w={d['wire_amp']:.2f}x J={d['jain']:.3f} q95={d['q95_ms']:.0f}ms")
                else:
                    row.append(f"`{d['goodput_mbps']:.1f}M`{delta} q95={d['q95_ms']:.0f}ms w={d['wire_amp']:.2f}x")
            lines.append('| ' + ' | '.join(row) + ' |')
        lines.append('')

    if all_regressions:
        lines.append('\n> [!WARNING]\n> Notable throughput drops (>15%) vs baseline:\n' +
                     '\n'.join(f'> - {r}' for r in all_regressions))
    return '\n'.join(lines) + '\n', primary_regressions


def main():
    ap = argparse.ArgumentParser(description='Run SSCP real-WAN dataset baseline suite')
    ap.add_argument('--cc', default='prob,cubic,aimd', help='Comma-separated CC modes (prob,cubic,aimd)')
    ap.add_argument('--jobs', type=int, default=min(8, os.cpu_count() or 4), help='Parallel workers')
    ap.add_argument('--sscp-dir', default=str(REPO), help='SSCP core source directory (for cross-version comparison)')
    ap.add_argument('--out', default=str(HERE / 'out'), help='Output directory')
    ap.add_argument('--baseline', default='', help='Previous results.json path for regression diff')
    ap.add_argument('--baseline-label', default='previous baseline', help='Baseline label')
    ap.add_argument('--tick-scale', type=int, default=1000, help='Ticks per millisecond (1=1ms, 10=100us, 100=10us, 1000=1us)')
    ap.add_argument('--strict-gate', action='store_true', help='Exit non-zero if primary CC regresses >15%% vs baseline')
    args = ap.parse_args()

    sscp_dir = Path(args.sscp_dir).resolve()
    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    ccs = [c.strip() for c in args.cc.split(',') if c.strip()]

    t0 = time.time()
    exe = build_bench(out_dir, args.tick_scale, sscp_dir=sscp_dir)
    print(f'[wan-baseline] Built {exe.name} from {sscp_dir} in {time.time() - t0:.1f}s', flush=True)

    tasks = [(sc, cc, build_args(exe, sc, cc)) for sc in SCENARIOS for cc in ccs]
    t1 = time.time()
    results = {}
    failed_tasks = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        fut_map = {ex.submit(run_job, t): t for t in tasks}
        for fut in concurrent.futures.as_completed(fut_map):
            sc, cc, _ = fut_map[fut]
            try:
                sid, cc_mode, kv = fut.result()
                results.setdefault(sid, {})[cc_mode] = kv
            except Exception as exc:
                failed_tasks.append({'scenario': sc['id'], 'cc': cc, 'error': str(exc)})
                print(f'[wan-baseline] ERROR {sc["id"]}/{cc}: {exc}', file=sys.stderr, flush=True)
    elapsed = time.time() - t1
    print(f'[wan-baseline] Completed {len(tasks) - len(failed_tasks)}/{len(tasks)} runs in {elapsed:.1f}s ({len(failed_tasks)} failed)', flush=True)

    rev = git_rev(sscp_dir)
    payload = {
        'commit': rev,
        'ccs': ccs,
        'results': results,
        'failed': failed_tasks,
    }
    (out_dir / 'results.json').write_text(json.dumps(payload, indent=2), encoding='utf-8')

    with open(out_dir / 'results.csv', 'w', newline='', encoding='utf-8') as fp:
        wr = csv.writer(fp)
        wr.writerow(['scenario', 'cc', 'status', 'goodput_mbps', 'q95_ms', 'wire_amp', 'jain', 'fct_p50_ms', 'fct_p95_ms', 'short_comp'])
        for sc in SCENARIOS:
            sid = sc['id']
            for cc in ccs:
                d = results.get(sid, {}).get(cc)
                if not d:
                    wr.writerow([sid, cc, 'FAIL', '', '', '', '', '', '', ''])
                    continue
                wr.writerow([
                    sid, cc, 'PASS',
                    d.get('long_mbps', d.get('goodput_mbps', '')),
                    d.get('q95_ms', ''),
                    d.get('wire_amp', ''),
                    d.get('long_jain', d.get('jain', '')),
                    d.get('fct_p50_ms', ''),
                    d.get('fct_p95_ms', ''),
                    d.get('short_comp', ''),
                ])

    baseline = None
    if args.baseline and Path(args.baseline).exists():
        baseline = json.loads(Path(args.baseline).read_text(encoding='utf-8'))

    md, regs = render_markdown(results, ccs, baseline, args.baseline_label, rev, failed_tasks=failed_tasks)
    (out_dir / 'report.md').write_text(md, encoding='utf-8')
    print('\n' + md)

    if failed_tasks:
        print(f'[wan-baseline] FAIL: {len(failed_tasks)} task(s) failed', file=sys.stderr)
        return 1
    if args.strict_gate and regs:
        print(f'[wan-baseline] FAIL: {len(regs)} regression(s) exceeded -15% threshold', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
