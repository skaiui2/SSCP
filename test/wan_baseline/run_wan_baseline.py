#!/usr/bin/env python3
"""
run_wan_baseline.py — Real-WAN Golden Dataset Benchmark & CI Regression Runner

Zero external dependencies (Python 3 stdlib only).
Compiles wan_bench.c directly against repo ../../sscp.c, executes the 38-case
real-WAN + Policer + Mixed-FCT + 16-Flow suite in parallel, writes JSON/CSV/MD
reports, and optionally compares against a previous run's results.json.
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
    # 33 real-world trans-Pacific WAN traces (100 Mbps, 120-310s)
    {'id': 'R01_clean_5g',               'kind': 'single',    'trace': 'R01_clean_5g.csv',               'dur': 120, 'cap': 100, 'desc': 'Clean 5G (0.0% loss, 195ms)'},
    {'id': 'R19_phone_morning',          'kind': 'single',    'trace': 'R19_phone_morning.csv',          'dur': 120, 'cap': 100, 'desc': 'Phone Hotspot Morning (0.2% loss)'},
    {'id': 'R14_home_wifi_ripple',       'kind': 'single',    'trace': 'R14_home_wifi_ripple.csv',       'dur': 120, 'cap': 100, 'desc': 'Home WiFi 50ms Ripple + Blackout (3.7%)'},
    {'id': 'R24_subpoisson_7pct',        'kind': 'single',    'trace': 'R24_subpoisson_7pct.csv',        'dur': 120, 'cap': 100, 'desc': 'Sub-Poisson 7.5% Dropper (0.34x iid)'},
    {'id': 'R32_usb_subpoisson_7pct',    'kind': 'single',    'trace': 'R32_usb_subpoisson_7pct.csv',    'dur': 120, 'cap': 100, 'desc': 'USB 5G Extreme Sub-Poisson 8.1% (maxB=2)'},
    {'id': 'R26_peak_9pct',              'kind': 'single',    'trace': 'R26_peak_9pct.csv',              'dur': 120, 'cap': 100, 'desc': 'Evening Peak 9.4% Fast Lane'},
    {'id': 'R08_office_wifi_peak',       'kind': 'single',    'trace': 'R08_office_wifi_peak.csv',       'dur': 120, 'cap': 100, 'desc': 'Office WiFi Peak (9.6% bursty)'},
    {'id': 'R07_usb_peak',               'kind': 'single',    'trace': 'R07_usb_peak.csv',               'dur': 120, 'cap': 100, 'desc': 'Home USB 5G Peak (22:00)'},
    {'id': 'R17_2000_step_onset',        'kind': 'single',    'trace': 'R17_2000_step_onset.csv',        'dur': 130, 'cap': 100, 'desc': '20:00 Exact Step-Onset (+89ms, 0->47%)'},
    {'id': 'R21_2300_step_off',          'kind': 'single',    'trace': 'R21_2300_step_off.csv',          'dur': 170, 'cap': 100, 'desc': '23:00 Exact Step-Off (-92ms, 47->0%)'},
    {'id': 'R38_home_wifi_stepoff',      'kind': 'single',    'trace': 'R38_home_wifi_stepoff.csv',      'dur': 170, 'cap': 100, 'desc': 'Home WiFi 23:00 Step-Off (-93ms, 48->3%)'},
    {'id': 'R39_overnight_tier2_to_1',   'kind': 'single',    'trace': 'R39_overnight_tier2_to_1.csv',   'dur': 170, 'cap': 100, 'desc': 'Overnight SlowBucket Step-Down (58->33%)'},
    {'id': 'R55_inverse_step_onset',     'kind': 'single',    'trace': 'R55_inverse_step_onset.csv',     'dur': 170, 'cap': 100, 'desc': 'Post-23:00 Inverse Step-Onset (+119ms, 2->38%)'},
    {'id': 'R57_tier1_to_tier2_61pct',   'kind': 'single',    'trace': 'R57_tier1_to_tier2_61pct.csv',   'dur': 170, 'cap': 100, 'desc': '20:00 Tier-1->Tier-2 Step-Onset (+80ms, 37->61%)'},
    {'id': 'R40_predawn_lowjitter_21pct','kind': 'single',    'trace': 'R40_predawn_lowjitter_21pct.csv','dur': 120, 'cap': 100, 'desc': 'Pre-Dawn Low-Jitter Pure Loss (26.0%)'},
    {'id': 'R25_usb_1s_bloat',           'kind': 'single',    'trace': 'R25_usb_1s_bloat.csv',           'dur': 120, 'cap': 100, 'desc': 'Extreme 1.0-2.4s Cellular Bufferbloat'},
    {'id': 'R43_office_wifi_ul_burst',   'kind': 'single',    'trace': 'R43_office_wifi_ul_burst.csv',   'dur': 120, 'cap': 100, 'desc': 'Office 5G WiFi UL Burst Stalls (5.1%, 1.75s)'},
    {'id': 'R44_office_wifi_iid14pct',   'kind': 'single',    'trace': 'R44_office_wifi_iid14pct.csv',   'dur': 120, 'cap': 100, 'desc': 'Office 5G WiFi Pure i.i.d. 13.5% DL'},
    {'id': 'R46_office_wifi_peak10pct',  'kind': 'single',    'trace': 'R46_office_wifi_peak10pct.csv',  'dur': 120, 'cap': 100, 'desc': 'Office 5G WiFi Peak Low-Jitter (10.1%)'},
    {'id': 'R61_bipkt_overnight_blk9s',  'kind': 'single',    'trace': 'R61_bipkt_overnight_blk9s.csv',  'dur': 140, 'cap': 100, 'desc': 'Bi-Packet 1ms-i.i.d. 20% + 9.5s Blackout'},
    {'id': 'R63_bipkt_peak_ge24ms',      'kind': 'single',    'trace': 'R63_bipkt_peak_ge24ms.csv',      'dur': 120, 'cap': 100, 'desc': 'Bi-Packet Peak CTMC-GE (8.6%, tau=24ms)'},
    {'id': 'R64_bipkt_tier1_to_2_exc',   'kind': 'single',    'trace': 'R64_bipkt_tier1_to_2_excursion.csv', 'dur': 300, 'cap': 100, 'desc': 'Bi-Packet 1ms-i.i.d. 36% +/-84ms Excursion'},
    {'id': 'R67_bipkt_midnight_ge14ms',  'kind': 'single',    'trace': 'R67_bipkt_midnight_ge14ms.csv',      'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Midnight CTMC-GE (8.4%, tau=14ms) + 3.4s Blackout'},
    {'id': 'R69_bipkt_clean_ul_blk3s',   'kind': 'single',    'trace': 'R69_bipkt_clean_ul_blk3s.csv',       'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Clean 0% DL + Periodic 3.2s UL Freeze'},
    {'id': 'R70_bipkt_clean_dlbloat',    'kind': 'single',    'trace': 'R70_bipkt_clean_dlbloat1460ms.csv',  'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Clean 0% DL + 1.5-2.7s DL Bufferbloat Waves'},
    {'id': 'R71_bipkt_midday_step_ge20', 'kind': 'single',    'trace': 'R71_bipkt_midday_step_ge20ms.csv',   'dur': 180, 'cap': 100, 'desc': 'Bi-Packet Midday 13:12 Step (+50ms, 0->7%, CTMC-GE tau=22ms) + 2.8s UL Blackout'},
    {'id': 'R72_bipkt_direct_wifi_7pct', 'kind': 'single',    'trace': 'R72_bipkt_direct_wifi_7pct.csv',     'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Direct WiFi No-TUN Control (7.7% DL, 0% OOO, Tight RTT)'},
    {'id': 'R73_bipkt_peak_step_onset',  'kind': 'single',    'trace': 'R73_bipkt_peak_step_onset.csv',      'dur': 170, 'cap': 100, 'desc': 'Bi-Packet 20:00 Exact Step-Onset (+92ms, 2->47% DL)'},
    {'id': 'R74_bipkt_peak_step_off',    'kind': 'single',    'trace': 'R74_bipkt_peak_step_off.csv',        'dur': 170, 'cap': 100, 'desc': 'Bi-Packet 23:00 Exact Step-Off (-95ms, 48->0% DL)'},
    {'id': 'R76_bipkt_daytime_slow37',   'kind': 'single',    'trace': 'R76_bipkt_daytime_slow37_step.csv',  'dur': 170, 'cap': 100, 'desc': 'Bi-Packet Daytime 1ms-i.i.d. 39% Slow-Bucket (+83ms Step)'},
    {'id': 'R84_bipkt_peak_boxcar_63',   'kind': 'single',    'trace': 'R84_bipkt_peak_boxcar_36to63.csv',   'dur': 170, 'cap': 100, 'desc': 'Bi-Packet 20:00 1ms-i.i.d. Boxcar Step (36->63% DL)'},
    {'id': 'R85_bipkt_morning_ul_frz',   'kind': 'single',    'trace': 'R85_bipkt_morning_ul_freeze.csv',    'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Morning UL-Dominant Freeze (9.4s UL Blackout)'},
    {'id': 'R86_bipkt_peak_ge13ms_subp', 'kind': 'single',    'trace': 'R86_bipkt_peak_ge13ms_subp.csv',     'dur': 140, 'cap': 100, 'desc': 'Bi-Packet Peak Periodic Short-Burst (8.5% DL, tau=13ms, 0.42x@50ms)'},
    # 3 synthetic policer / shallow-buffer safety checks
    {'id': 'P1_policer_1F_30M',          'kind': 'policer',   'nflows': 1, 'dur': 90, 'cap': 30, 'rtt': 180, 'burst': 32, 'desc': 'Zero-Buffer Policer 1F 30M'},
    {'id': 'P2_policer_2F_30M',          'kind': 'policer',   'nflows': 2, 'dur': 90, 'cap': 30, 'rtt': 180, 'burst': 32, 'desc': 'Zero-Buffer Policer 2F 30M'},
    {'id': 'S1_shallow_8ms_2F',          'kind': 'shallow',   'nflows': 2, 'dur': 90, 'cap': 50, 'rtt': 180, 'maxq': 8,   'desc': 'Shallow 8ms Drop-Tail 2F 50M'},
    # 2 multi-flow / mixed-FCT real-trace stress checks
    {'id': 'M1_mixed_fct_R14',           'kind': 'mixed',     'trace': 'R14_home_wifi_ripple.csv', 'dur': 120, 'cap': 100, 'desc': 'Mixed 8 Long + 50x256KiB Short (R14)'},
    {'id': 'M2_16f_conv_R14',            'kind': 'multiflow', 'trace': 'R14_home_wifi_ripple.csv', 'nflows': 16, 'dur': 110, 'cap': 150, 'desc': '16-Flow Staggered Convergence (R14)'},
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
    cmd = [
        cc, '-std=gnu99', '-O3', '-DNDEBUG',
        f'-I{sscp_dir}', f'-I{sscp_dir / "lib" / "include"}', f'-I{sim_dir}',
        f'-DSSCP_TICK_SCALE={tick_scale}U',
        '-DSSCP_MTU=1280', '-DSSCP_CWND_WIN_MAX=67108864U', '-DSSCP_RECV_LIMIT=134217728U',
        '-DSSCP_SEND_WIN_INIT=SSCP_RECV_LIMIT', '-DSSCP_RECV_WIN_INIT=SSCP_RECV_LIMIT',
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


def _agg_metrics(res_map: dict, cc: str) -> dict:
    gps, wires, q95s, jains, fcts = [], [], [], [], []
    incomplete = []
    for sc in SCENARIOS:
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
    lines = [
        f'## Real-WAN Dataset Benchmark (`commit {rev}`, tuning-free Form B `prob`)',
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
            c_m = _agg_metrics(results, cc)
            b_m = _agg_metrics(base_res, cc)
            def pct_s(c, b):
                return f'{(c / b - 1.0) * 100.0:+.1f}%' if b > 1e-6 else '-'
            lines.append(f"| `{cc}` | Avg Goodput (Mbps) | {b_m['goodput']:.2f} | {c_m['goodput']:.2f} | {pct_s(c_m['goodput'], b_m['goodput'])} |")
            lines.append(f"| `{cc}` | Avg Wire Amp | {b_m['wire']:.3f}x | {c_m['wire']:.3f}x | {c_m['wire'] - b_m['wire']:+.3f}x |")
            lines.append(f"| `{cc}` | Avg Queue P95 (ms) | {b_m['q95']:.1f} | {c_m['q95']:.1f} | {c_m['q95'] - b_m['q95']:+.1f} |")
            lines.append(f"| `{cc}` | Avg Multi-Flow Jain | {b_m['jain']:.3f} | {c_m['jain']:.3f} | {c_m['jain'] - b_m['jain']:+.3f} |")
            lines.append(f"| `{cc}` | Mixed Short FCT P95 (ms) | {b_m['fct_p95']:.0f} | {c_m['fct_p95']:.0f} | {c_m['fct_p95'] - b_m['fct_p95']:+.0f} |")
            inc_b = ', '.join(b_m['incomplete']) or 'none'
            inc_c = ', '.join(c_m['incomplete']) or 'none'
            lines.append(f"| `{cc}` | Incomplete / Zero-Flow | {inc_b} | {inc_c} | - |")
        lines.append('')

    hdr = ['Scenario', 'Description'] + [f'`{cc}`' for cc in ccs]
    lines.append('| ' + ' | '.join(hdr) + ' |')
    lines.append('|' + '|'.join(['---'] * len(hdr)) + '|')

    all_regressions = []
    primary_regressions = []
    for sc in SCENARIOS:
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
