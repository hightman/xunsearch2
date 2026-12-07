#!/usr/bin/env python3
"""Reproducible local capacity sweep and mixed-load consistency validation.

Uses temporary data only. Results describe this workload and host, not a service
capacity promise. Client generation, sampling and server share the same host.
"""
import argparse
import concurrent.futures
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import signal
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('binary')
parser.add_argument('--projects', type=int, default=4)
parser.add_argument('--documents', type=int, default=25000, help='seed documents per project')
parser.add_argument('--seconds', type=float, default=30, help='duration per concurrency level')
parser.add_argument('--concurrency', type=int, nargs='+', default=[16, 64, 128])
parser.add_argument('--output', required=True)
args = parser.parse_args()
if not (1 <= args.projects <= 32 and 100 <= args.documents <= 1000000 and args.seconds > 0 and
        all(1 <= n <= 512 for n in args.concurrency)):
    parser.error('Invalid workload bounds')
sys.argv = [sys.argv[0]]
import integration
integration.BINARY = str(Path(args.binary).resolve())

FIELDS = [{'name': 'id', 'type': 'id'}, {'name': 'title', 'type': 'title'},
          {'name': 'body', 'type': 'body'}, {'name': 'tag', 'tokenizer': 'full', 'index': False,
                                           'index_field': True}, {'name': 'price', 'type': 'numeric'}]

def percentile(values, p):
    return round(sorted(values)[max(0, math.ceil(len(values) * p) - 1)], 3) if values else None

def digest(items):
    return hashlib.sha256(json.dumps(sorted(items.items()), ensure_ascii=False,
                                     separators=(',', ':'), sort_keys=True).encode()).hexdigest()

with tempfile.TemporaryDirectory(prefix='xs2-stability-') as root:
    server = integration.Service(root, '--workers', '2', '--query-threads', '4',
                                 '--import-idle-ms', '200', '--import-max-wait-ms', '1000',
                                 '--archive-documents', '5000', '--archive-bytes', '0',
                                 log_flush=60)
    projects = ['load' + str(i) for i in range(args.projects)]
    expected = {p: {} for p in projects}
    known_tags = {p: set() for p in projects}
    samples, phases, maintenance = [], [], []
    stop_sampling = threading.Event(); sampling_errors = []
    def base(project): return '/api/v1/projects/' + project
    def wait(project, timeout=120):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            state = server.request('GET', base(project) + '/status')
            if state['error']: raise AssertionError((project, state))
            if state['accepted'] == state['applied'] and state['mode'] == 'normal': return state
            time.sleep(.1)
        raise AssertionError(('Import did not drain', project, state))
    def observe():
        while not stop_sampling.is_set():
            try:
                service = server.request('GET', '/status')
                pending = {p: server.request('GET', base(p) + '/status')['pending'] for p in projects}
                samples.append({'at_seconds': round(time.monotonic() - started, 3),
                                'service': service, 'pending': pending})
            except Exception as error: sampling_errors.append(str(error))
            stop_sampling.wait(1)
    def document(i, tag):
        return {'id': 'seed-' + str(i), 'title': '南京市长江大桥 中文全文检索 商品 ' + str(i),
                'body': ('并发写入与全文检索保持独立，排序过滤与检索。' * 8), 'tag': tag, 'price': i}
    try:
        started = time.monotonic()
        for p in projects + ['maintenance']:
            server.request('PUT', base(p), {'fields': FIELDS}, 201)
        for p in projects:
            for first in range(0, args.documents, 250):
                batch = [document(i, 'b' + str(i // 5000)) for i in range(first, min(first + 250, args.documents))]
                server.request('POST', base(p) + '/documents', batch, 202)
                expected[p].update({d['id']: d for d in batch})
                known_tags[p].update(d['tag'] for d in batch)
        for p in projects: wait(p)
        seed_seconds = time.monotonic() - started
        print(f'Seed imported: {args.projects * args.documents} documents in {seed_seconds:.2f}s', file=sys.stderr, flush=True)
        initial = {p: server.request('GET', base(p) + '/diagnostics') for p in projects}
        sampler = threading.Thread(target=observe, daemon=True); sampler.start()

        def rebuild_and_reset():
            route = base('maintenance')
            for cycle in range(3):
                server.request('POST', route + '/documents', {'id': 'old', 'title': 'old'}, 202)
                wait('maintenance')
                server.request('POST', route + '/rebuild', {'action': 'begin'}, 202)
                docs = [{'id': str(i), 'title': 'fresh-' + str(cycle)} for i in range(300)]
                server.request('POST', route + '/documents', docs, 202)
                old = server.request('POST', route + '/search', {'query': 'old', 'limit': 1})
                if not old['hits']: raise AssertionError('Rebuild hid old view')
                server.request('POST', route + '/rebuild', {'action': 'finish'}, 202)
                wait('maintenance')
                d = server.request('GET', route + '/diagnostics')
                if d['index'].get('documents') != 300: raise AssertionError(d)
                server.request('POST', route + '/rebuild', {'action': 'reset'})
                if server.request('GET', route + '/diagnostics')['index']['documents'] != 0:
                    raise AssertionError('Reset retained documents')
                maintenance.append({'cycle': cycle, 'rebuild_documents': 300, 'reset_documents': 0})

        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as background:
            rebuilding = background.submit(rebuild_and_reset)
            for phase, concurrency in enumerate(args.concurrency):
                print(f'Concurrency {concurrency}: starting {args.seconds:g}s phase', file=sys.stderr, flush=True)
                phase_start = time.monotonic(); deadline = phase_start + args.seconds
                # Apply successful mutations by the returned admission sequence when
                # deriving final state, including repeated IDs and archive updates.
                # No ambiguous transport failures are retried.
                def lane(client):
                    events = []; counter = 0
                    while time.monotonic() < deadline:
                        i = counter * concurrency + client; counter += 1
                        p = projects[i % len(projects)]
                        choice = (i // len(projects)) % 20
                        if choice < 16:
                            method, path = 'POST', base(p) + '/search'
                            body = {'query': '南京大桥', 'limit': 5, 'offset': 1,
                                    'sort': [{'field': 'price', 'order': 'desc'}]}
                            change = None
                        elif choice < 19:
                            id = 'seed-' + str((i // len(projects)) % args.documents) if choice == 16 else f'write-{phase}-{i}'
                            body = {'id': id, 'title': '南京大桥 mixedload phase-' + str(phase),
                                    'body': '并发更新', 'tag': f'w{phase}-{i // 10000}', 'price': i}
                            method, path = 'PUT', base(p) + '/documents/' + id
                            change = (id, body)
                        else:
                            # Delete seed IDs that may also have concurrent updates; sequence wins.
                            index = (phase * 173 + i // 20) % args.documents
                            id = 'seed-' + str(index)
                            method, path, body = 'DELETE', base(p) + '/documents/' + id, None
                            change = (id, None)
                        payload = None if body is None else json.dumps(body, ensure_ascii=False).encode()
                        request = urllib.request.Request(f'http://127.0.0.1:{server.port}{path}', payload,
                                                         {'Content-Type': 'application/json'}, method=method)
                        begin = time.perf_counter()
                        try: response = urllib.request.urlopen(request, timeout=30)
                        except urllib.error.HTTPError as error: response = error
                        with response:
                            data = json.loads(response.read()); status = response.status
                        latency = (time.perf_counter() - begin) * 1000
                        if status not in (200, 202, 503): raise AssertionError((status, data))
                        if status == 200 and len(data['hits']) != min(5, max(0, args.documents - 1)):
                            raise AssertionError(('Search result changed under load', data))
                        events.append((latency, status, method, p, change, data.get('sequence', 0)))
                    return events
                with concurrent.futures.ThreadPoolExecutor(max_workers=concurrency) as pool:
                    # A graceful retirement during each mixed phase must preserve
                    # admission and already acknowledged writes across replacement.
                    futures = [pool.submit(lane, c) for c in range(concurrency)]
                    time.sleep(min(1, args.seconds / 3))
                    registry = json.loads((Path(root) / 'processes.json').read_text())
                    os.kill(registry['workers'][0], signal.SIGUSR1)
                    events = [event for future in futures for event in future.result()]
                seconds = time.monotonic() - phase_start
                for _, status, method, p, change, _ in sorted(events, key=lambda event: event[5]):
                    if status == 202:
                        id, value = change
                        if value is None: expected[p].pop(id, None)
                        else:
                            expected[p][id] = value
                            known_tags[p].add(value['tag'])
                for p in projects: wait(p)
                phases.append({'concurrency': concurrency, 'seconds': round(seconds, 3),
                               'requests': len(events), 'requests_per_second': round(len(events) / seconds, 2),
                               'latency_ms': {str(code): {key: percentile([e[0] for e in events if e[1] == code], q)
                                                       for key, q in [('p50', .5), ('p95', .95), ('p99', .99), ('max', 1)]}
                                              for code in sorted({e[1] for e in events})},
                               'statuses': {str(code): sum(e[1] == code for e in events) for code in sorted({e[1] for e in events})},
                               'accepted_writes_drained': True})
            rebuilding.result()

        # Coordinator loss after durable queue acceptance, with the importer held
        # before native writes. All accepted operations must survive replacement.
        import fcntl
        p = projects[0]
        with (Path(root) / 'projects' / p / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            body = {'id': 'after-coordinator-crash', 'title': '南京大桥 recovered', 'tag': 'writes'}
            server.request('POST', base(p) + '/documents', body, 202); expected[p][body['id']] = body
            known_tags[p].add(body['tag'])
            old = json.loads((Path(root) / 'processes.json').read_text())['coordinator']
            server.expected_coordinator_exits += 1; os.kill(old, signal.SIGKILL)
            until = time.monotonic() + 15
            while time.monotonic() < until:
                registry = json.loads((Path(root) / 'processes.json').read_text())
                if registry['coordinator'] and registry['coordinator'] != old: break
                time.sleep(.05)
            else: raise AssertionError('Coordinator replacement timed out')
        for p in projects: wait(p)
        stop_sampling.set(); sampler.join(timeout=30)
        if sampler.is_alive(): raise AssertionError('Sampler failed to stop')
        print('Verifying every stored document...', file=sys.stderr, flush=True)
        final = {}; verification = {}
        for p in projects:
            final[p] = server.request('GET', base(p) + '/diagnostics')
            if final[p]['index'].get('documents') != len(expected[p]):
                raise AssertionError((p, len(expected[p]), final[p]))
            # Read every stored document, partitioned into bounded result windows;
            # verify IDs, original fields, updates and deletions without count estimates.
            actual = {}
            tags = sorted(known_tags[p])
            for tag in tags:
                offset = 0
                while True:
                    result = server.request('POST', base(p) + '/search',
                                            {'query': 'tag:' + tag, 'limit': 100, 'offset': offset,
                                             'sort': [{'field': 'price', 'order': 'asc'}]})
                    for hit in result['hits']:
                        if hit['id'] in actual: raise AssertionError('Duplicate document: ' + hit['id'])
                        actual[hit['id']] = hit['fields']
                    if len(result['hits']) < 100: break
                    offset += 100
                    if offset > 10000: raise AssertionError('Validation partition exceeds result window')
            if actual != expected[p]:
                raise AssertionError((p, 'Stored originals differ', len(actual), len(expected[p]),
                                      'missing', sorted(expected[p].keys() - actual.keys())[:5],
                                      'extra', sorted(actual.keys() - expected[p].keys())[:5],
                                      'different', [id for id in actual.keys() & expected[p].keys() if actual[id] != expected[p][id]][:5]))
            verification[p] = {'documents': len(actual), 'sha256': digest(actual), 'all_original_fields_equal': True}
        expected_operations = args.projects * math.ceil(args.documents / 250) + sum(
            phase['statuses'].get('202', 0) for phase in phases) + 1
        confirmed_operations = sum(d['processing']['index']['operations'] for d in final.values())
        if confirmed_operations != expected_operations:
            raise AssertionError(('Durable operation count differs from successful admissions',
                                  confirmed_operations, expected_operations))
        final_service = server.request('GET', '/status')
        events = final_service['process_events']
        if events['worker_retirements'] < len(args.concurrency) or events['worker_restarts'] or events['restart_failures']:
            raise AssertionError(('Unexpected supervision counters', events))
        report = {'kind': 'local_capacity_and_consistency_not_production_limit',
                  'date': time.strftime('%Y-%m-%d'), 'platform': platform.platform(),
                  'architecture': platform.machine(), 'logical_cpus': os.cpu_count(),
                  'binary_sha256': hashlib.sha256(Path(integration.BINARY).read_bytes()).hexdigest(),
                  'configuration': {'workers': 2, 'query_threads_per_worker': 4, 'projects': args.projects,
                                    'seed_documents_per_project': args.documents, 'archive_documents': 5000,
                                    'mix': '80% search, 15% upsert, 5% delete; clients and server on same host'},
                  'seed_seconds': round(seed_seconds, 3), 'phases': phases, 'final_service': final_service,
                  'confirmed_business_operations': confirmed_operations,
                  'maintenance': maintenance, 'coordinator_crash_accepted_write_recovered': True,
                  'initial': initial, 'final': final, 'verification': verification,
                  'observed': {
                      'max_pending_documents_per_project': max((v['documents'] for sample in samples for v in sample['pending'].values()), default=0),
                      'max_pending_oldest_age_ms': max((v['oldest_age_ms'] for sample in samples for v in sample['pending'].values()), default=0),
                      'max_worker_peak_rss_bytes': max((w['peak_rss_bytes'] for sample in samples for w in sample['service']['workers']), default=0),
                      'max_query_queued_per_worker': max((w['query_pool']['queued'] for sample in samples for w in sample['service']['workers']), default=0),
                      'max_control_queued_per_worker': max((w['control_pool']['queued'] for sample in samples for w in sample['service']['workers']), default=0),
                      'final_index_bytes': sum(d['index'].get('bytes', 0) for d in final.values()),
                      'archive_count': sum(d['status']['archive']['count'] for d in final.values())},
                  'sampling_errors': sampling_errors, 'samples': samples}
        Path(args.output).write_text(json.dumps(report, ensure_ascii=False, indent=2) + '\n')
        print(json.dumps({k: v for k, v in report.items() if k not in ('initial', 'final', 'samples')},
                         ensure_ascii=False, indent=2), flush=True)
    finally:
        stop_sampling.set()
        if 'sampler' in locals(): sampler.join(timeout=30)
        server.stop()
