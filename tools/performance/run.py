#!/usr/bin/env python3
"""Run the offline harness and preserve comparable, versioned result artifacts."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys

FIELDS = 'schema,workload,repeat,instrumented,elapsed_ns,operations,payload_bytes,checksum,samples,overflow,p50_ns,p95_ns,p99_ns,p999_ns,max_ns,offered,admitted,kernel_completed,peer_validated,presented'.split(',')


def validate(path, repeats):
    with path.open(newline='') as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != FIELDS:
            raise ValueError('unexpected result schema')
        rows = list(reader)
    if len(rows) != 2 * repeats:
        raise ValueError('incomplete results')
    seen = set()
    for row in rows:
        if None in row or any(v is None for v in row.values()):
            raise ValueError('invalid row width')
        key = (int(row['repeat']), int(row['instrumented']))
        if key in seen or not 0 <= key[0] < repeats or key[1] not in (0, 1):
            raise ValueError('invalid repetition pair')
        seen.add(key)
        if row['schema'] != '1' or row['workload'] != 'synthetic_probe_generation':
            raise ValueError('unexpected adapter')
        if int(row['elapsed_ns']) <= 0 or int(row['operations']) <= 0:
            raise ValueError('empty measured phase')
        if int(row['payload_bytes']) != 1168 * int(row['operations']):
            raise ValueError('payload accounting mismatch')
        samples, overflow = int(row['samples']), int(row['overflow'])
        if not 0 <= overflow <= samples <= int(row['operations']) or bool(samples) != bool(key[1]):
            raise ValueError('invalid sample accounting')
        if any(bool(row[k]) != bool(samples) for k in FIELDS[10:15]):
            raise ValueError('missing or unexpected latency')
        if any(row[k] != '' for k in FIELDS[15:]):
            raise ValueError('offline adapter cannot report transport progress')
    return rows


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(args):
    binary = args.binary.resolve(strict=True)
    defaults = json.loads(subprocess.check_output([binary, '--defaults'], text=True))
    settings = {k: getattr(args, k) if getattr(args, k) is not None else defaults[k]
                for k in ('warmup', 'duration', 'repeats')}
    args.output.mkdir(parents=True, exist_ok=False)
    manifest = {
        'schema': 1, 'adapter': 'offline_synthetic_generation', 'status': 'failed',
        'binary_sha256': sha(binary), 'settings': settings, 'kernel': platform.release(),
        'architecture': platform.machine(), 'cpu_affinity': sorted(os.sched_getaffinity(0)),
        'source_revision': args.source_revision, 'build_profile': args.build_profile,
        'unsupported': ['production_transport', 'nic', 'media_codec', 'presentation'],
    }
    cpu = Path('/proc/cpuinfo')
    if cpu.exists():
        manifest['cpu_model'] = next((line.split(':', 1)[1].strip() for line in cpu.read_text().splitlines()
                                      if line.startswith('model name') and ':' in line), None)
    try:
        manifest['workload_hashes'] = subprocess.check_output([binary, '--self-test'], text=True).splitlines()
        cmd = [binary] + [v for k, n in settings.items() for v in ('--' + k, str(n))]
        with (args.output / 'results.csv').open('w') as stream:
            subprocess.run(cmd, stdout=stream, check=True)
        validate(args.output / 'results.csv', settings['repeats'])
        manifest['results_sha256'] = sha(args.output / 'results.csv')
        manifest['status'] = 'passed'
    finally:
        (args.output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('output', type=Path)
    for name in ('warmup', 'duration', 'repeats'):
        parser.add_argument('--' + name, type=int)
    parser.add_argument('--source-revision', required=True)
    parser.add_argument('--build-profile', required=True)
    run(parser.parse_args())


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
