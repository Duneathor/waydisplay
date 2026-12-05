#!/usr/bin/env python3
"""Compare independently built production transport-owner executables."""
import argparse
import csv
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess
import sys

from run import sha

FIELDS = ('schema,mode,repeat,instrumented,elapsed_ns,payload_size,offered,admitted,kernel_completed,'
          'peer_validated,failed,duplicates,late,invalid,payload_bytes,submit_calls,partial,peak,sndbuf,rcvbuf,entries,batch').split(',')


def validate(path, mode, instrumented):
    with path.open(newline='') as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != FIELDS:
            raise ValueError('unexpected transport schema')
        rows = list(reader)
    if len(rows) != 1:
        raise ValueError('expected one measured phase')
    row = rows[0]
    if None in row or any(value is None for value in row.values()) or row['mode'] != mode:
        raise ValueError('invalid transport row')
    if mode != 'udp' and row['submit_calls'] != '':
        raise ValueError('unexpected TCP submission counter')
    n = {key: int(value) for key, value in row.items() if key != 'mode' and value != ''}
    if n['schema'] != 1 or n['repeat'] != 0 or n['instrumented'] != instrumented or any(v < 0 for v in n.values()):
        raise ValueError('invalid transport identity or counter')
    if not (n['elapsed_ns'] > 0 and n['payload_size'] > 0 and n['batch'] > 0 and n['entries'] >= n['batch'] and
            0 < n['peer_validated'] <= n['kernel_completed'] == n['admitted'] == n['offered'] and
            n['offered'] % n['batch'] == 0 and n['payload_bytes'] == n['peer_validated'] * n['payload_size'] and
            n['failed'] == n['invalid'] == 0 and n['sndbuf'] > 0 and n['rcvbuf'] > 0):
        raise ValueError('invalid transport accounting')
    if mode == 'udp' and (n.get('submit_calls', 0) <= 0 or n['peak'] <= 0):
        raise ValueError('missing UDP ring activity')
    if mode != 'udp' and (n['peer_validated'] != n['kernel_completed'] or n['duplicates'] or n['late']):
        raise ValueError('invalid TCP delivery')
    return row


def snapshots(path, mode, instrumented):
    """Only measured snapshots; lifetime logs and warmup are deliberately ignored."""
    records = {}
    measured = False
    for line in path.read_text().splitlines():
        if line.startswith('wd_perf_phase '):
            measured = line.startswith('wd_perf_phase measure ')
        if not measured or not line.startswith('wd_uring_perf owner='):
            continue
        parts = line.split()[1:]
        owner = parts[0].split('=', 1)[1]
        if not owner.endswith(('_begin', '_end')):
            continue
        if owner in records:
            raise ValueError('duplicate ring snapshot')
        records[owner] = {k: int(v) for k, v in (part.split('=', 1) for part in parts[1:])}
    owners = {'udp': ('server_udp', 'client_udp'), 'tcp-server': ('server_tcp',), 'tcp-client': ('client_tcp',)}[mode]
    expected = {owner + suffix for owner in owners for suffix in ('_begin', '_end')} if instrumented else set()
    if set(records) != expected:
        raise ValueError('missing or unexpected ring snapshots')
    result = {}
    for owner in owners if instrumented else ():
        before, after = records[owner + '_begin'], records[owner + '_end']
        if before.keys() != after.keys():
            raise ValueError('snapshot schema mismatch')
        delta = {k: after[k] - before[k] for k in before if k not in ('pending', 'pending_peak') and not k.endswith('.max_ns')}
        if any(v < 0 for v in delta.values()):
            raise ValueError('nonmonotonic ring counter')
        if not delta.get('completions', 0) or not delta.get('bytes', 0):
            raise ValueError('no measured ring completions')
        result[owner] = {'begin': before, 'end': after, 'delta': delta}
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('plain', type=Path, help='instrumentation disabled binary')
    p.add_argument('instrumented', type=Path, help='instrumentation enabled binary')
    p.add_argument('output', type=Path)
    p.add_argument('--source-revision', required=True)
    p.add_argument('--build-profile', required=True)
    p.add_argument('--mode', choices=('udp', 'tcp-server', 'tcp-client'), default='udp')
    p.add_argument('--repeats', type=int)
    for name in ('warmup', 'duration', 'entries', 'batch', 'payload', 'socket-bytes'):
        p.add_argument('--' + name, type=int)
    args = p.parse_args()
    binaries = [args.plain.resolve(strict=True), args.instrumented.resolve(strict=True)]
    defaults = [json.loads(subprocess.check_output([b, '--defaults'], text=True)) for b in binaries]
    if defaults[0] != defaults[1]:
        raise ValueError('noncomparable compiled defaults')
    repeats = args.repeats if args.repeats is not None else defaults[0]['repeats']
    if repeats <= 0:
        p.error('repeats must be positive')
    settings = {name: getattr(args, name.replace('-', '_')) if getattr(args, name.replace('-', '_')) is not None else defaults[0][name]
                for name in ('warmup', 'duration', 'entries', 'batch', 'payload', 'socket-bytes')}
    args.output.mkdir(parents=True, exist_ok=False)
    manifest = {'schema': 1, 'status': 'failed', 'source_revision': args.source_revision, 'build_profile': args.build_profile,
                'kernel': platform.release(), 'architecture': platform.machine(), 'cpu_affinity': sorted(os.sched_getaffinity(0)),
                'binary_sha256': [sha(b) for b in binaries], 'mode': args.mode, 'repeats': repeats, 'settings': settings,
                'scope': 'loopback production transport owners; no compositor, protocol dispatch or media codecs'}
    cpu = Path('/proc/cpuinfo')
    if cpu.exists():
        manifest['cpu_model'] = next((line.split(':', 1)[1].strip() for line in cpu.read_text().splitlines()
                                      if line.startswith('model name') and ':' in line), None)
    rows = []
    try:
        for repeat in range(repeats):
            for instrumented in (repeat % 2, 1 - repeat % 2):
                stem = args.output / f'{repeat}-{instrumented}'
                cmd = [str(binaries[instrumented]), '--mode', args.mode, '--repeats', '1']
                cmd += [v for k, n in settings.items() if n is not None for v in ('--' + k, str(n))]
                with stem.with_suffix('.csv').open('w') as out, stem.with_suffix('.log').open('w') as err:
                    subprocess.run(cmd, stdout=out, stderr=err, check=True)
                row = validate(stem.with_suffix('.csv'), args.mode, instrumented)
                rings = snapshots(stem.with_suffix('.log'), args.mode, instrumented)
                stem.with_suffix('.json').write_text(json.dumps(rings, indent=2) + '\n')
                for field in ('entries', 'batch'):
                    if int(row[field]) != settings[field]:
                        raise ValueError('unexpected measured ' + field)
                if args.mode == 'udp' and int(row['payload_size']) != settings['payload']:
                    raise ValueError('unexpected measured payload size')
                row['repeat'] = repeat
                rows.append(row)
        for field in ('mode', 'payload_size', 'entries', 'batch', 'sndbuf', 'rcvbuf'):
            if len({r[field] for r in rows}) != 1:
                raise ValueError('noncomparable workload configuration: ' + field)
        with (args.output / 'results.csv').open('w', newline='') as out:
            writer = csv.DictWriter(out, fieldnames=FIELDS)
            writer.writeheader(); writer.writerows(rows)
        rates = {i: [8 * int(r['payload_bytes']) / int(r['elapsed_ns']) for r in rows if int(r['instrumented']) == i] for i in (0, 1)}
        base, measured = (statistics.median(rates[i]) for i in (0, 1))
        summary = {'plain_payload_gbps_median': base, 'instrumented_payload_gbps_median': measured,
                   'instrumentation_throughput_change_percent': 100 * (measured / base - 1)}
        (args.output / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
        manifest['results_sha256'] = sha(args.output / 'results.csv')
        manifest['status'] = 'passed'
    finally:
        (args.output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
