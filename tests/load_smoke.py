#!/usr/bin/env python3
"""Bounded local mixed-load smoke check, not a production capacity benchmark."""
import argparse
import concurrent.futures
import json
import platform
from pathlib import Path
import statistics
import sys
import tempfile
import time
import urllib.error
import urllib.request

parser = argparse.ArgumentParser()
parser.add_argument('binary')
parser.add_argument('--concurrency', type=int, default=64)
parser.add_argument('--requests', type=int, default=1200)
parser.add_argument('--output')
args = parser.parse_args()
sys.argv = [sys.argv[0]]
import integration
integration.BINARY = str(Path(args.binary).resolve())

with tempfile.TemporaryDirectory(prefix='xs2-load-') as root:
    server = integration.Service(root)
    base = '/api/v1/projects/load'
    latencies, statuses = [], []
    try:
        server.request('PUT', base, {'fields': integration.FIELDS}, 201)
        seed = [{'id': f'seed-{i}', 'fields': {'title': '南京市长江大桥 中文全文检索', 'price': i}} for i in range(500)]
        server.request('POST', base + '/databases/default/documents:batch', {'documents': seed}, 202)
        until = time.monotonic() + 30
        while time.monotonic() < until:
            state = server.request('GET', base + '/databases/default')
            if state['error']:
                raise AssertionError(state)
            if state['accepted'] == state['applied']:
                break
            time.sleep(0.03)
        else:
            raise AssertionError('Seed import timed out')

        def call(i):
            start = time.perf_counter()
            if i % 5:
                method, path, data = 'POST', base + '/search', {'query': '南京大桥', 'limit': 5}
            else:
                method, path, data = 'PUT', base + f'/databases/default/documents/write-{i}', {'title': '并发写入 中文检索', 'price': i}
            request = urllib.request.Request(f'http://127.0.0.1:{server.port}{path}', json.dumps(data).encode(), {'Content-Type': 'application/json'}, method=method)
            try:
                response = urllib.request.urlopen(request, timeout=30)
            except urllib.error.HTTPError as error:
                response = error
            with response:
                result = json.loads(response.read())
                if response.status not in (200, 202, 503):
                    raise AssertionError((response.status, result))
                if response.status == 200 and len(result['hits']) != 5:
                    raise AssertionError(result)
                return (time.perf_counter() - start) * 1000, response.status

        started = time.perf_counter()
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.concurrency) as pool:
            for latency, status in pool.map(call, range(args.requests)):
                latencies.append(latency)
                statuses.append(status)
        elapsed = time.perf_counter() - started
        until = time.monotonic() + 30
        while time.monotonic() < until:
            state = server.request('GET', base + '/databases/default')
            if state['error']:
                raise AssertionError(state)
            if state['accepted'] == state['applied']:
                break
            time.sleep(0.03)
        else:
            raise AssertionError('Accepted writes did not drain')
        count = server.request('POST', base + '/search', {'query': '并发写入', 'limit': 0})['total']
        accepted = statuses.count(202)
        # Xapian's count bounds must contain every accepted uniquely identified write.
        if not count['lower_bound'] <= accepted <= count['upper_bound']:
            raise AssertionError((count, accepted))
        latencies.sort()
        report = {
            'kind': 'local_mixed_load_smoke_not_production_capacity',
            'platform': platform.system(), 'architecture': platform.machine(),
            'concurrency': args.concurrency, 'requests': args.requests, 'seed_documents': len(seed),
            'mix': '80% Chinese search, 20% durable asynchronous upsert',
            'seconds': round(elapsed, 3), 'requests_per_second': round(len(statuses) / elapsed, 1),
            'latency_ms': {'p50': round(statistics.median(latencies), 2), 'p95': round(latencies[int(len(latencies) * .95)], 2), 'max': round(max(latencies), 2)},
            'statuses': {str(code): statuses.count(code) for code in sorted(set(statuses))},
            'accepted_writes_drained': True,
        }
        text = json.dumps(report, ensure_ascii=False, indent=2) + '\n'
        print(text, end='')
        if args.output:
            Path(args.output).write_text(text)
    finally:
        server.stop()
