import argparse
import csv
from decimal import Decimal
import gzip
import json
from pathlib import Path

MASK = (1 << 32) - 1


def seconds(row, scale):
    if row.get('time_us') not in (None, ''):
        return Decimal(row['time_us']) / Decimal(1000000)
    if scale and row.get('t_tick') not in (None, ''):
        return Decimal(row['t_tick']) / Decimal(scale * 1000)
    return Decimal(row['t_ms']) / 1000


def export_case(run, out=None, flow_id=0):
    run = Path(run)
    scale = None
    if run.is_dir():
        config = run / 'config.json'
        if config.exists():
            scale = json.loads(config.read_text(encoding='utf-8')).get('tick_scale')
        if (run / 'packets.csv').exists():
            source = run / 'packets.csv'
        elif (run / 'network_events.csv.gz').exists():
            source = run / 'network_events.csv.gz'
        else:
            source = run / 'network_events.csv'
    else:
        source = run

    target = Path(out) if out is not None else (run / f'xpl/a2b_tsg_f{flow_id}.xpl' if run.is_dir() else source.parent / f'xpl/a2b_tsg_f{flow_id}.xpl')
    if target.is_dir():
        target = target / f'a2b_tsg_f{flow_id}.xpl'
    target.parent.mkdir(parents=True, exist_ok=True)

    opener = gzip.open if source.suffix == '.gz' else open

    first_t = None
    base_seq = None
    prev_ack = None
    prev_t = None
    data_count = 0
    ack_count = 0

    with opener(source, 'rt', newline='', encoding='utf-8') as f, \
         open(target, 'w', encoding='ascii', newline='\n') as out_file:

        out_file.write(f'double double\ntitle\nSSCP TSG (flow {flow_id})\nxlabel\nTime (seconds)\nylabel\nSequence offset (bytes)\n')

        for row in csv.DictReader(f):
            ev = row.get('event')
            if row.get('flow') not in (None, '') and int(row['flow']) != flow_id:
                continue
            direction = int(row.get('dir', row.get('direction', 0)))
            flags = int(row['flags'])
            if 'payload_bytes' in row:
                size = int(row.get('payload_bytes', 0) or 0)
            else:
                size = max(0, int(row.get('len', 0) or 0) - 30)

            if direction == 0 and (ev in (None, '', 'tx')) and (flags & 1) and size > 0:
                now = seconds(row, scale)
                if first_t is None:
                    first_t = now
                    base_seq = int(row['seq'])

                t = now - first_t
                start = (int(row['seq']) - base_seq) & MASK
                end = start + size
                out_file.write(f'white\ndarrow {t:.12f} {start}\nuarrow {t:.12f} {end}\nline {t:.12f} {start} {t:.12f} {end}\n')
                data_count += 1

            elif direction == 1 and (ev in (None, '', 'rx')) and (flags & 2) and first_t is not None:
                t = seconds(row, scale) - first_t
                ack = (int(row['ack']) - base_seq) & MASK

                out_file.write('green\n')
                if prev_ack is None:
                    out_file.write(f'dot {t:.12f} {ack}\n')
                else:
                    out_file.write(f'line {prev_t:.12f} {prev_ack} {t:.12f} {prev_ack}\n')
                    if ack != prev_ack:
                        out_file.write(f'line {t:.12f} {prev_ack} {t:.12f} {ack}\n')

                prev_ack, prev_t = ack, t
                ack_count += 1

        out_file.write('go\n')

    return dict(data_packets=data_count, ack_packets=ack_count, output=str(target))


def _pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, int((len(s) - 1) * p))
    return s[idx]


def analyze_trace(trace_dir, expected_flows=None):
    root = Path(trace_dir)
    pkts_path = root / 'packets.csv'
    state_path = root / 'state.csv'
    deliv_path = root / 'delivery.csv'
    summary_path = root / 'summary.json'
    result = {}

    if expected_flows is None and summary_path.exists():
        expected_flows = json.loads(summary_path.read_text(encoding='utf-8')).get('flows')

    if deliv_path.exists():
        per_flow_bytes = {}
        if expected_flows:
            for fid in range(int(expected_flows)):
                per_flow_bytes[fid] = 0
        last_progress_t = {}
        max_stall_us = 0
        t_min, t_max = None, 0
        with deliv_path.open(encoding='utf-8') as f:
            for row in csv.DictReader(f):
                t = int(row['time_us'])
                fid = int(row['flow'])
                b = int(row['delivered_bytes'])
                if t_min is None or t < t_min:
                    t_min = t
                if t > t_max:
                    t_max = t
                prev_b = per_flow_bytes.get(fid, 0)
                if b > prev_b:
                    if fid in last_progress_t:
                        max_stall_us = max(max_stall_us, t - last_progress_t[fid])
                    last_progress_t[fid] = t
                elif fid not in per_flow_bytes:
                    per_flow_bytes[fid] = 0
                per_flow_bytes[fid] = b
        for fid, lt in last_progress_t.items():
            max_stall_us = max(max_stall_us, t_max - lt)
        dur_s = max((t_max - (t_min or 0)) / 1e6, 1e-6)
        vals = [per_flow_bytes[fid] for fid in sorted(per_flow_bytes)]
        n_flows = len(vals)
        total_b = sum(vals)
        sum_sq = sum(v * v for v in vals)
        if total_b == 0:
            jain = None
        elif n_flows > 1 and sum_sq > 0:
            jain = round((total_b ** 2) / (n_flows * sum_sq), 6)
        else:
            jain = 1.0
        result['flows'] = n_flows
        result['zero_delivery_flows'] = sum(1 for v in vals if v == 0)
        result['duration_s'] = round(dur_s, 6)
        result['delivered_bytes'] = total_b
        result['goodput_mbps'] = round(total_b * 8.0 / (dur_s * 1e6), 4)
        result['jain_index'] = jain
        result['max_stall_ms'] = round(max_stall_us / 1000.0, 2)

    if state_path.exists():
        rtts = []
        with state_path.open(encoding='utf-8') as f:
            for row in csv.DictReader(f):
                r = int(row['srtt_us'])
                if r > 0:
                    rtts.append(r / 1000.0)
        result['srtt_p50_ms'] = round(_pct(rtts, 0.50), 3)
        result['srtt_p95_ms'] = round(_pct(rtts, 0.95), 3)
        result['srtt_p99_ms'] = round(_pct(rtts, 0.99), 3)

    if pkts_path.exists():
        tx_wire_bytes = 0
        tx_data_pkts = 0
        with pkts_path.open(encoding='utf-8') as f:
            for row in csv.DictReader(f):
                if row['event'] == 'tx' and int(row['dir']) == 0:
                    tx_wire_bytes += int(row['len'])
                    if int(row['flags']) & 1:
                        tx_data_pkts += 1
        result['tx_wire_bytes'] = tx_wire_bytes
        result['tx_data_packets'] = tx_data_pkts
        if result.get('delivered_bytes'):
            result['wire_amplification'] = round(tx_wire_bytes / result['delivered_bytes'], 6)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('run', type=Path)
    parser.add_argument('-o', '--out', type=Path)
    parser.add_argument('--flow', type=int, default=0)
    parser.add_argument('--flows', type=int)
    parser.add_argument('--analyze', action='store_true')
    args = parser.parse_args()
    if args.analyze:
        print(json.dumps(analyze_trace(args.run, expected_flows=args.flows), indent=2))
    else:
        print(json.dumps(export_case(args.run, args.out, flow_id=args.flow)))
