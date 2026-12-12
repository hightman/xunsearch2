#!/usr/bin/env python3
"""Black-box HTTP, concurrency and recovery checks using temporary data only."""
import base64
import concurrent.futures
from contextlib import closing
import fcntl
import http.client
import json
import os
from pathlib import Path
import select
import signal
import shutil
import socket
import sqlite3
import struct
import subprocess
import sys
import threading
import tempfile
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request

BINARY = str(Path(sys.argv.pop(1)).resolve()) if len(sys.argv) > 1 else "./build/xunsearch2"
FIELDS = [
    {"name": "id", "type": "id"},
    {"name": "title", "type": "title"},
    {"name": "body", "type": "body"},
    {"name": "tag", "type": "string", "index": False, "index_field": True, "tokenizer": "full", "sortable": True, "weight": 0},
    {"name": "price", "type": "numeric"},
    {"name": "rating", "type": "numeric"},
    {"name": "enabled", "type": "string", "index": False, "index_field": True, "tokenizer": "full", "sortable": True, "weight": 0},
]


class Service:
    def __init__(self, root, *options, auth=None, log_flush=1, request_timeout=20):
        self.root = Path(root)
        self.request_timeout = request_timeout
        self.metadata_connections = {}
        self.expected_worker_exits = 0
        self.expected_coordinator_exits = 0
        self.expected_restart_failures = 0
        self.log = open(self.root / "server.log", "ab", buffering=0)
        env = dict(os.environ)
        for name in ("XS_ADMIN_USER", "XS_ADMIN_PASSWORD"):
            env.pop(name, None)
        if auth:
            env.update(XS_ADMIN_USER=auth[0], XS_ADMIN_PASSWORD=auth[1])
        self.process = subprocess.Popen(
            [BINARY, "--data", str(root), "--port", "0",
             *([] if log_flush is None else ["--log-flush-seconds", str(log_flush)]), *options],
            stdout=subprocess.PIPE, stderr=self.log, env=env, start_new_session=True,
        )
        self.port = None
        until = time.monotonic() + 15
        while time.monotonic() < until:
            if self.process.poll() is not None:
                message = (self.root / "server.log").read_text()
                self.process.stdout.close()
                self.log.close()
                raise AssertionError(message)
            if select.select([self.process.stdout], [], [], 0.1)[0]:
                line = self.process.stdout.readline().decode().strip()
                if line.startswith("LISTEN "):
                    self.port = int(line.rsplit(":", 1)[1])
                    break
        if self.port is None:
            self.stop(kill=True)
            raise AssertionError("Server did not become ready")

    def request(self, method, path, body=None, expected=200, headers=None):
        payload = None if body is None else json.dumps(body, ensure_ascii=False).encode()
        hdr = {"Content-Type": "application/json", **(headers or {})}
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", data=payload, headers=hdr, method=method)
        try:
            response = urllib.request.urlopen(req, timeout=self.request_timeout)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            raw = response.read()
            if response.status != expected:
                raise AssertionError(f"{method} {path}: {response.status}, expected {expected}: {raw[:1000]!r}\n{(self.root / 'server.log').read_text()[-5000:]}")
            if "json" in response.headers.get("Content-Type", ""):
                return json.loads(raw)
            return raw.decode()

    def control(self, message):
        message = {'rpc_id': 'test-control', **message}
        body = json.dumps(message).encode()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as channel:
            channel.settimeout(10)
            channel.connect(str(self.root / 'control.sock'))
            channel.sendall(struct.pack('!I', len(body)) + body)
            def receive(count):
                result = b''
                while len(result) < count:
                    part = channel.recv(count - len(result))
                    if not part: raise AssertionError('Control connection closed')
                    result += part
                return result
            return json.loads(receive(struct.unpack('!I', receive(4))[0]))

    def metadata(self, path):
        # Maintenance fixtures keep their writer alive while the service is running.
        # Closing an external SQLite writer can unlink WAL files needed by readers.
        key = str(path)
        if key not in self.metadata_connections:
            self.metadata_connections[key] = sqlite3.connect(path)
        return self.metadata_connections[key]

    def stop(self, kill=False):
        if self.log.closed:
            return
        if self.process.poll() is None:
            self.process.kill() if kill else self.process.terminate()
        try:
            self.process.wait(timeout=20)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise AssertionError("Graceful shutdown timed out")
        self.process.stdout.close()
        for connection in self.metadata_connections.values():
            connection.close()
        self.metadata_connections.clear()
        self.log.close()
        log = (self.root / "server.log").read_text()
        if "ERROR: AddressSanitizer" in log or "runtime error:" in log:
            raise AssertionError(log)
        if log.count("HTTP worker exited;") > self.expected_worker_exits or log.count("coordinator exited;") > self.expected_coordinator_exits:
            raise AssertionError("Unexpected supervised process exit:\n" + log)
        if log.count("restart failed;") > self.expected_restart_failures:
            raise AssertionError("Unexpected restart failure:\n" + log)
        if not kill and self.process.returncode != 0:
            raise AssertionError((self.root / "server.log").read_text())


class Integration(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="xs2-test-")
        self.addCleanup(self.temp.cleanup)
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.base = "/api/v1/projects/demo"
        self.service.request("PUT", self.base, {"fields": FIELDS}, 201)
        self.wait()

    def status(self, project=None):
        base = self.base if project is None else "/api/v1/projects/" + project
        return self.service.request("GET", base + "/status")

    def wait(self, project=None, mode=None):
        until = time.monotonic() + 20
        while time.monotonic() < until:
            state = self.status(project)
            if state["error"]:
                self.fail(str(state))
            if state["applied"] >= state["accepted"] and (mode is None or state["mode"] == mode):
                return state
            time.sleep(0.03)
        self.fail("Importer did not drain: " + str(self.status(project)))

    def put(self, id, fields, project=None):
        base = self.base if project is None else "/api/v1/projects/" + project
        return self.service.request("PUT", f"{base}/documents/{urllib.parse.quote(id, safe='')}", fields, 202)

    def canonical_schema(self, project='demo'):
        with self.service.metadata(Path(self.temp.name) / 'projects' / project / 'metadata.sqlite3') as db:
            return json.loads(db.execute('SELECT schema FROM projects WHERE name=?', (project,)).fetchone()[0])

    def add_fields(self, fields, expected=200):
        existing = self.service.request('GET', self.base)['fields']
        return self.service.request('PUT', self.base, {'fields': existing + fields}, expected)

    def test_put_is_idempotent_and_field_changes_reset(self):
        self.put('old', {'title': '旧数据'})
        self.wait()
        snapshot = self.service.request('GET', self.base)
        fields = snapshot['fields']
        for body in (snapshot, {}, {'fields': fields}):
            reply = self.service.request('PUT', self.base, body)
            self.assertEqual(reply['result'], 'unchanged')
            self.assertEqual(reply['revision'], snapshot['revision'])
            self.assertEqual(self.query()['hits'][0]['fields']['id'], 'old')
        fields[0]['vno'] = 200
        fields[0]['prefix'] = 'forged'
        self.assertEqual(self.service.request('PUT', self.base, {'fields': fields})['result'], 'unchanged')
        with (Path(self.temp.name) / 'projects/demo/db.import.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.put('queued', {'title': '尚未入库'})
            self.assertEqual(self.service.request('PUT', self.base, {'fields': fields})['result'], 'unchanged')
            # A caller-owned lock must also prevent reset preparation from writing.
            self.service.request('POST', self.base + '/rebuild', {'action': 'reset'}, 503)
        fields.append({'name': 'added'})
        reset = self.service.request('PUT', self.base, {'fields': fields})
        self.assertEqual(reset['result'], 'reset')
        self.assertGreaterEqual(reset['discarded']['documents'], 0)
        self.assertEqual(self.query()['hits'], [])
        self.assertEqual(self.status()['accepted'], self.status()['applied'])
        self.put('new', {'title': '新的数据', 'added': '新的字段'})
        self.wait()
        self.assertEqual(self.service.request('PUT', self.base, {'fields': fields})['result'], 'unchanged')
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['new'])
        # Actual changes to labels, weights, ordering and field membership reset.
        for change in ('weight', 'order', 'remove', 'alias'):
            current = self.service.request('GET', self.base)['fields']
            if change == 'weight': current[1]['weight'] = 7
            elif change == 'order': current[1], current[2] = current[2], current[1]
            elif change == 'remove': current.pop()
            else: current[1]['type'] = 'string'
            reply = self.service.request('PUT', self.base, {'fields': current})
            self.assertEqual(reply['result'], 'reset', change)
            self.assertEqual([f['vno'] for f in reply['fields']], list(range(len(current))))
            self.assertEqual(self.query()['hits'], [])
            self.put(change, {})
            self.wait()

    def test_reset_and_delete_wait_for_old_readers_before_reclaim(self):
        self.put('old', {'title': '旧视图'})
        self.wait()
        project = Path(self.temp.name) / 'projects/demo'
        retired = self.retired_delta()
        with (project / 'reader.db.g1.lock').open('a+b') as lease:
            fcntl.flock(lease, fcntl.LOCK_SH)
            self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
            self.assertEqual(self.query()['hits'], [])
            time.sleep(1.2)
            self.assertTrue(retired.is_dir())
            self.service.request('DELETE', self.base, {})
            self.service.request('GET', self.base, expected=404)
            time.sleep(1.2)
            self.assertTrue(list(project.parent.glob('.deleted-*')))
        until = time.monotonic() + 5
        while list(project.parent.glob('.deleted-*')) and time.monotonic() < until:
            time.sleep(.05)
        self.assertFalse(list(project.parent.glob('.deleted-*')))

    def test_failed_reset_publication_keeps_old_configuration_and_data(self):
        self.put('kept', {'title': '保留数据'})
        self.wait()
        before = self.service.request('GET', self.base)
        fields = before['fields'] + [{'name': 'new_field'}]
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            db.execute('BEGIN IMMEDIATE')
            self.service.request('PUT', self.base, {'fields': fields}, 503)
            db.rollback()
        after = self.service.request('GET', self.base)
        self.assertEqual(after, before)
        self.assertEqual([hit['fields']['id'] for hit in self.query()['hits']], ['kept'])
        reply = self.service.request('PUT', self.base, {'fields': fields})
        self.assertEqual(reply['result'], 'reset')
        self.assertEqual(self.query()['hits'], [])
        self.service.stop()
        self.service = Service(self.temp.name)
        self.assertEqual(self.service.request('GET', self.base)['fields'], reply['fields'])
        self.assertEqual(self.query()['hits'], [])

    def test_reset_rejects_old_forwarded_writes_and_importer_reports(self):
        old = self.service.request('GET', self.base)
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
            epoch = db.execute("SELECT retry_epoch FROM databases WHERE name='db'").fetchone()[0]
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        reply = self.service.control({'type': 'http', 'method': 'PUT', 'path': self.base + '/documents/late',
                                      'body': json.dumps({'title': '过期写入'}),
                                      'instance': identity, 'revision': old['revision']})
        self.assertEqual(reply['status'], 409)
        self.assertEqual(json.loads(reply['body'])['error']['code'], 'project_changed')
        deletion = self.service.control({'type': 'http', 'method': 'DELETE', 'path': self.base,
                                         'body': '{}', 'instance': identity, 'revision': old['revision']})
        self.assertEqual(deletion['status'], 409)
        self.service.request('GET', self.base)
        progress = self.service.control({'type': 'applied', 'project': 'demo', 'database': 'db',
                                         'identity': identity, 'epoch': epoch, 'sequence': 999999})
        self.assertTrue(progress['obsolete'])
        self.assertEqual(self.query()['hits'], [])
        self.assertEqual(self.status()['accepted'], self.status()['applied'])

    def test_reset_preserves_combined_synonyms_and_project_metadata(self):
        self.put('online', {'title': '在线'})
        self.wait()
        self.seed_internal('db_a', [{'id': 'archived', 'title': '归档'}])
        self.seed_internal('trace_test', [{'id': 'logged', 'title': '日志'}], role='log')
        project = Path(self.temp.name) / 'projects/demo'
        fixture = Path(BINARY).parent / 'index_fixture'
        for name, synonyms in [('db', {'shared': ['first'], 'a': ['b']}),
                               ('db_a', {'shared': ['second'], 'c': ['d']})]:
            subprocess.run([str(fixture), 'write', str(project / name), json.dumps(synonyms)],
                           check=True, capture_output=True, timeout=10)
        (project / 'dict.txt').write_text('保留词典文件\n')
        with self.service.metadata(project / 'metadata.sqlite3') as db:
            db.execute("INSERT INTO metadata(key,value) VALUES('test.setting','kept')")
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        with self.service.metadata(project / 'metadata.sqlite3') as db:
            generation = db.execute("SELECT active_generation FROM databases WHERE name='db'").fetchone()[0]
            self.assertEqual(db.execute("SELECT value FROM metadata WHERE key='test.setting'").fetchone()[0], 'kept')
        result = subprocess.run([str(fixture), 'read', str(project / 'db')],
                                check=True, capture_output=True, timeout=10)
        self.assertEqual(json.loads(result.stdout), {'documents': 0,
                         'synonyms': {'shared': ['first', 'second'], 'a': ['b'], 'c': ['d']}})
        self.assertEqual((project / 'dict.txt').read_text(), '保留词典文件\n')
        logged = subprocess.run([str(fixture), 'read', str(project / 'trace_test')],
                                check=True, capture_output=True, timeout=10)
        self.assertEqual(json.loads(logged.stdout)['documents'], 1)
        self.assertEqual(self.query()['hits'], [])

    def test_reset_cancels_online_rebuild_and_project_delete(self):
        self.put('online', {'title': '在线'})
        self.wait()
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('replacement', {'title': '重建'})
        reply = self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.assertEqual(reply['result'], 'reset')
        self.assertEqual(self.query()['hits'], [])
        self.assertEqual(self.status()['mode'], 'normal')
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 409)
        self.put('new', {'title': '重置后'})
        self.wait()
        self.service.request('DELETE', self.base, {})
        self.service.request('GET', self.base, expected=404)
        self.assertEqual(self.service.request('GET', '/api/v1/projects')['projects'], [])
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.wait()
        self.assertEqual(self.query()['hits'], [])
        until = time.monotonic() + 5
        while list((Path(self.temp.name) / 'projects').glob('.deleted-*')) and time.monotonic() < until:
            time.sleep(.05)
        self.assertFalse(list((Path(self.temp.name) / 'projects').glob('.deleted-*')))

    def retired_delta(self):
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0])
        return Path(self.temp.name) / 'projects/demo' / ('.retired-' + layout['delta'])

    def seed_internal(self, name, documents, role="archive"):
        if role == 'archive':
            previous = [hit['fields'] for hit in self.query(limit=100)['hits']]
            self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
            self.service.request('POST', self.base + '/documents', documents, 202)
            self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
            self.wait(mode='normal')
            if previous:
                self.service.request('POST', self.base + '/documents', previous, 202)
                self.wait()
            return
        schema = self.canonical_schema()
        slots = {field["name"]: str(field["vno"]) for field in schema["fields"]}
        payload = [{"id": document["id"], "values": {slots[key]: value for key, value in document.items()}} for document in documents]
        path = Path(self.temp.name) / "projects/demo/metadata.sqlite3"
        import uuid
        layout = {'delta': uuid.uuid4().hex, 'retired': []}
        with self.service.metadata(path) as db:
            db.execute("INSERT INTO databases(project,name,role,layout) VALUES('demo',?,?,?)", (name, role, json.dumps(layout)))
            db.execute("INSERT INTO queue(project,db,generation,kind,payload,schema) VALUES('demo',?,1,'init','{}',?)", (name, json.dumps(schema)))
            cursor = db.execute("INSERT INTO queue(project,db,generation,kind,payload,schema) VALUES('demo',?,1,'upsert',?,?)", (name, json.dumps(payload), json.dumps(schema)))
            db.execute("UPDATE databases SET accepted=? WHERE project='demo' AND name=?", (cursor.lastrowid, name))
        until = time.monotonic() + 10
        while time.monotonic() < until:
            with self.service.metadata(path) as db:
                accepted, applied, error = db.execute("SELECT accepted,applied,error FROM databases WHERE project='demo' AND name=?", (name,)).fetchone()
                self.assertFalse(error, error)
                if applied >= accepted: return
            time.sleep(0.03)
        self.fail("Internal fixture import did not drain")

    def query(self, query="", **options):
        return self.service.request("POST", self.base + "/search", {"query": query, **options})

    def test_flat_layout_and_repeated_archive_updates_leave_no_tombstones(self):
        project = Path(self.temp.name) / 'projects/demo'
        self.assertTrue((project / 'db/iamglass').is_file())
        self.assertFalse((project / 'db_a').exists())
        self.seed_internal('db_a', [{'id': 'same', 'title': '归档旧版本'}, {'id': 'kept', 'title': '保留'}])
        fixture = Path(BINARY).parent / 'index_fixture'
        def count(name):
            result = subprocess.run([str(fixture), 'read', str(project / name)], check=True, capture_output=True)
            return json.loads(result.stdout)['documents']
        self.assertEqual(count('db_a'), 2)
        self.assertEqual(count('db'), 0)
        self.put('same', {'title': '新版'})
        self.wait()
        self.assertEqual(count('db_a'), 1)
        self.assertEqual(count('db'), 1)
        self.service.request('DELETE', self.base + '/documents/same', {}, 202)
        self.wait()
        self.assertEqual(count('db'), 0)
        self.service.request('DELETE', self.base + '/documents/kept', {}, 202)
        self.wait()
        self.assertEqual(count('db_a'), 0)
        self.assertEqual(self.query()['hits'], [])

    def test_cross_database_interrupted_commit_replays_before_queries(self):
        self.seed_internal('db_a', [{'id': 'same', 'title': '旧记录'}])
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sequence = self.put('same', {'title': '恢复后的新记录'})['sequence']
            self.service.stop()
            with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
                layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0])
            fixture = Path(BINARY).parent / 'index_fixture'
            subprocess.run([str(fixture), 'delete', str(project / 'db_a'), 'same'], check=True, capture_output=True)
            # Crash window: archive committed deletion, delta/checkpoint not committed.
            (project / 'db.pending').write_text(json.dumps({'delta': layout['delta'], 'sequence': sequence}))
            self.service = Service(self.temp.name)
            self.service.request('POST', self.base + '/search', {'query': ''}, 503)
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['same'])
        self.assertEqual(self.query()['hits'][0]['fields']['title'], '恢复后的新记录')
        self.assertFalse((project / 'db.pending').exists())
        self.assertEqual(self.query('旧记录')['hits'], [])

    def test_publication_recovers_without_queue_after_partial_moves(self):
        import uuid
        self.put('old', {'title': '完整旧视图'})
        self.wait()
        self.service.stop()
        project = Path(self.temp.name) / 'projects/demo'
        fixture = Path(BINARY).parent / 'index_fixture'
        delta = uuid.uuid4().hex
        with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db, db:
            layout, generation, sequence = db.execute("SELECT layout,next_generation,accepted FROM databases WHERE name='db'").fetchone()
            layout = json.loads(layout)
            schema = json.loads(db.execute("SELECT schema FROM projects WHERE name='demo'").fetchone()[0])
            schema['revision'] += 1
            old = layout['delta']
            plan = {'id': uuid.uuid4().hex, 'kind': 'reset', 'generation': generation,
                    'delta': delta, 'sequence': sequence, 'schema': schema,
                    'retired': [{'id': old, 'generation': 1}],
                    'moves': [{'id': old, 'from': 'db', 'to': '.retired-' + old},
                              {'id': delta, 'from': '.prepared-' + delta, 'to': 'db'}]}
            layout['publication'] = plan
            db.execute("UPDATE databases SET layout=?,mode='publishing',next_generation=next_generation+1,retry_epoch=retry_epoch+1,writer_nonce='' WHERE name='db'", (json.dumps(layout),))
        subprocess.run([str(fixture), 'create', str(project / ('.prepared-' + delta)), delta, str(generation), str(sequence)], check=True, capture_output=True)
        (project / f'reader.db.g{generation}.lock').touch()
        (project / 'db').rename(project / ('.retired-' + old))
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.service = Service(self.temp.name)
            self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['old'])
        self.wait(mode='normal')
        self.assertEqual(self.query()['hits'], [])
        self.assertTrue((project / 'db/iamglass').exists())
        self.assertEqual(self.service.request('GET', self.base)['revision'], schema['revision'])

    def partial_request(self, body, *, chunked=False, first_byte=False, project_put=False):
        encoded = json.dumps(body).encode()
        target = f'PUT {self.base}' if project_put else f'POST {self.base}/documents'
        header = (f'{target} HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n' +
                  ('Transfer-Encoding: chunked\r\n' if chunked else f'Content-Length: {len(encoded)}\r\n') + 'Connection: close\r\n\r\n').encode()
        payload = (f'{len(encoded):x}\r\n'.encode() + encoded + b'\r\n0\r\n\r\n') if chunked else encoded
        full = header + payload
        cut = 1 if first_byte else len(header) + len(payload) // 2
        channel = socket.create_connection(('127.0.0.1', self.service.port), timeout=5)
        self.addCleanup(channel.close)
        channel.sendall(full[:cut])
        time.sleep(.06)
        return channel, full[cut:]

    def finish_partial(self, channel, remaining, expected):
        channel.sendall(remaining)
        response = http.client.HTTPResponse(channel)
        response.begin()
        value = json.loads(response.read())
        self.assertEqual(response.status, expected, value)
        response.close(); channel.close()
        return value

    def test_stale_project_put_cannot_reset_new_fields(self):
        channel, tail = self.partial_request({'fields': FIELDS}, project_put=True)
        fields = FIELDS + [{'name': 'extra'}]
        updated = self.service.request('PUT', self.base, {'fields': fields})
        self.put('kept', {'extra': 'new schema'})
        self.finish_partial(channel, tail, 409)
        self.assertEqual(self.service.request('GET', self.base)['revision'], updated['revision'])
        self.wait()
        self.assertEqual(self.query()['hits'][0]['fields']['extra'], 'new schema')

    def test_forwarded_project_put_cannot_switch_between_create_and_update(self):
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
            barrier = json.loads(db.execute("SELECT value FROM metadata WHERE key='http.barrier'").fetchone()[0])
        message = {'type': 'http', 'method': 'PUT', 'path': self.base,
                   'body': json.dumps({'fields': FIELDS + [{'name': 'extra'}]}),
                   'ingress_session': barrier['session'], 'ingress_epoch': barrier['epoch']}
        self.assertEqual(self.service.control(message)['status'], 409)
        self.service.request('DELETE', self.base)
        self.assertEqual(self.service.control(dict(message, instance=identity, revision=1))['status'], 409)
        self.assertNotIn('demo', self.service.request('GET', '/api/v1/projects')['projects'])

    def test_json_media_type_and_encoding(self):
        for mime, status in [('application/jsonp', 415), ('application/json-patch+json', 415),
                             ('Application/JSON; charset=UTF-8', 200)]:
            with self.subTest(mime=mime):
                self.service.request('POST', self.base + '/search', {'query': ''}, status,
                                     headers={'Content-Type': mime})
        with closing(http.client.HTTPConnection('127.0.0.1', self.service.port, timeout=5)) as conn:
            for body in (b'{"id":"\xff"}', b'{"id":"partial"}\x00trailing'):
                conn.request('POST', self.base + '/documents', body,
                             {'Content-Type': 'application/json'})
                response = conn.getresponse()
                self.assertEqual(response.status, 400, response.read())

    def test_incomplete_document_request_is_rejected_after_reset(self):
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            barrier = json.loads(db.execute("SELECT value FROM metadata WHERE key='http.barrier'").fetchone()[0])
            identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
        channel, tail = self.partial_request({'id': 'old', 'title': 'started before reset'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.assertEqual(self.finish_partial(channel, tail, 409)['error']['code'], 'project_changed')
        current = self.service.request('GET', self.base)
        result = self.service.control({'type': 'http', 'method': 'POST', 'path': self.base + '/documents',
                    'body': '{"id":"old-ipc","title":"stale admission"}', 'instance': identity,
                    'revision': current['revision'], 'ingress_session': barrier['session'], 'ingress_epoch': barrier['epoch']})
        self.assertEqual(result['status'], 409)
        self.put('fresh', {'title': 'after reset'})
        self.wait()
        self.assertEqual([hit['fields']['id'] for hit in self.query()['hits']], ['fresh'])

    def test_chunked_and_partial_header_requests_keep_their_original_boundary(self):
        for chunked, first_byte in ((True, False), (False, True)):
            channel, tail = self.partial_request({'id': 'old', 'title': 'same field names'}, chunked=chunked, first_byte=first_byte)
            fields = self.service.request('GET', self.base)['fields']
            fields[1]['weight'] = fields[1].get('weight', 5) + 1
            self.service.request('PUT', self.base, {'fields': fields})
            self.finish_partial(channel, tail, 409)
            self.assertEqual(self.query()['hits'], [])

    def test_another_project_reset_does_not_reject_incomplete_input(self):
        other = '/api/v1/projects/other'
        self.service.request('PUT', other, {'fields': FIELDS}, 201)
        channel, tail = self.partial_request({'id': 'kept', 'title': 'independent project boundary'})
        self.service.request('POST', other + '/rebuild', {'action': 'reset'})
        self.finish_partial(channel, tail, 202)
        self.wait()
        self.assertEqual([hit['fields']['id'] for hit in self.query()['hits']], ['kept'])

    def test_buffered_pipeline_keeps_the_original_admission_boundary(self):
        body = json.dumps({'id': 'pipelined', 'title': 'old input'}).encode()
        first = f'GET {self.base} HTTP/1.1\r\nHost: localhost\r\n\r\n'.encode()
        second = f'POST {self.base}/documents HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: {len(body)}\r\nConnection: close\r\n\r\n'.encode()
        with socket.create_connection(('127.0.0.1', self.service.port), timeout=5) as channel:
            cut = len(body) // 2
            channel.sendall(first + second + body[:cut])
            response = http.client.HTTPResponse(channel)
            response.begin(); response.read()
            self.assertEqual(response.status, 200)
            response.close()
            self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
            self.finish_partial(channel, body[cut:], 409)
        self.assertEqual(self.query()['hits'], [])

    def test_idle_keepalive_connection_can_submit_fresh_requests_after_reset(self):
        connection = http.client.HTTPConnection('127.0.0.1', self.service.port, timeout=5)
        self.addCleanup(connection.close)
        connection.request('GET', self.base)
        response = connection.getresponse(); response.read()
        self.assertEqual(response.status, 200)
        connection.request('GET', '/status')
        response = connection.getresponse(); response.read()
        self.assertEqual(response.status, 200)
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        connection.request('POST', self.base + '/documents', json.dumps({'id': 'fresh', 'title': 'keepalive'}), {'Content-Type': 'application/json'})
        response = connection.getresponse(); response.read()
        self.assertEqual(response.status, 202)
        connection.request('POST', self.base + '/search', '{"query":""}', {'Content-Type': 'application/json'})
        response = connection.getresponse(); response.read()
        self.assertEqual(response.status, 200)
        self.wait()
        self.assertEqual([hit['fields']['id'] for hit in self.query()['hits']], ['fresh'])

    def test_chinese_fields_reset_and_storage(self):
        self.put("1", {"title": "南京市长江大桥", "body": "中文全文检索", "tag": "Travel", "price": 20})
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query("南京大桥")["hits"]], ["1"])
        self.assertEqual(len(self.query('"南京大桥"')["hits"]), 1)
        self.assertEqual(len(self.query("title:南京大桥")["hits"]), 1)
        before = self.service.request("GET", self.base)
        fields = before['fields']
        fields[1]['name'] = 'subject'
        fields.append({'name': 'extra', 'index': True, 'index_field': True})
        after = self.service.request('PUT', self.base, {'fields': fields})
        self.assertEqual(after['result'], 'reset')
        self.assertEqual(self.query()['hits'], [])
        self.service.request('GET', self.base + '/documents/1', expected=404)
        self.assertEqual(self.query('extra:新字段')['hits'], [])
        self.put("2", {"subject": "新数据", "extra": "新字段"})
        self.wait()
        self.assertEqual(len(self.query("extra:新字段")["hits"]), 1)

    def test_project_search_includes_archive_and_excludes_logs(self):
        self.put("same", {"title": "共同关键词", "tag": "MiXeD", "price": 20, "rating": 1, "enabled": "Y"})
        self.put("empty", {"title": "共同关键词", "tag": "", "price": -9223372036854775808})
        self.put("missing", {"title": "共同关键词"})
        self.wait()
        self.seed_internal("db_a", [
            {"id": "archived", "title": "共同关键词", "tag": "mixed", "price": 10, "rating": 1.0, "enabled": "N"},
            {"id": "same", "title": "过期关键词", "tag": "mixed", "price": -1},
        ])
        self.seed_internal("trace_test", [{"id": "logged", "title": "共同关键词", "tag": "mixed", "price": 0}], role="log")
        result = self.query("共同", extras=[{'op': 'filter', "field": "tag", "term": "mixed"}], sort={"field": "price", "order": "asc"})
        self.assertEqual([h['fields']['id'] for h in result["hits"]], ["archived", "same"])
        self.assertTrue(all("database" not in hit for hit in result["hits"]))
        self.assertEqual(self.query("过期")["hits"], [])
        result = self.query(extras=[{'op': 'filter', "field": "price", "from": 20}])
        self.assertEqual([h['fields']['id'] for h in result["hits"]], ["same"])
        self.assertEqual([h['fields']['id'] for h in self.query(extras=[{'op': 'filter', "field": "tag", "value": ""}])["hits"]], ["empty"])
        self.assertEqual(len(self.query(extras=[{'op': 'filter', "field": "rating", "value": 1.0}])["hits"]), 2)
        self.assertEqual(len(self.query(extras=[{'op': 'filter', "field": "enabled", "value": "Y"}])["hits"]), 1)
        self.assertEqual(self.service.request("GET", self.base + "/documents/archived")["fields"]["price"], 10)
        self.service.request("GET", self.base + "/documents/logged", expected=404)
        self.put("archived", {"title": "更新后的内容"})
        self.wait()
        self.assertNotIn("archived", {h['fields']['id'] for h in self.query("共同")["hits"]})
        self.service.request("DELETE", self.base + "/documents/same", expected=202)
        self.wait()
        self.assertEqual(self.query("过期")["hits"], [])
        self.service.request("GET", self.base + "/documents/same", expected=404)
        self.service.request("DELETE", self.base + "/documents/archived", expected=202)
        self.wait()
        self.service.request("GET", self.base + "/documents/archived", expected=404)

    def test_flat_documents_and_business_id(self):
        path = "/api/v1/projects/products"
        self.service.request("PUT", path, {"fields": [{"name": "sku", "type": "id"}, {"name": "title", "type": "title"}]}, 201)
        self.service.request("POST", path + "/documents", {"sku": "A-1", "title": "业务主键"}, 202)
        self.service.request("PUT", path + "/documents/B-2", {"title": "URL主键"}, 202)
        self.wait("products")
        self.assertEqual(self.service.request("GET", path + "/documents/A-1")["fields"]["sku"], "A-1")
        self.assertEqual(self.service.request("GET", path + "/documents/B-2")["fields"]["sku"], "B-2")
        for body in ({"title": "missing"}, {"sku": 12}, [], [None], [{"sku": "x"}] * 501,
                     [{"sku": "good"}, {"sku": "bad", "unknown": 1}], {"id": "wrong"}):
            self.service.request("POST", path + "/documents", body, 400)
        self.service.request("PUT", path + "/documents/A-1", {"sku": "different"}, 400)
        self.service.request("POST", path + "/documents", {"sku": "wrapped", "fields": {"title": "old"}}, 400)
        result = self.service.request("POST", path + "/search", {"query": "sku:A-1"})
        self.assertEqual([hit['fields']['sku'] for hit in result["hits"]], ["A-1"])
        self.service.request('PUT', path, {'fields': [{'name': 'product_id', 'type': 'id'}, {'name': 'title', 'type': 'title'}]})
        self.service.request('GET', path + '/documents/A-1', expected=404)
        self.service.request("POST", path + "/documents", {"sku": "old-name"}, 400)
        self.service.request("POST", path + "/documents", {"product_id": "p3", "title": "新名称"}, 202)
        self.wait("products")
        self.service.request("GET", path + "/documents/good", expected=404)

    def test_field_defaults_alias_overrides_and_validation(self):
        path = '/api/v1/projects/defaults'
        fields = [
            {'name': 'key', 'type': 'id'}, {'name': 'headline', 'type': 'title'},
            {'name': 'summary', 'type': 'body'},
            {'name': 'other', 'type': 'title', 'index': False, 'index_field': True, 'weight': 2, 'index_pos': False, 'tokenizer': 'full'},
            {'name': 'hidden'}, {'name': 'price', 'type': 'numeric'},
        ]
        schema = self.service.request('PUT', path, {'fields': fields}, 201)
        actual = {f['name']: f for f in self.canonical_schema('defaults')['fields']}
        self.assertEqual([f['vno'] for f in schema['fields']], list(range(6)))
        self.assertEqual((actual['headline']['type'], actual['headline']['index'], actual['headline']['weight'], actual['headline']['index_pos']), ('title', True, 5, True))
        self.assertEqual((actual['summary']['index'], actual['summary']['weight'], actual['summary']['index_pos']), (True, 1, True))
        self.assertEqual((actual['other']['index'], actual['other']['weight'], actual['other']['index_pos']), (False, 2, False))
        self.assertEqual(actual['hidden']['index'], False)
        self.assertTrue(actual['price']['sortable'])
        self.assertNotIn('index', actual['price'])
        self.assertNotIn('stored', actual['headline'])
        visible = self.service.request('GET', path)['fields']
        self.assertEqual(visible[0], {'name': 'key', 'type': 'id', 'vno': 0, 'prefix': 'Q'})
        self.assertEqual(visible[1], {'name': 'headline', 'type': 'title', 'vno': 1, 'prefix': 'B'})
        self.assertNotIn('prefix', visible[2])
        self.assertNotIn('prefix', visible[-1])
        self.assertNotIn('sortable', visible[-1])
        self.assertEqual(visible[3]['index'], False)
        visible[0]['vno'] = 999
        visible[0]['prefix'] = 'ignored'
        copied = self.service.request('PUT', '/api/v1/projects/copied', {'fields': visible}, 201)
        self.assertEqual(copied['fields'], schema['fields'])
        for property in ['index', 'index_field', 'sortable', 'weight', 'tokenizer', 'index_pos']:
            invalid_id = {'name': 'key', 'type': 'id', property: actual['key'][property]}
            self.service.request('PUT', '/api/v1/projects/bad_id', {'fields': [invalid_id]}, 400)
        for property in ['index', 'index_field', 'weight', 'tokenizer', 'index_pos']:
            invalid_numeric = {'name': 'price', 'type': 'numeric', property: actual['headline'][property]}
            self.service.request('PUT', '/api/v1/projects/bad_number',
                                 {'fields': [{'name': 'key', 'type': 'id'}, invalid_numeric]}, 400)
        for bad_index in ['both', 1, None]:
            self.service.request('PUT', '/api/v1/projects/bad_index',
                                 {'fields': [{'name': 'key', 'type': 'id'},
                                             {'name': 'value', 'index': bad_index}]}, 400)
        fields[1]['type'] = 'string'
        changed = self.service.request('PUT', path, {'fields': fields})
        self.assertEqual(changed['result'], 'reset')
        fields[1]['weight'] = 3
        weighted = self.service.request('PUT', path, {'fields': fields})
        self.assertEqual(weighted['result'], 'reset')
        self.assertGreater(weighted['revision'], changed['revision'])
        for invalid in (
            [], [{'name': 'title', 'type': 'title'}],
            [{'name': 'x', 'type': 'id'}, {'name': 'y', 'type': 'id'}],
            [{'name': '_id', 'type': 'id'}],
            [{'name': 'id', 'type': 'id', 'weight': 1}],
            [{'name': 'id', 'type': 'id'}, {'name': 'x', 'type': 'numeric', 'index': False, 'index_field': False}],
            [{'name': 'id', 'type': 'id'}, {'name': 'x', 'stored': True}],
            [{'name': 'id', 'type': 'id'}, {'name': 'x', 'with_pos': True}],
            [{'name': 'id', 'type': 'id'}, {'name': 'x', 'comparable': True}],
            [{'name': 'id', 'type': 'id'}, {'name': 'x', 'type': 'keyword'}],
        ):
            self.service.request('PUT', '/api/v1/projects/invalid', {'fields': invalid}, 400)
        self.service.request('PUT', path, {'fields': [{'name': '_headline', 'type': 'id'}]}, 400)
        self.service.request('PUT', path, {'fields': fields + [{'name': '_extra'}]}, 400)

    def test_field_capacity_and_prefix_namespace(self):
        path = '/api/v1/projects/fieldlimit'
        fields = [{'name': 'key', 'type': 'id'}]
        for number in range(1, 256):
            field = {'name': f'f{number}'}
            if number in (1, 17, 255):
                field.update(index=False, index_field=True, tokenizer='full')
            fields.append(field)
        self.service.request('PUT', path, {'fields': fields}, 201)
        schema = self.service.request('GET', path)
        self.assertEqual(len(schema['fields']), 256)
        self.assertEqual(schema['fields'][-1]['vno'], 255)
        self.service.request('PUT', '/api/v1/projects/overflow',
                             {'fields': fields + [{'name': 'overflow'}]}, 400)
        self.service.request('PUT', path, {'fields': fields + [{'name': 'overflow'}]}, 400)
        current = self.service.request('GET', path)
        self.assertEqual(current['fields'], schema['fields'])
        self.assertEqual(current['revision'], schema['revision'])
        self.service.request('POST', path + '/documents', [
            {'key': 'AbC', 'f1': 'B23', 'f255': 'ÜBER',
             '_index': {'f255': {'terms': ['EXTRA']}}},
            {'key': 'abc', 'f17': '23'},
        ], 202)
        self.wait('fieldlimit')
        for query, expected in [('f1:b23', ['AbC']), ('f17:23', ['abc']),
                                ('f255:über', ['AbC']), ('f255:EXTRA', ['AbC']),
                                ('key:AbC', ['AbC']), ('key:abc', ['abc']),
                                ('key:ABC', []), ('b23', [])]:
            hits = self.service.request('POST', path + '/search', {'query': query})['hits']
            self.assertEqual([hit['fields']['key'] for hit in hits], expected, query)
        self.service.request('DELETE', path + '/documents/AbC', {}, 202)
        self.wait('fieldlimit')
        self.service.request('GET', path + '/documents/AbC', expected=404)
        self.assertEqual(self.service.request('GET', path + '/documents/abc')['id'], 'abc')

    def test_old_importer_attempt_reports_do_not_poison_new_attempt(self):
        path = Path(self.temp.name) / 'projects/demo/metadata.sqlite3'
        def actor():
            with closing(sqlite3.connect(f'file:{path}?mode=ro', uri=True)) as db, db:
                identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
                epoch, nonce = db.execute("SELECT retry_epoch,writer_nonce FROM databases WHERE name='db'").fetchone()
            return {'project': 'demo', 'database': 'db', 'identity': identity,
                    'epoch': epoch, 'writer_nonce': nonce, 'sequence': 0}
        self.put('new', {'title': '初始导入实例'})
        self.wait()
        old = actor()
        self.assertEqual(len(old['writer_nonce']), 32)
        with (path.parent / 'db.import.lock').open('r+b') as lock:
            until = time.monotonic() + 5
            while time.monotonic() < until:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    break
                except BlockingIOError:
                    time.sleep(.01)
            else: self.fail('Initial importer did not exit')
            fcntl.flock(lock, fcntl.LOCK_UN)
        self.put('new', {'title': '新的导入实例'})
        self.wait()
        current = actor()
        self.assertNotEqual(current['writer_nonce'], old['writer_nonce'])
        for message in ({**old, 'type': 'failed', 'error': 'late failure'},
                        {**old, 'type': 'applied', 'sequence': 999999},
                        {**old, 'type': 'failed', 'writer_nonce': '0' * 32,
                         'previous_writer': old['writer_nonce'], 'error': 'late spawn failure'}):
            self.assertTrue(self.service.control(message)['obsolete'])
        self.assertFalse(self.status()['error'])
        # A genuine failure before a new process claims the writer must still block writes.
        self.service.control({**current, 'type': 'failed', 'writer_nonce': '0' * 32,
                              'previous_writer': current['writer_nonce'], 'error': 'spawn failed'})
        self.assertTrue(self.status()['error'])
        self.service.request('PUT', self.base + '/documents/blocked', {'title': 'blocked'}, 503)
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.put('recovered', {'title': '恢复导入'})
        self.wait()
        self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'new', 'recovered'})

    def test_project_publication_gate_does_not_block_other_projects(self):
        self.assertFalse((Path(self.temp.name) / 'generation.lock').exists())
        self.service.request('PUT', '/api/v1/projects/other', {'fields': FIELDS}, 201)
        self.wait('other')
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            with (Path(self.temp.name) / 'projects/demo/publish.lock').open('r+b') as gate:
                fcntl.flock(gate, fcntl.LOCK_EX)
                blocked = pool.submit(self.query)
                self.put('independent', {'title': '独立导入'}, 'other')
                until = time.monotonic() + 5
                while time.monotonic() < until:
                    state = self.status('other')
                    if state['applied'] >= state['accepted']: break
                    time.sleep(.03)
                self.assertEqual(state['applied'], state['accepted'])
                self.assertEqual(self.service.request('GET', '/api/v1/projects/other/documents/independent')['id'], 'independent')
                self.assertFalse(blocked.done(), 'Project gate did not block its own query')
            self.assertEqual(blocked.result(timeout=5)['hits'], [])

    def test_readers_do_not_recreate_missing_runtime_lock_files(self):
        self.put('kept', {'title': '启动恢复'})
        self.wait()
        project = Path(self.temp.name) / 'projects/demo'
        (project / 'publish.lock').unlink()
        self.service.request('GET', self.base, expected=503)
        self.service.request('GET', '/health/ready', expected=503)
        self.assertFalse((project / 'publish.lock').exists())
        (project / 'reader.db.g1.lock').unlink()
        self.service.stop()
        self.service = Service(self.temp.name)
        self.assertTrue((project / 'publish.lock').is_file())
        self.assertTrue((project / 'reader.db.g1.lock').is_file())
        self.assertEqual(self.service.request('GET', self.base + '/documents/kept')['id'], 'kept')

    def test_project_directories_are_independent_and_removal_is_discovered(self):
        self.assertFalse((Path(self.temp.name) / 'metadata.sqlite3').exists())
        project = Path(self.temp.name) / 'projects/demo'
        self.assertTrue((project / 'metadata.sqlite3').is_file())
        self.service.request('PUT', '/api/v1/projects/other', {'fields': FIELDS}, 201)
        self.wait('other')
        self.put('kept', {'title': '独立项目'}, 'other')
        self.wait('other')
        with closing(sqlite3.connect(f"file:{project / 'metadata.sqlite3'}?mode=ro", uri=True)) as db, db:
            old_identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
        shutil.rmtree(project)
        self.assertEqual(self.service.request('GET', '/api/v1/projects')['projects'], ['other'])
        self.service.request('GET', self.base, expected=404)
        self.assertEqual(self.service.request('GET', '/api/v1/projects/other/documents/kept')['id'], 'kept')
        time.sleep(1.2)
        self.assertFalse(project.exists(), 'Scheduler recreated the removed project')
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.wait()
        with closing(sqlite3.connect(f"file:{project / 'metadata.sqlite3'}?mode=ro", uri=True)) as db, db:
            identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
        self.assertNotEqual(old_identity, identity)
        before = self.status()
        message = json.dumps({'rpc_id': 'stale-test', 'type': 'applied', 'project': 'demo', 'database': 'db',
                              'identity': old_identity, 'epoch': 0, 'sequence': 999999}).encode()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as channel:
            channel.settimeout(5)
            channel.connect(str(Path(self.temp.name) / 'control.sock'))
            channel.sendall(struct.pack('!I', len(message)) + message)
            def receive(count):
                result = b''
                while len(result) < count:
                    part = channel.recv(count - len(result))
                    self.assertTrue(part)
                    result += part
                return result
            response = json.loads(receive(struct.unpack('!I', receive(4))[0]))
        self.assertEqual(response['status'], 200)
        self.assertTrue(response['obsolete'])
        self.assertEqual(self.status(), before)
        stale = subprocess.run([BINARY, '--import', self.temp.name, 'demo', 'db', '0', old_identity, str(os.getpid()), '0' * 32, 'import', '30', 'local'],
                               capture_output=True, timeout=10)
        self.assertEqual(stale.returncode, 0, stale.stderr)
        self.put('new', {'title': '新的项目实例'})
        self.wait()
        self.assertEqual([hit['fields']['id'] for hit in self.query()['hits']], ['new'])

    def test_persistent_queue_budget_is_shared_by_projects(self):
        self.service.request('PUT', '/api/v1/projects/other', {'fields': FIELDS}, 201)
        self.wait('other')
        root = Path(self.temp.name)
        with (root / 'projects/demo/db.import.lock').open('a+b') as first, \
             (root / 'projects/other/db.import.lock').open('a+b') as second:
            fcntl.flock(first, fcntl.LOCK_EX)
            fcntl.flock(second, fcntl.LOCK_EX)
            with self.service.metadata(root / 'projects/demo/metadata.sqlite3') as db:
                db.execute("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<9999) "
                           "INSERT INTO queue(project,db,generation,kind,payload,schema) "
                           "SELECT 'demo','db',1,'init','{}',schema FROM n,projects")
                db.execute("UPDATE databases SET accepted=(SELECT max(id) FROM queue) WHERE name='db'")
            self.put('last', {'title': '共享预算'}, 'other')
            self.service.request('PUT', self.base + '/documents/full', {'title': '超过预算'}, 503)
            with self.service.metadata(root / 'projects/demo/metadata.sqlite3') as db:
                self.assertEqual(db.execute('SELECT count FROM queue_usage').fetchone()[0], 9999)

    def test_importer_stops_when_project_directory_is_removed(self):
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('a+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.service.request('POST', self.base + '/documents',
                                 [{'id': str(i), 'title': '南京市长江大桥' * 100}
                                  for i in range(400)], 202)
            fcntl.flock(lock, fcntl.LOCK_UN)
            until = time.monotonic() + 8
            while time.monotonic() < until:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    fcntl.flock(lock, fcntl.LOCK_UN)
                except BlockingIOError:
                    break
                time.sleep(.005)
            else:
                self.fail('No active importer was observed: ' + (Path(self.temp.name) / 'server.log').read_text())
            shutil.rmtree(project)
        time.sleep(1.2)
        self.assertFalse(project.exists(), 'Importer recreated a deleted project')
        self.assertEqual(self.service.request('GET', '/api/v1/projects')['projects'], [])

    def test_tokenizers_codepoints_and_same_query_analysis(self):
        self.add_fields([
            {'name': 'splitter', 'index': False, 'index_field': True, 'tokenizer': 'split(,)', 'weight': 0},
            {'name': 'colon', 'index': False, 'index_field': True, 'tokenizer': 'split(:)', 'weight': 0},
            {'name': 'chunks', 'index': False, 'index_field': True, 'tokenizer': 'xlen(2)', 'weight': 0},
            {'name': 'steps', 'index': False, 'index_field': True, 'tokenizer': 'xstep(2,4)', 'weight': 0},
            {'name': 'fulltext', 'index': True, 'index_field': True, 'tokenizer': 'full', 'weight': 2},
            {'name': 'silent', 'index': False, 'index_field': True, 'tokenizer': 'none'},
        ])
        self.put('rules', {'splitter': 'red,blue', 'colon': 'a:b', 'chunks': '南京长江大桥', 'steps': '20261128', 'fulltext': '完整词语', 'silent': '不产生词'})
        self.wait()
        for query in ['splitter:red,blue', 'colon:"a:b"', 'chunks:南京长江', 'steps:202611', 'fulltext:完整词语']:
            self.assertEqual([h['fields']['id'] for h in self.query(query)['hits']], ['rules'], query)
        self.assertEqual(self.query(extras=[{'op': 'filter', 'field': 'chunks', 'term': '京长'}])['hits'], [])
        self.assertEqual(len(self.query(extras=[{'op': 'filter', 'field': 'steps', 'term': '2026'}])['hits']), 1)
        self.assertEqual(len(self.query('完整词语')['hits']), 1)
        self.put('long_default', {'title': '南京', 'fulltext': 'short'})
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query('南京' * 100)['hits']], ['long_default'])
        self.assertEqual(self.query('silent:不产生词')['hits'], [])
        for definition in ['split()', 'xlen(0)', 'xlen(2,3)', 'xstep(1,0)', 'xstep(1,2,3)', 'chunks(2)', 'prefixes(2)', 'full(x)', 'xlen(2', 'default()', 'split:,']:
            self.add_fields([{'name': 'invalid', 'index': False, 'index_field': True, 'tokenizer': definition}], expected=400)

    def test_index_routes_and_sortable_are_independent(self):
        self.add_fields([
            {'name': 'self_only', 'index': False, 'index_field': True}, {'name': 'mixed_only', 'index': True, 'index_field': False},
            {'name': 'none_only'}, {'name': 'ordered', 'sortable': True},
            {'name': 'date', 'sortable': True, 'index': False, 'index_field': True, 'tokenizer': 'xstep(2,4)', 'weight': 0},
        ])
        self.put('first', {'self_only': '独立检索', 'mixed_only': '联合检索', 'none_only': '不可检索', 'ordered': '', 'date': '20260101'})
        self.put('second', {'ordered': 'b', 'date': '20261128'})
        self.put('missing', {'ordered': None})
        self.wait()
        self.assertEqual(self.query('独立检索')['hits'], [])
        self.assertEqual(len(self.query('self_only:独立检索')['hits']), 1)
        self.assertEqual(len(self.query('联合检索')['hits']), 1)
        self.assertEqual(self.query('不可检索')['hits'], [])
        for name in ['mixed_only', 'none_only', 'price']:
            self.service.request('POST', self.base + '/search', {'query': name + ':x'}, 400)
        self.assertEqual([h['fields']['id'] for h in self.query(extras=[{'op': 'filter', 'field': 'ordered', 'value': ''}])['hits']], ['first'])
        self.assertEqual([h['fields']['id'] for h in self.query(extras=[{'op': 'filter', 'field': 'date', 'from': '20260101', 'to': '20261231'}], sort={'field': 'date'})['hits']], ['first', 'second'])
        self.assertEqual(len(self.query('date:2026')['hits']), 2)
        self.service.request('POST', self.base + '/search', {'sort': {'field': 'self_only'}}, 400)
        self.service.request('POST', self.base + '/search', {'extras': [{'op': 'filter', 'field': 'self_only', 'value': '独立检索'}]}, 400)
        self.service.request('POST', self.base + '/search', {'extras': [{'op': 'filter', 'field': 'ordered', 'term': 'b'}]}, 400)
        self.assertEqual(self.service.request('GET', self.base + '/documents/first')['fields']['none_only'], '不可检索')
        self.assertNotIn('ordered', self.service.request('GET', self.base + '/documents/missing')['fields'])

    def test_position_checks_use_the_complete_field_prefix(self):
        # AB and BB share their low digit with the id and title slots.
        self.add_fields([{'name': 'pad' + str(i)} for i in range(len(FIELDS), 16)] + [
            {'name': 'pos16', 'index_field': True},
            {'name': 'nopos17', 'index_field': True, 'index_pos': False},
        ])
        self.put('wide', {'pos16': 'alpha beta', 'nopos17': 'alpha beta'})
        self.wait()
        for expression in ['{}:"alpha beta"', '{}:(alpha NEAR beta)']:
            result = self.query(expression.format('pos16'), diagnostics=1)
            self.assertEqual([hit['fields']['id'] for hit in result['hits']], ['wide'])
            self.assertEqual({t['field'] for t in result['diagnostics']['terms']}, {'pos16'})
            self.service.request('POST', self.base + '/search',
                                 {'query': expression.format('nopos17')}, 400)

    def test_positions_weight_and_supplemental_index(self):
        self.add_fields([
            {'name': 'nopos', 'type': 'title', 'index': False, 'index_field': True, 'index_pos': False},
            {'name': 'boolpos', 'type': 'title', 'index': False, 'index_field': True, 'weight': 0},
            {'name': 'tag_terms', 'index': False, 'index_field': True, 'tokenizer': 'split(,)', 'weight': 0},
        ])
        self.put('extras', {'title': '原始标题', 'body': None, 'nopos': 'alpha beta', 'boolpos': 'alpha beta', 'tag_terms': None,
                            '_index': {'title': {'terms': ['金陵', {'term': 'nanjing', 'weight': 2}], 'texts': ['六朝古都旅游']},
                                       'body': {'texts': ['仅用于索引的补充正文']}, 'tag_terms': {'texts': ['red,blue'], 'terms': ['/a', '/a/b', '/a/b/c']}}})
        self.wait()
        self.assertGreater(self.query('nopos:alpha')['hits'][0]['weight'], 0)
        self.assertEqual(self.query('boolpos:alpha')['hits'][0]['weight'], 0)
        self.assertEqual(len(self.query('boolpos:"alpha beta"')['hits']), 1)
        self.assertEqual(len(self.query('boolpos:alpha NEAR boolpos:beta')['hits']), 1)
        self.service.request('POST', self.base + '/search', {'query': 'nopos:alpha NEAR nopos:beta'}, 400)
        self.service.request('POST', self.base + '/search', {'query': 'nopos:"alpha beta"'}, 400)
        for query in ['title:金陵', 'title:六朝古都', '仅用于索引', 'tag_terms:red,blue', 'tag_terms:"/a/b"']:
            self.assertEqual(len(self.query(query)['hits']), 1, query)
        document = self.service.request('GET', self.base + '/documents/extras')['fields']
        self.assertEqual(document['title'], '原始标题')
        self.assertNotIn('body', document)
        self.assertNotIn('tag_terms', document)
        self.assertNotIn('_index', document)
        for extra in [{'id': {'terms': ['fake']}}, {'price': {'terms': ['100']}}, {'title': {'terms': ['']}}, {'title': {'terms': ['\x01evil']}}, {'tag_terms': {'texts': [None]}}]:
            self.put_invalid_extra(extra)
        self.put('extras', {'title': '替换标题'})
        self.wait()
        self.assertEqual(self.query('title:金陵')['hits'], [])
        self.assertEqual(self.query('tag_terms:red')['hits'], [])

    def put_invalid_extra(self, extra):
        self.service.request('PUT', self.base + '/documents/invalid', {'_index': extra}, 400)

    def test_numeric_results_keep_source_value_not_decoded_double(self):
        self.put('large', {'price': 9007199254740993})
        self.put('adjacent', {'price': 9007199254740992})
        self.wait()
        self.assertEqual(self.service.request('GET', self.base + '/documents/large')['fields']['price'], 9007199254740993)
        hits = self.query(extras=[{'op': 'filter', 'field': 'price', 'value': 9007199254740993}])['hits']
        self.assertEqual(len(hits), 2)  # The sortable representation intentionally has double precision.
        self.assertEqual({h['fields']['id']: h['fields']['price'] for h in hits}['large'], 9007199254740993)
        self.service.request('PUT', self.base + '/documents/bad', {'price': True}, 400)
        self.service.request('PUT', self.base + '/documents/bad', {'price': '100'}, 400)

    def test_batch_validation_is_atomic_and_delete_idempotent(self):
        path = self.base + "/documents"
        self.service.request("POST", path, [{"id": "a", "title": "first"}, {"id": "b", "unknown": "bad"}], 400)
        self.wait()
        self.assertEqual(self.query()["hits"], [])
        self.service.request("POST", path, [{"id": "a", "title": "first"}, {"id": "b", "title": "second"}], 202)
        self.wait()
        self.assertEqual(len(self.query()["hits"]), 2)
        self.service.request("DELETE", self.base + "/documents/a", expected=202)
        self.service.request("DELETE", self.base + "/documents/a", expected=202)
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query()["hits"]], ["b"])
        self.put("b", {"price": 1})
        self.wait()
        self.assertEqual(self.query("second")["hits"], [])

    def test_rebuild_keeps_old_searches_and_switches(self):
        route = self.base + "/rebuild"
        retired = self.retired_delta()
        # Begin must not discard an already accepted but not yet imported write.
        with open(Path(self.temp.name) / "projects/demo/db.import.lock", "a+b") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.put("old", {"title": "旧文档"})
            self.service.request("POST", route, {"action": "begin"}, 202)
            self.put("new", {"title": "新文档"})
        state = self.wait(mode="rebuilding")
        self.assertNotIn("active_generation", state)
        self.assertNotIn("write_generation", state)
        self.assertEqual([h['fields']['id'] for h in self.query()["hits"]], ["old"])
        self.service.request("POST", route, {"action": "finish"}, 202)
        self.wait(mode="normal")
        self.assertEqual([h['fields']['id'] for h in self.query()["hits"]], ["new"])
        until = time.monotonic() + 5

        while retired.exists() and time.monotonic() < until:
            time.sleep(0.05)
        self.assertFalse(retired.exists(), "Retired index was kept as history")

    def test_rebuild_cancel_retains_online_database(self):
        self.put("old", {"title": "旧文档"}); self.wait()
        route = self.base + "/rebuild"
        self.service.request("POST", route, {"action": "begin"}, 202)
        self.put("new", {"title": "新文档"})
        self.service.request("POST", route, {"action": "cancel"}, 202)
        self.wait(mode="normal")
        self.assertEqual([h['fields']['id'] for h in self.query()["hits"]], ["old"])
        self.put("after", {"title": "取消之后"}); self.wait()
        self.assertEqual({h['fields']['id'] for h in self.query()["hits"]}, {"old", "after"})

    def test_rebuild_switch_during_continuous_queries(self):
        path = self.base + "/documents"
        self.service.request("POST", path, [{"id": f"old-{i}", "title": "旧数据"} for i in range(30)], 202)
        self.wait()
        route = self.base + "/rebuild"
        retired = self.retired_delta()
        stop = threading.Event()

        def reader():
            samples = 0
            while not stop.is_set():
                hits = self.query()["hits"]
                self.assertEqual(len(hits), 10)
                # Each query sees one complete generation, never a mixture or an empty rebuild target.
                prefixes = {hit['fields']['id'].split("-")[0] for hit in hits}
                self.assertEqual(len(prefixes), 1)
                self.assertTrue(prefixes <= {"old", "new"})
                samples += 1
            return samples

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            readers = [pool.submit(reader) for _ in range(8)]
            try:
                self.service.request("POST", route, {"action": "begin"}, 202)
                self.service.request("POST", path, [{"id": f"new-{i}", "title": "新数据"} for i in range(30)], 202)
                self.service.request("POST", route, {"action": "finish"}, 202)
                self.wait(mode="normal")

                until = time.monotonic() + 6
                while retired.exists() and time.monotonic() < until:
                    time.sleep(0.05)
                self.assertFalse(retired.exists(), "New queries kept an unused old generation alive")
            finally:
                stop.set()
            self.assertTrue(all(future.result() > 0 for future in readers))

    def test_pending_writes_survive_server_crash(self):
        lockpath = Path(self.temp.name) / "projects/demo/db.import.lock"
        with open(lockpath, "a+b") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sequence = self.put("pending", {"title": "重启恢复"})["sequence"]
            self.assertEqual(self.query("重启恢复")["hits"], [])
            self.service.stop(kill=True)
            self.service = Service(self.temp.name)
            self.assertLess(self.status()["applied"], sequence)
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query("重启恢复")["hits"]], ["pending"])
        with closing(sqlite3.connect(f"file:{Path(self.temp.name) / 'projects/demo/metadata.sqlite3'}?mode=ro", uri=True)) as db, db:
            self.assertEqual(db.execute("select count(*) from queue").fetchone()[0], 0)
            self.assertEqual(db.execute("select count,bytes from queue_usage").fetchone(), (0, 0))

    def test_concurrent_writes_searches_and_order(self):
        def call(i):
            if i % 3 == 0:
                self.query("并发")
                return None
            response = self.put("same", {"title": "并发检索", "price": i})
            return response["sequence"], i
        with concurrent.futures.ThreadPoolExecutor(max_workers=24) as pool:
            writes = [result for result in pool.map(call, range(180)) if result]
        self.assertEqual(len({seq for seq, _ in writes}), len(writes))
        self.wait()
        document = self.service.request("GET", self.base + "/documents/same")
        self.assertEqual(document["fields"]["price"], max(writes)[1])
        self.assertEqual(len(self.query("并发")["hits"]), 1)

    def test_keepalive_and_disconnected_clients(self):
        connection = http.client.HTTPConnection("127.0.0.1", self.service.port, timeout=10)
        for _ in range(30):
            connection.request("GET", "/health/live")
            response = connection.getresponse()
            self.assertEqual(response.status, 200)
            response.read()
        connection.close()
        def disconnect(i):
            sock = socket.create_connection(("127.0.0.1", self.service.port))
            data = json.dumps({"query": "中文"}).encode()
            sock.sendall(f"POST {self.base}/search HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: {len(data)}\r\n\r\n".encode() + data)
            sock.close()
        with concurrent.futures.ThreadPoolExecutor(max_workers=24) as pool:
            list(pool.map(disconnect, range(120)))
        time.sleep(0.3)
        self.assertEqual(self.service.request("GET", "/health/ready")["status"], "ready")

    def test_blocked_project_does_not_block_another_project(self):
        other = "/api/v1/projects/other"
        self.service.request("PUT", other, {"fields": FIELDS}, 201)
        self.wait("other")
        with open(Path(self.temp.name) / "projects/demo/db.import.lock", "a+b") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            seq = self.put("pending", {"title": "等待写入"})["sequence"]
            self.put("independent", {"title": "另一个项目"}, "other")
            self.wait("other")
            self.assertLess(self.status()["applied"], seq)
            result = self.service.request("POST", other + "/search", {"query": "另一个"})
            self.assertEqual(len(result["hits"]), 1)
        self.wait()
        self.assertEqual(self.query("另一个")["hits"], [])

    def test_slow_large_responses_apply_backpressure_and_recover(self):
        # Response bytes are budgeted per worker. With two workers the 56 MiB
        # load may split evenly and never exceed either 32 MiB budget.
        self.service.stop()
        self.service = Service(self.temp.name, '--workers', '1')
        for batch in range(3):
            self.service.request("POST", self.base + "/documents", [{"id": f"large-{batch}-{i}", "body": "x" * 100000} for i in range(8)], 202)
        self.wait()
        sockets = []
        try:
            data = json.dumps({"query": "", "limit": 20}).encode()
            request = f"POST {self.base}/search HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: {len(data)}\r\n\r\n".encode() + data
            for _ in range(28):
                sock = socket.socket()
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
                sock.settimeout(15)
                sock.connect(("127.0.0.1", self.service.port))
                sock.sendall(request)
                sockets.append(sock)
            time.sleep(0.5)
            statuses = []
            for sock in sockets:
                statuses.append(int(sock.recv(4096).split(b" ", 2)[1]))
            self.assertIn(200, statuses)
            self.assertIn(503, statuses)
            self.assertTrue(set(statuses) <= {200, 503}, statuses)
        finally:
            for sock in sockets:
                sock.close()
        time.sleep(0.3)
        self.assertEqual(len(self.query(limit=20)["hits"]), 20)

    def test_bad_inputs_and_embedded_docs(self):
        self.service.request("POST", self.base + "/search/", {"query": ""})
        self.service.request("POST", self.base + "/%73earch", {"query": ""})
        self.assertIn("xunsearch2", self.service.request("GET", "/docs/"))
        self.assertIn('/docs/api/', self.service.request("GET", "/docs/"))
        ui = self.service.request("GET", "/docs/api/")
        self.assertIn("SwaggerUIBundle", ui)
        self.assertIn("validatorUrl: null", ui)
        for name, mime in (("swagger-ui-bundle.js", "application/javascript"),
                           ("swagger-ui.css", "text/css")):
            with urllib.request.urlopen(f"http://127.0.0.1:{self.service.port}/docs/api/{name}") as response:
                self.assertEqual(response.status, 200)
                self.assertIn(mime, response.headers["Content-Type"])
                self.assertEqual(response.read(), (Path(__file__).resolve().parent.parent / "third_party/swagger-ui" / name).read_bytes())
        spec = self.service.request("GET", "/openapi.json")
        self.assertEqual(spec["openapi"], "3.0.3")
        self.assertEqual(spec["info"]["version"], subprocess.check_output([BINARY, "--version"], text=True).strip().split()[-1])
        self.assertTrue(spec["paths"])
        self.service.request("PATCH", self.base + "/schema", {}, 404)
        self.assertEqual(self.service.request("GET", self.base)["revision"], 1)
        self.service.request("PUT", self.base + "/schema", {"fields": []}, 404)
        self.service.request("POST", self.base + "/search", {"limit": 101}, 400)
        self.service.request("POST", self.base + "/search", {"databases": ["db"]}, 400)
        self.service.request("GET", self.base + "/databases", expected=404)
        self.service.request("PUT", self.base + "/databases/default", {}, 404)
        self.service.request("PUT", self.base + "/databases/default/documents/old", {"title": "old route"}, 404)
        project = self.service.request("GET", self.base)
        self.assertNotIn("databases", project)
        self.assertNotIn("default_database", project)
        self.service.request("POST", self.base + "/search", {"extras": [{'op': 'filter', "field": "tag", "value": None}]}, 400)
        self.service.request("PUT", self.base + "/documents/1", {"price": "100"}, 400)
        # Send headers only: libevent rejects an oversized Content-Length before reading its body.
        with socket.create_connection(("127.0.0.1", self.service.port), timeout=10) as sock:
            sock.sendall(f"PUT {self.base}/documents/1 HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 1048577\r\n\r\n".encode())
            self.assertIn(b" 413 ", sock.recv(4096))
        req = urllib.request.Request(f"http://127.0.0.1:{self.service.port}{self.base}/search", b"{bad", {"Content-Type": "application/json"})
        with self.assertRaises(urllib.error.HTTPError) as caught:
            urllib.request.urlopen(req)
        self.assertEqual(caught.exception.code, 400)
        caught.exception.close()

    def test_single_instance_data_lock(self):
        result = subprocess.run([BINARY, "--data", self.temp.name, "--port", "0"], capture_output=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"already in use", result.stderr)

    def test_multiple_http_workers_and_worker_restart(self):
        registry = Path(self.temp.name) / "processes.json"
        before = json.loads(registry.read_text())
        self.assertEqual(before["master"], self.service.process.pid)
        self.assertEqual(len(before["workers"]), 2)

        def title(pid):
            return subprocess.check_output(
                ["ps", "-ww", "-p", str(pid), "-o", "args="], text=True,
            ).strip()

        self.assertEqual(title(before["master"]),
                         f"xunsearch2: master 127.0.0.1:{self.service.port}")
        self.assertEqual(title(before["coordinator"]), "xunsearch2: write coordinator")
        worker_titles = {pid: title(pid) for pid in before["workers"]}
        self.assertEqual(set(worker_titles.values()),
                         {"xunsearch2: http worker 1", "xunsearch2: http worker 2"})

        def get_worker(_):
            with urllib.request.urlopen(f"http://127.0.0.1:{self.service.port}/health/live", timeout=10) as response:
                response.read()
                return int(response.headers["X-Xunsearch-Worker"])

        with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
            used = set(pool.map(get_worker, range(96)))
        self.assertEqual(used, set(before["workers"]))
        victim = before["workers"][0]
        self.service.expected_worker_exits += 1
        os.kill(victim, signal.SIGKILL)
        until = time.monotonic() + 10
        while time.monotonic() < until:
            after = json.loads(registry.read_text())
            if victim not in after["workers"] and len(after["workers"]) == 2:
                break
            time.sleep(0.03)
        else:
            self.fail("Master did not replace the exited HTTP worker")
        self.assertEqual(after["master"], before["master"])
        self.assertEqual(after["coordinator"], before["coordinator"])
        replacement = (set(after["workers"]) - set(before["workers"])).pop()
        self.assertEqual(title(replacement), worker_titles[victim])
        self.assertEqual(self.service.request("GET", "/health/ready")["status"], "ready")

    def test_coordinator_restart_preserves_queue_and_queries(self):
        registry = Path(self.temp.name) / "processes.json"
        before = json.loads(registry.read_text())
        with open(Path(self.temp.name) / "projects/demo/db.import.lock", "a+b") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.put("pending", {"title": "协调进程恢复"})
            self.service.expected_coordinator_exits += 1
            os.kill(before["coordinator"], signal.SIGKILL)
            self.assertEqual(self.query("协调进程恢复")["hits"], [])
            until = time.monotonic() + 10
            while time.monotonic() < until:
                after = json.loads(registry.read_text())
                if after["coordinator"] is not None and after["coordinator"] != before["coordinator"]:
                    break
                time.sleep(0.03)
            else:
                self.fail("Master did not replace the exited coordinator")
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query("协调进程恢复")["hits"]], ["pending"])
        self.put("after", {"title": "恢复后写入"})
        self.wait()
        self.assertEqual(len(self.query("恢复后写入")["hits"]), 1)

    def test_failed_coordinator_restart_keeps_healthy_workers(self):
        registry = Path(self.temp.name) / "processes.json"
        before = json.loads(registry.read_text())
        self.service.expected_coordinator_exits += 1
        self.service.expected_restart_failures += 1
        with open(Path(self.temp.name) / "coordinator.lock", "a+b") as lock:
            os.kill(before["coordinator"], signal.SIGKILL)
            fcntl.flock(lock, fcntl.LOCK_EX)
            until = time.monotonic() + 5
            failed = None
            while time.monotonic() < until:
                output = subprocess.check_output(["ps", "-axo", "pid=,ppid="], text=True)
                children = {int(line.split()[0]) for line in output.splitlines() if len(line.split()) == 2 and int(line.split()[1]) == before["master"]}
                candidates = children - set(before["workers"]) - {before["coordinator"]}
                if candidates:
                    failed = candidates.pop()
                    break
                time.sleep(0.03)
            self.assertIsNotNone(failed)
            os.kill(failed, signal.SIGKILL)
            until = time.monotonic() + 5
            while time.monotonic() < until:
                if "restart failed;" in (Path(self.temp.name) / "server.log").read_text():
                    break
                time.sleep(0.03)
            else:
                self.fail("Startup failure was not recorded")
            self.assertIsNone(self.service.process.poll(), "Restart failure stopped the master")
            self.assertEqual(self.query()["hits"], [])
        until = time.monotonic() + 8
        while time.monotonic() < until:
            after = json.loads(registry.read_text())
            if after["coordinator"] is not None and after["coordinator"] not in {before["coordinator"], failed}:
                break
            time.sleep(0.03)
        else:
            self.fail("Master did not retry the failed startup")
        self.assertEqual(set(after["workers"]), set(before["workers"]))
        self.put("after", {"title": "重试成功"})
        self.wait()

    def test_retired_generation_waits_for_cross_process_reader(self):
        self.put("old", {"title": "旧数据"})
        self.wait()
        reader = Path(self.temp.name) / "projects/demo/reader.db.g1.lock"
        old = self.retired_delta()
        with open(reader, "a+b") as lock:
            fcntl.flock(lock, fcntl.LOCK_SH)
            route = self.base + "/rebuild"
            self.service.request("POST", route, {"action": "begin"}, 202)
            self.put("new", {"title": "新数据"})
            self.service.request("POST", route, {"action": "finish"}, 202)
            self.wait(mode="normal")
            time.sleep(1.2)

            self.assertTrue(old.exists(), "Coordinator removed a generation still held by another process")
            self.assertEqual([h['fields']['id'] for h in self.query()["hits"]], ["new"])
        until = time.monotonic() + 5
        while old.exists() and time.monotonic() < until:
            time.sleep(0.03)
        self.assertFalse(old.exists())

    def test_import_failure_stops_and_retry(self):
        self.service.stop()
        generation = Path(self.temp.name) / "projects/demo/db"
        # A malformed backend marker makes the importer fail without dropping its queue.
        broken = generation / "iamglass"
        original = broken.read_bytes()
        broken.write_bytes(b"not a xapian database\n")
        self.service = Service(self.temp.name)
        self.put("a", {"title": "失败后重试"})
        until = time.monotonic() + 10
        while not self.status()["error"] and time.monotonic() < until:
            time.sleep(0.05)
        self.assertTrue(self.status()["error"])
        self.service.request("PUT", self.base + "/documents/b", {"title": "must not skip"}, 503)
        broken.write_bytes(original)
        self.service.request("POST", self.base + "/retry", {}, 202)
        self.wait()
        self.assertEqual(len(self.query("失败后重试")["hits"]), 1)


class ResultFeatures(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    seed_internal = Integration.seed_internal
    canonical_schema = Integration.canonical_schema

    def seed_groups(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'a1', 'title': 'common', 'tag': 'A', 'price': 1},
            {'id': 'a2', 'title': 'common', 'tag': 'A', 'price': 2},
            {'id': 'b1', 'title': 'common', 'tag': 'B', 'price': 3},
            {'id': 'b2', 'title': 'common', 'tag': 'B', 'price': 4},
            {'id': 'e1', 'title': 'common', 'tag': '', 'price': 5},
            {'id': 'e2', 'title': 'common', 'tag': '', 'price': 6},
            {'id': 'm1', 'title': 'common', 'price': 7},
            {'id': 'm2', 'title': 'common', 'tag': None, 'price': 8}], 202)
        self.wait()

    def test_collapse_groups_empty_and_missing_values_with_sorting_and_paging(self):
        self.seed_groups()
        body = {'query': 'common', 'collapse': {'field': 'tag'},
                'sort': {'field': 'price', 'order': 'desc'}, 'limit': 100}
        result = self.service.request('POST', self.base + '/search', body)
        self.assertEqual([h['fields']['id'] for h in result['hits']], ['m2', 'm1', 'e2', 'b2', 'a2'])
        self.assertEqual(result['collapse']['max'], 1)
        self.assertEqual(result['collapse']['uncollapsed_total']['estimated'], 8)
        self.assertTrue(all(h['collapse']['others_lower_bound'] >= 0 for h in result['hits']))
        page = self.service.request('POST', self.base + '/search', {**body, 'offset': 2, 'limit': 2})
        self.assertEqual([h['fields']['id'] for h in page['hits']], ['e2', 'b2'])
        two = self.service.request('POST', self.base + '/search', {**body, 'collapse': {'field': 'tag', 'max': 2}})
        self.assertEqual(len(two['hits']), 8)
        raw = self.query('common', limit=100)
        self.assertNotIn('collapse', raw)
        self.assertTrue(all('collapse' not in h for h in raw['hits']))

    def test_collapse_joint_archive_and_delta_tracks_updates_and_deletions(self):
        self.seed_internal('db_a', [{'id': 'old', 'title': 'common', 'tag': 'same', 'price': 10}])
        self.put('live', {'title': 'common', 'tag': 'same', 'price': 20})
        self.wait()
        body = {'query': 'common', 'collapse': {'field': 'tag'}, 'sort': {'field': 'price', 'order': 'desc'}}
        self.assertEqual([h['fields']['id'] for h in self.service.request('POST', self.base + '/search', body)['hits']], ['live'])
        self.put('old', {'title': 'common', 'tag': 'same', 'price': 30})
        self.service.request('DELETE', self.base + '/documents/live', expected=202)
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.service.request('POST', self.base + '/search', body)['hits']], ['old'])

    def test_numeric_collapse_filters_and_count_only(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'one', 'title': 'common', 'price': 1},
            {'id': 'float', 'title': 'common', 'price': 1.0},
            {'id': 'two', 'title': 'common', 'price': 2}], 202)
        self.wait()
        result = self.query('common', collapse={'field': 'price'}, extras=[{'op': 'filter', 'field': 'price', 'from': 1}])
        self.assertEqual(len(result['hits']), 2)
        count = self.query('common', collapse={'field': 'price'}, limit=0)
        self.assertEqual(count['hits'], [])
        self.assertIn('uncollapsed_total', count['collapse'])

    def test_collapse_validation(self):
        for option in [None, False, {}, {'field': 'id'}, {'field': 'title'}, {'field': 'missing'},
                       {'field': 'tag', 'max': 0}, {'field': 'tag', 'max': 101},
                       {'field': 'tag', 'max': True}, {'field': 'tag', 'max': 1.5},
                       {'field': 'tag', 'other': 1}]:
            self.service.request('POST', self.base + '/search', {'collapse': option}, 400)


class BatchDelete(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    add_fields = Integration.add_fields
    canonical_schema = Integration.canonical_schema
    seed_internal = Integration.seed_internal

    def remove(self, body):
        return self.service.request('DELETE', self.base + '/documents', body, 202)

    def test_delete_covers_not_yet_imported_documents_for_every_selector(self):
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            for id, selector in [('single', None), ('ids', {'ids': ['ids']}), ('terms', {'field': 'tag', 'terms': ['gone-terms']})]:
                write = self.put(id, {'title': 'queued', 'tag': 'gone-' + id})
                deletion = self.service.request('DELETE', self.base + '/documents/' + id, expected=202) if selector is None else self.remove(selector)
                self.assertGreater(deletion['sequence'], write['sequence'])
            self.assertEqual(self.status()['pending']['operations'], 6)
        self.wait()
        self.assertEqual(self.query()['hits'], [])
        for id in ['single', 'ids', 'terms']:
            self.service.request('GET', self.base + '/documents/' + id, expected=404)
        self.put('single', {'title': 'newer write'}); self.wait()
        self.assertEqual(self.service.request('GET', self.base + '/documents/single')['fields']['title'], 'newer write')

    def test_delete_after_importer_captured_write_survives_running_and_crashed_actor(self):
        project = Path(self.temp.name) / 'projects/demo'
        fixture = str(Path(BINARY).parent / 'index_fixture')
        for crash in [False, True]:
            with self.subTest(crash=crash):
                id = 'crash' if crash else 'running'
                with (project / 'db.import.lock').open('r+b') as writer:
                    fcntl.flock(writer, fcntl.LOCK_EX)
                    with (project / 'publish.lock').open('r+b') as gate:
                        fcntl.flock(gate, fcntl.LOCK_SH)
                        write = self.put(id, {'title': 'captured before delete'})
                        fcntl.flock(writer, fcntl.LOCK_UN)
                        until = time.monotonic() + 10
                        while time.monotonic() < until:
                            native = json.loads(subprocess.check_output([fixture, 'locked', str(project / 'db')]))
                            if native['locked']:break
                            time.sleep(.02)
                        else:self.fail('Importer did not open the writable native database')
                        self.assertLess(int(native['checkpoint']), write['sequence'])
                        # Native open happens after the importer snapshots its SQL batch.
                        # Holding publish.lock prevents that old batch from committing.
                        deletion = self.service.request('DELETE', self.base + '/documents/' + id, expected=202)
                        self.assertGreater(deletion['sequence'], write['sequence'])
                        if crash:
                            coordinator = json.loads((Path(self.temp.name) / 'processes.json').read_text())['coordinator']
                            output = subprocess.check_output(['ps', '-ww', '-axo', 'pid=,ppid=,args='], text=True)
                            actors = [int(parts[0]) for line in output.splitlines()
                                      if len(parts := line.split(None, 2)) == 3 and int(parts[1]) == coordinator
                                      and parts[2].strip() == 'xunsearch2: importer demo/db']
                            self.assertEqual(len(actors), 1, output)
                            os.kill(actors[0], signal.SIGKILL)
                if crash:
                    until = time.monotonic() + 10
                    while time.monotonic() < until:
                        if self.status()['error']:break
                        time.sleep(.03)
                    else:self.fail('Importer failure was not reported')
                    self.assertLess(self.status()['applied'], deletion['sequence'])
                    self.service.request('POST', self.base + '/retry', {}, 202)
                state = self.wait()
                self.assertGreaterEqual(state['applied'], deletion['sequence'])
                self.service.request('GET', self.base + '/documents/' + id, expected=404)
        self.service.stop(); self.service = Service(self.temp.name)
        self.wait()
        self.assertEqual(self.query()['hits'], [])

    def test_committed_delete_does_not_revive_earlier_write_when_sql_ack_is_lost(self):
        project = Path(self.temp.name) / 'projects/demo'
        saved = Path(self.temp.name) / 'before-delete-ack.sqlite3'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            write = self.put('replayed', {'title': 'must not reappear'})
            deletion = self.service.request('DELETE', self.base + '/documents/replayed', expected=202)
            self.assertGreater(deletion['sequence'], write['sequence'])
            with closing(sqlite3.connect(f'file:{project / "metadata.sqlite3"}?mode=ro', uri=True)) as source, closing(sqlite3.connect(saved)) as target:
                source.backup(target)
        self.wait()
        self.service.request('GET', self.base + '/documents/replayed', expected=404)
        self.service.stop()
        # Keep the already committed native delete, but recover SQL with both jobs
        # still pending, exactly as if the completion acknowledgement was lost.
        shutil.copyfile(saved, project / 'metadata.sqlite3')
        for suffix in ['-wal', '-shm']:(project / ('metadata.sqlite3' + suffix)).unlink(missing_ok=True)
        self.service = Service(self.temp.name)
        state = self.wait()
        self.assertGreaterEqual(state['applied'], deletion['sequence'])
        self.service.request('GET', self.base + '/documents/replayed', expected=404)
        self.assertEqual(self.query()['hits'], [])

    def test_ids_are_case_sensitive_deduplicated_and_ordered_with_later_writes(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'Key', 'title': 'upper'}, {'id': 'key', 'title': 'lower'}, {'id': 'keep', 'title': 'keep'}], 202)
        self.wait()
        self.remove({'ids': ['Key', 'missing', 'Key']})
        self.wait()
        self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'key', 'keep'})
        self.remove({'ids': ['key']})
        self.put('key', {'title': 'new version'})
        self.wait()
        self.assertEqual(self.service.request('GET', self.base + '/documents/key')['fields']['title'], 'new version')
        self.remove({'ids': ['missing']}); self.wait()
        self.assertEqual(len(self.query()['hits']), 2)

    def test_literal_field_terms_include_supplements_and_do_not_retokenize(self):
        self.add_fields([{'name': 'labels', 'index_field': True, 'tokenizer': 'split(,)'}])
        self.service.request('POST', self.base + '/documents', [
            {'id': 'a', 'tag': 'Mobile'}, {'id': 'b', 'tag': 'laptop'},
            {'id': 'c', 'tag': 'Mobile'}, {'id': 'extra', '_index': {'tag': {'terms': ['catalog']}}},
            {'id': 'pieces', 'labels': 'red,green'}], 202)
        self.wait()
        self.remove({'field': 'tag', 'terms': ['MOBILE', 'mobile']})
        self.remove({'field': 'tag', 'terms': ['CATALOG']})
        self.remove({'field': 'labels', 'terms': ['red,green', '*']})
        self.wait()
        self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'b', 'pieces'})
        self.remove({'field': 'labels', 'terms': ['red']}); self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['b'])

    def test_joint_archive_and_delta_and_partial_commit_recovery(self):
        self.seed_internal('db_a', [{'id': 'old', 'title': 'archived', 'tag': 'gone'}])
        self.put('live', {'title': 'realtime', 'tag': 'gone'})
        self.put('keep', {'title': 'keep', 'tag': 'keep'})
        self.wait()
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sequence = self.remove({'field': 'tag', 'terms': ['gone']})['sequence']
            self.service.stop()
            with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
                layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0])
            subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'delete', str(project / 'db_a'), 'old'], check=True, capture_output=True)
            (project / 'db.pending').write_text(json.dumps({'delta': layout['delta'], 'sequence': sequence}))
            self.service = Service(self.temp.name, '--importers', '1')
            self.addCleanup(lambda: self.service.stop())
            self.service.request('POST', self.base + '/search', {}, 503)
        self.wait()
        self.assertFalse((project / 'db.pending').exists())
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['keep'])
        for component in ['db', 'db_a']:
            result = subprocess.check_output([str(Path(BINARY).parent / 'index_fixture'), 'read', str(project / component)])
            count = json.loads(result)['documents']
            self.assertEqual(count, 1 if component == 'db' else 0)

    def test_online_rebuild_deletions_target_temporary_index(self):
        self.put('old', {'title': 'online', 'tag': 'gone'})
        self.wait()
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('new', {'title': 'new', 'tag': 'gone'})
        self.put('keep', {'title': 'keep', 'tag': 'keep'})
        self.remove({'field': 'tag', 'terms': ['gone']})
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['old'])
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
        self.wait(mode='normal')
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['keep'])
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.remove({'ids': ['keep']})
        self.service.request('POST', self.base + '/rebuild', {'action': 'cancel'}, 202)
        self.wait(mode='normal')
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['keep'])

    def test_term_deletion_spans_chunks_and_preserves_later_matching_write(self):
        for start in range(0, 1100, 500):
            self.service.request('POST', self.base + '/documents', [
                {'id': str(i), 'title': 'common', 'tag': 'gone'} for i in range(start, min(start + 500, 1100))], 202)
        self.wait()
        self.remove({'field': 'tag', 'terms': ['gone']})
        self.put('after', {'title': 'common', 'tag': 'gone'})
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['after'])

    def test_batched_ids_count_toward_import_document_threshold(self):
        self.service.stop()
        self.service = Service(self.temp.name, '--import-documents', '3', '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        self.service.request('POST', self.base + '/documents', [{'id': i} for i in ['a', 'b', 'c']], 202)
        self.wait()
        before = self.status()['applied']
        self.remove({'ids': ['a', 'a', 'b']})
        time.sleep(1.2)
        state = self.status()
        self.assertEqual(state['pending']['documents'], 2)
        self.assertEqual(state['applied'], before)
        self.assertFalse(state['import_trigger']['eligible'])
        self.remove({'ids': ['c']}); self.wait()
        self.assertEqual(self.query()['hits'], [])

    def test_deletions_before_and_during_archive_publication_are_rebased(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'a', 'tag': 'ids'}, {'id': 'b', 'tag': 'before'},
            {'id': 'c', 'tag': 'after'}, {'id': 'keep', 'tag': 'keep'}], 202)
        self.wait()
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('r+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.service.stop()
            self.service = Service(self.temp.name, '--archive-documents', '4', '--archive-bytes', '0')
            self.remove({'ids': ['a']})
            self.remove({'field': 'tag', 'terms': ['before']})
            with (project / 'publish.lock').open('r+b') as gate:
                fcntl.flock(gate, fcntl.LOCK_SH)
                fcntl.flock(writer, fcntl.LOCK_UN)
                until = time.monotonic() + 10
                while self.status()['mode'] != 'publishing' and time.monotonic() < until:
                    time.sleep(.03)
                self.assertEqual(self.status()['mode'], 'publishing')
                self.remove({'field': 'tag', 'terms': ['after']})
        self.wait(mode='normal')
        self.assertEqual(self.status()['archive']['count'], 1)
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['keep'])

    def test_reset_discards_whole_pending_id_batch(self):
        self.service.request('POST', self.base + '/documents', [{'id': 'a'}, {'id': 'b'}], 202)
        self.wait()
        self.service.stop()
        self.service = Service(self.temp.name, '--import-documents', '1000', '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        self.remove({'ids': ['a', 'a', 'b']})
        self.assertEqual(self.status()['pending']['documents'], 2)
        result = self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.assertEqual(result['discarded'], {'operations': 1, 'documents': 2})
        self.assertEqual(self.query()['hits'], [])

    def test_custom_id_field_and_invalid_selectors_do_not_poison_queue(self):
        self.service.request('PUT', self.base, {'fields': [{'name': 'sku', 'type': 'id'}, {'name': 'text', 'type': 'title'}, {'name': 'price', 'type': 'numeric'}]})
        self.put('AbC', {'text': 'upper'}); self.put('abc', {'text': 'lower'}); self.wait()
        accepted = self.status()['accepted']
        invalid = [{}, [], {'ids': []}, {'ids': [1]}, {'ids': ['']}, {'ids': ['a'] * 501},
                   {'ids': ['a'], 'field': 'sku', 'terms': ['a']}, {'field': 'text', 'terms': []},
                   {'field': 'price', 'terms': ['1']}, {'field': 'unknown', 'terms': ['a']},
                   {'field': 'text', 'terms': ['bad\t']}, {'field': 'text'}, {'terms': ['a']}]
        for body in invalid: self.service.request('DELETE', self.base + '/documents', body, 400)
        self.assertEqual(self.status()['accepted'], accepted)
        self.remove({'field': 'sku', 'terms': ['AbC']}); self.wait()
        self.assertEqual([h['fields']['sku'] for h in self.query()['hits']], ['abc'])
        self.remove({'ids': ['abc']}); self.wait()
        self.assertEqual(self.query()['hits'], [])


class SnippetResults(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query

    def snippets(self, query='', fields=('body',), length=200, **options):
        return self.query(query, snippets={'fields': list(fields), 'length': length}, **options)

    def fragments(self, snippet, original):
        text = snippet['text']
        encoded = text.encode()
        self.assertEqual(original.encode()[snippet['offset']:snippet['offset'] + len(encoded)], encoded)
        self.assertEqual(len(original.encode()[:snippet['offset']].decode()), snippet['char_offset'])
        previous = 0
        result = []
        for match in snippet['matches']:
            self.assertGreater(match['length'], 0)
            self.assertGreater(match['char_length'], 0)
            self.assertGreaterEqual(match['offset'], previous)
            self.assertLessEqual(match['offset'] + match['length'], len(encoded))
            fragment = encoded[match['offset']:match['offset'] + match['length']].decode()
            self.assertEqual(fragment, text[match['char_offset']:match['char_offset'] + match['char_length']])
            result.append(fragment)
            previous = match['offset'] + match['length']
        return result

    def test_mixed_native_words_entities_and_byte_codepoint_ranges(self):
        text = "😀 <p>DON'T & Café</p>\n南京市长江大桥 <XS2_SNIPPET_BEGIN> literal <XS2_SNIPPET_END>\n"
        self.put('mixed', {'body': text}); self.wait()
        hit = self.snippets("don't café 南京")['hits'][0]
        snippet = hit['snippets']['body']
        self.assertEqual(hit['fields']['body'], text)
        self.assertEqual(snippet['text'], text)
        self.assertEqual(self.fragments(snippet, text), ["DON'T", 'Café', '南京'])
        self.assertFalse(snippet['more_before'])
        self.assertFalse(snippet['more_after'])
        self.assertFalse(snippet['matches_truncated'])
        self.assertNotIn('snippets', self.query("don't")['hits'][0])

    def test_context_limit_empty_null_and_unindexed_values(self):
        fields = self.service.request('GET', self.base)['fields'] + [{'name': 'meta'}]
        self.service.request('PUT', self.base, {'fields': fields})
        text = '前缀' * 100 + ' needle 🐈 ' + '后缀' * 100
        self.put('context', {'body': text, 'meta': 'needle in unindexed metadata'})
        self.put('null', {'body': None, '_index': {'body': {'terms': ['needle']}}})
        self.put('empty', {'body': '', '_index': {'body': {'terms': ['needle']}}}); self.wait()
        hits = {h['fields']['id']: h for h in self.snippets('needle', fields=('body', 'meta'), length=20)['hits']}
        snippet = hits['context']['snippets']['body']
        self.assertEqual(len(snippet['text']), 20)
        self.assertEqual(self.fragments(snippet, text), ['needle'])
        self.assertTrue(snippet['more_before'] and snippet['more_after'])
        self.assertGreater(snippet['offset'], snippet['char_offset'])
        self.assertEqual(hits['context']['snippets']['meta']['matches'], [])
        self.assertEqual(hits['null']['snippets'], {})
        self.assertEqual(hits['empty']['snippets']['body']['text'], '')
        self.assertEqual(hits['empty']['snippets']['body']['matches'], [])
        plain = self.snippets(length=3)['hits']
        context = next(h for h in plain if h['fields']['id'] == 'context')['snippets']['body']
        self.assertEqual(context['text'], text[:3])
        self.assertEqual(context['matches'], [])
        self.assertFalse(context['more_before'])

    def test_synonym_targets_field_scope_filters_and_negation(self):
        self.put('one', {'title': 'handset', 'body': 'handset forbidden filterword', 'tag': 'filterword'})
        self.wait()
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['handset']}}, 202); self.wait()
        hit = self.snippets('title:phone', fields=('title', 'body', 'tag'),
                            extras=[{'op': 'filter', 'field': 'tag', 'term': 'filterword'}])['hits'][0]
        self.assertEqual(self.fragments(hit['snippets']['title'], 'handset'), ['handset'])
        self.assertEqual(hit['snippets']['body']['matches'], [])
        self.assertEqual(hit['snippets']['tag']['matches'], [])
        negative = self.snippets('handset OR (other NOT forbidden)')['hits'][0]['snippets']['body']
        self.assertEqual(self.fragments(negative, hit['fields']['body']), ['handset'])
        self.assertEqual(self.snippets('title:phone', synonyms=False)['hits'], [])
        count = self.snippets('phone', limit=0)
        self.assertEqual(count['hits'], [])

    def test_custom_tokenizer_ranges_and_primary_id_preserve_case(self):
        fields = [{'name': 'sku', 'type': 'id'}] + [
            {'name': name, 'tokenizer': tokenizer, 'index': True, 'index_field': True}
            for name, tokenizer in [('whole', 'full'), ('parts', 'split(xy)'),
                                    ('chunks', 'xlen(2)'), ('steps', 'xstep(2,2)'), ('manual', 'none')]]
        self.service.request('PUT', self.base, {'fields': fields})
        self.put('AbC', {'whole': 'MiXeD Value', 'parts': 'bxyx', 'chunks': '甲😀乙🙂',
                         'steps': '甲😀乙🙂', 'manual': 'supply',
                         '_index': {'manual': {'terms': ['supply']}}})
        wide_id = 'Ⱥ' * 90
        self.put(wide_id, {}); self.wait()
        cases = [('whole:"MiXeD Value"', 'whole', 'MiXeD Value'), ('parts:x', 'parts', 'x'),
                 ('chunks:"甲😀"', 'chunks', '甲😀'), ('steps:"甲😀"', 'steps', '甲😀'),
                 ('sku:AbC', 'sku', 'AbC')]
        for query, name, expected in cases:
            with self.subTest(query=query):
                hit = self.snippets(query, fields=(name,))['hits'][0]
                self.assertEqual(self.fragments(hit['snippets'][name], hit['fields'][name]), [expected])
        supplied = self.snippets('supply', fields=('manual',))['hits'][0]
        self.assertEqual(supplied['snippets']['manual']['matches'], [])
        wide = self.snippets('sku:' + wide_id, fields=('sku',))['hits'][0]
        self.assertEqual(self.fragments(wide['snippets']['sku'], wide_id), [wide_id])
        self.assertEqual(self.snippets('sku:abc', fields=('sku',))['hits'], [])

    def test_current_dictionary_remains_consistent_through_pending_and_rebuild(self):
        self.service.request('PUT', self.base + '/dictionary', {'text': '星际蓝鲸号 1000000 nz\n'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.put('old', {'body': '开始 星际蓝鲸号 结束'}); self.wait()
        def verify(word, expected_id):
            hit = self.snippets(word)['hits'][0]
            self.assertEqual(hit['fields']['id'], expected_id)
            self.assertEqual(self.fragments(hit['snippets']['body'], hit['fields']['body']), [word])
        verify('星际蓝鲸号', 'old')
        self.service.request('PUT', self.base + '/dictionary', {'text': '量子云雀号 1000000 nz\n'})
        verify('星际蓝鲸号', 'old')
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('new', {'body': '开始 量子云雀号 结束'}); self.wait(mode='rebuilding')
        verify('星际蓝鲸号', 'old')
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202); self.wait(mode='normal')
        verify('量子云雀号', 'new')
        self.assertEqual(self.snippets('星际蓝鲸号')['hits'], [])

    def test_match_budget_and_response_budget_do_not_poison_queries(self):
        text = 'needle ' * 600
        self.put('many', {'body': text}); self.wait()
        snippet = self.snippets('needle', length=4096)['hits'][0]['snippets']['body']
        self.assertEqual(len(snippet['text']), 4096)
        self.assertEqual(len(self.fragments(snippet, text)), 512)
        self.assertTrue(snippet['matches_truncated'])
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        body = 'a ' * 2048
        self.service.request('POST', self.base + '/documents',
                             [{'id': str(i), 'title': body, 'body': body} for i in range(100)], 202); self.wait()
        result = self.service.request('POST', self.base + '/search',
                                      {'query': 'a', 'limit': 100, 'snippets': {'fields': ['title', 'body'], 'length': 4096}}, 413)
        self.assertEqual(result['error']['code'], 'result_too_large')
        self.assertEqual(len(self.snippets('a', fields=('body',), length=20, limit=1)['hits']), 1)

    def test_source_and_query_term_budgets(self):
        documents = [{'id': str(i), 'title': 'alpha', 'body': 'z' * 220000} for i in range(20)]
        for start in range(0, 20, 4):self.service.request('POST', self.base + '/documents', documents[start:start+4], 202)
        self.wait()
        result = self.service.request('POST', self.base + '/search',
                                      {'query': 'alpha', 'limit': 100, 'snippets': {'fields': ['body']}}, 413)
        self.assertEqual(result['error']['code'], 'snippet_budget_exceeded')
        self.assertEqual(len(self.snippets('alpha', limit=1)['hits']), 1)
        until = time.monotonic() + 15
        counts = []
        while time.monotonic() < until:
            counts = self.service.request('POST', self.base + '/hot', {})['items']
            if counts:break
            time.sleep(.05)
        self.assertEqual(counts, [{'text': 'alpha', 'count': 1}])
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.put('synonyms', {'title': 'token0000'}); self.wait()
        synonyms = {f'alias{group}': [f'token{i:04}' for i in range(group * 128, (group + 1) * 128)]
                    for group in range(32)}
        self.service.request('POST', self.base + '/synonyms', {'synonyms': synonyms}, 202); self.wait()
        expanded = ' OR '.join(synonyms)
        result = self.service.request('POST', self.base + '/search',
                                      {'query': expanded, 'snippets': {'fields': ['title']}}, 413)
        self.assertEqual(result['error']['code'], 'snippet_budget_exceeded')
        self.assertEqual(len(self.query(expanded)['hits']), 1)

    def test_default_word_limits_do_not_borrow_literal_terms_from_other_fields(self):
        fields = self.service.request('GET', self.base)['fields']
        next(f for f in fields if f['name'] == 'body')['index_field'] = True
        fields.append({'name': 'keyword', 'tokenizer': 'full', 'index': True, 'index_field': True})
        self.service.request('PUT', self.base, {'fields': fields})
        word = 'q' * 100
        self.put('literal', {'title': 'alpha', 'body': word, 'keyword': word}); self.wait()
        self.assertEqual(self.query(extras=[{'op': 'filter', 'field': 'body', 'term': word}])['hits'], [])
        hit = self.snippets(word, fields=('body', 'keyword'))['hits'][0]
        self.assertEqual(hit['snippets']['body']['matches'], [])
        self.assertEqual(self.fragments(hit['snippets']['keyword'], word), [word])

    def test_zero_weight_without_index_positions_and_overlapping_chinese_matches(self):
        fields = self.service.request('GET', self.base)['fields']
        body = next(field for field in fields if field['name'] == 'body')
        body.update(index_field=True, index_pos=False, weight=0)
        self.service.request('PUT', self.base, {'fields': fields})
        text = '南京市长江大桥 alpha alpha'
        self.put('boolean', {'body': text}); self.wait()
        hit = self.snippets('body:alpha')['hits'][0]
        self.assertEqual(hit['weight'], 0)
        self.assertEqual(self.fragments(hit['snippets']['body'], text), ['alpha', 'alpha'])
        crossing = self.snippets('body:南京 OR body:南京市 OR body:市长')['hits'][0]
        self.assertEqual(self.fragments(crossing['snippets']['body'], text), ['南京市长'])
        self.service.request('POST', self.base + '/search',
                             {'query': 'body:"alpha alpha"', 'snippets': {'fields': ['body']}}, 400)

    def test_last_slot_prefix_does_not_leak_into_shorter_field_prefix(self):
        fields = [{'name': 'id', 'type': 'id'}] + [
            {'name': f'f{i}', 'index_field': True} for i in range(1, 256)]
        self.service.request('PUT', self.base, {'fields': fields})
        self.put('last', {'f15': 'NEEDLE', 'f255': 'NEEDLE'}); self.wait()
        for selected, other in [('f255', 'f15'), ('f15', 'f255')]:
            hit = self.snippets(selected + ':needle', fields=(selected, other))['hits'][0]
            self.assertEqual(self.fragments(hit['snippets'][selected], 'NEEDLE'), ['NEEDLE'])
            self.assertEqual(hit['snippets'][other]['matches'], [])

    def test_combined_geo_facets_collapse_diagnostics_and_scores_are_unchanged(self):
        fields = self.service.request('GET', self.base)['fields'] + [
            {'name': 'lat', 'type': 'numeric'}, {'name': 'lon', 'type': 'numeric'}]
        self.service.request('PUT', self.base, {'fields': fields})
        self.service.request('POST', self.base + '/documents', [
            {'id': 'far', 'title': 'alpha', 'body': 'prefix alpha', 'lat': 0, 'lon': 2, 'tag': 'G'},
            {'id': 'near', 'title': 'alpha alpha alpha', 'body': 'alpha', 'lat': 0, 'lon': 1, 'tag': 'G'},
            {'id': 'other', 'title': 'alpha', 'body': 'alpha beta', 'lat': 1, 'lon': 1, 'tag': 'H'}], 202)
        self.wait()
        options = {'sort': {'geo': {'latitude': 'lat', 'longitude': 'lon',
                                    'origin': {'latitude': 0, 'longitude': 0}}},
                   'collapse': {'field': 'tag'}, 'facets': {'fields': ['tag'], 'exact': True},
                   'diagnostics': 1, 'match_info': True}
        plain = self.query('alpha', **options)
        enhanced = self.snippets('alpha', fields=('title', 'body'), **options)
        for hit in enhanced['hits']:
            summaries = hit.pop('snippets')
            for name, snippet in summaries.items():
                self.assertTrue(self.fragments(snippet, hit['fields'][name]))
                self.assertTrue(all(x.lower() == 'alpha' for x in self.fragments(snippet, hit['fields'][name])))
        # Processing time differs per request; all search semantics must match.
        for response in [plain, enhanced]:
            self.assertIsInstance(response['elapsed_ms'], (int, float))
            self.assertGreaterEqual(response.pop('elapsed_ms'), 0)
        self.assertEqual(enhanced, plain)
        self.assertEqual([h['fields']['id'] for h in plain['hits']], ['near', 'other'])
        self.assertEqual(plain['facets']['checked'], 3)

    def test_validation_and_concurrent_field_scope_length_isolation(self):
        for option in [None, False, {}, {'fields': []}, {'fields': 'body'}, {'fields': ['body', 'body']},
                       {'fields': ['unknown']}, {'fields': ['price']}, {'fields': [1]},
                       {'fields': ['body'], 'length': 0}, {'fields': ['body'], 'length': 4097},
                       {'fields': ['body'], 'length': True}, {'fields': ['body'], 'format': 'html'}]:
            with self.subTest(option=option):self.service.request('POST', self.base + '/search', {'snippets': option}, 400)
        self.put('alpha', {'title': 'alpha', 'body': 'alpha beta'})
        self.put('beta', {'title': 'beta', 'body': 'alpha beta'}); self.wait()
        def run(i):
            word = 'alpha' if i % 2 else 'beta'
            scoped = i % 3 == 0
            length = 2 if i % 4 == 0 else 20
            hits = self.snippets(('title:' if scoped else '') + word, fields=('title', 'body'), length=length)['hits']
            self.assertEqual({h['fields']['id'] for h in hits}, {word} if scoped else {'alpha', 'beta'})
            for hit in hits:
                for field, snippet in hit['snippets'].items():
                    self.assertLessEqual(len(snippet['text']), length)
                    self.fragments(snippet, hit['fields'][field])
                if scoped:self.assertEqual(hit['snippets']['body']['matches'], [])
                else:self.assertTrue(hit['snippets']['body']['matches'])
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:list(pool.map(run, range(32)))


class GeographicSorting(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query

    def configure(self):
        fields = [
            {'name': 'id', 'type': 'id'}, {'name': 'title', 'type': 'title'},
            {'name': 'lat', 'type': 'numeric'}, {'name': 'lon', 'type': 'numeric'},
            {'name': 'rank', 'type': 'numeric'},
            {'name': 'group', 'sortable': True}]
        self.service.request('PUT', self.base, {'fields': fields})

    def geo(self, latitude=0, longitude=0, order='asc'):
        return {'geo': {'latitude': 'lat', 'longitude': 'lon',
                        'origin': {'latitude': latitude, 'longitude': longitude}}, 'order': order}

    def test_spherical_distances_mixed_order_and_missing_points_last(self):
        self.configure()
        documents = [
            {'id': 'center', 'lat': 0, 'lon': 0, 'rank': 0},
            {'id': 'east', 'lat': 0, 'lon': 1, 'rank': 1},
            {'id': 'east-tie', 'lat': 0, 'lon': 1, 'rank': 2},
            {'id': 'north', 'lat': 1, 'lon': 0, 'rank': 3},
            {'id': 'invalid-lat', 'lat': 91, 'lon': 0, 'rank': 4},
            {'id': 'invalid-lon', 'lat': 0, 'lon': 181, 'rank': 5},
            {'id': 'missing', 'rank': 6}, {'id': 'null', 'lat': None, 'lon': 0, 'rank': 7}]
        self.service.request('POST', self.base + '/documents', documents, 202); self.wait()
        result = self.query(sort=[self.geo(), {'field': 'rank'}])
        self.assertEqual([h['fields']['id'] for h in result['hits']], [d['id'] for d in documents])
        self.assertEqual(result['geo'], {**self.geo()['geo'], 'unit': 'm'})
        self.assertAlmostEqual(result['hits'][0]['distance'], 0)
        for hit in result['hits'][1:4]:self.assertTrue(110000 < hit['distance'] < 112000)
        for hit in result['hits'][4:]:self.assertNotIn('distance', hit)
        descending = self.query(sort=[self.geo(order='desc'), {'field': 'rank'}])
        self.assertEqual([h['fields']['id'] for h in descending['hits']], ['east', 'east-tie', 'north', 'center', 'invalid-lat', 'invalid-lon', 'missing', 'null'])
        page = self.query(sort=[self.geo(), {'field': 'rank'}], offset=1, limit=2)
        self.assertEqual([h['fields']['id'] for h in page['hits']], ['east', 'east-tie'])
        plain = self.query(sort={'field': 'rank'})
        self.assertNotIn('geo', plain)
        self.assertTrue(all('distance' not in h for h in plain['hits']))
        count = self.query(sort=self.geo(), limit=0)
        self.assertEqual(count['hits'], [])
        self.assertEqual(count['geo']['unit'], 'm')

    def test_dateline_poles_and_antipodes_are_finite(self):
        self.configure()
        self.service.request('POST', self.base + '/documents', [
            {'id': 'date-east', 'lat': 0, 'lon': 180},
            {'id': 'date-west', 'lat': 0, 'lon': -180},
            {'id': 'near-date', 'lat': 0, 'lon': -179.9},
            {'id': 'zero', 'lat': 0, 'lon': 0},
            {'id': 'pole', 'lat': 90, 'lon': -140},
            {'id': 'near-pole', 'lat': 89.9, 'lon': 140}], 202); self.wait()
        hits = {h['fields']['id']: h for h in self.query(sort=self.geo(0, 180))['hits']}
        for key in ['date-east', 'date-west']:self.assertLess(hits[key]['distance'], .00001)
        self.assertTrue(10000 < hits['near-date']['distance'] < 12000)
        self.assertTrue(20000000 < hits['zero']['distance'] < 20100000)
        polar = self.query(sort=self.geo(90, 0))['hits']
        self.assertEqual(polar[0]['fields']['id'], 'pole')
        self.assertLess(polar[0]['distance'], .00001)
        self.assertEqual(polar[1]['fields']['id'], 'near-pole')
        self.assertTrue(10000 < polar[1]['distance'] < 12000)

    def test_relevance_first_and_field_first_compose_with_distance(self):
        self.configure()
        self.put('near', {'title': 'alpha', 'lat': 0, 'lon': 0, 'rank': 1})
        self.put('far', {'title': 'alpha alpha alpha alpha alpha', 'lat': 0, 'lon': 10, 'rank': 0})
        self.wait()
        relevant = self.query('alpha')['hits'][0]['fields']['id']
        self.assertEqual(relevant, 'far')
        self.assertEqual(self.query('alpha', sort=self.geo())['hits'][0]['fields']['id'], 'near')
        self.assertEqual(self.query('alpha', sort=self.geo(), sort_mode='relevance')['hits'][0]['fields']['id'], relevant)
        ordered = self.query('alpha', sort=[{'field': 'rank'}, self.geo()])
        self.assertEqual([h['fields']['id'] for h in ordered['hits']], ['far', 'near'])

    def test_rebuild_archive_updates_filters_collapse_and_facets(self):
        self.configure()
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('archived', {'title': 'point', 'lat': 0, 'lon': 2, 'group': 'same'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
        self.wait(mode='normal')
        self.assertTrue((Path(self.temp.name) / 'projects/demo/db_a/iamglass').exists())
        self.put('archived', {'title': 'point', 'lat': 0, 'lon': 1, 'group': 'same'})
        self.put('live', {'title': 'point', 'lat': 0, 'lon': 0, 'group': 'same'}); self.wait()
        result = self.query('point', sort=self.geo(), collapse={'field': 'group'}, facets={'fields': ['group'], 'exact': True})
        self.assertEqual([h['fields']['id'] for h in result['hits']], ['live'])
        self.assertEqual(result['facets']['fields']['group']['items'], [{'value': 'same', 'count': 2}])
        self.assertEqual(result['facets']['checked'], 2)
        self.service.request('DELETE', self.base + '/documents/live', {}, 202); self.wait()
        remaining = self.query(sort=self.geo(), extras=[{'op': 'filter', 'field': 'lon', 'from': -1, 'to': 1}])['hits']
        self.assertEqual([h['fields']['id'] for h in remaining], ['archived'])
        self.assertTrue(110000 < remaining[0]['distance'] < 112000)

    def test_validation_rejects_invalid_fields_origins_and_ambiguous_sort(self):
        self.configure()
        bad = [
            {}, {'geo': {}}, {'geo': self.geo()['geo'], 'field': 'rank'},
            {'geo': {**self.geo()['geo'], 'latitude': 'title'}},
            {'geo': {**self.geo()['geo'], 'longitude': 'lat'}},
            {'geo': {**self.geo()['geo'], 'latitude': 'missing'}},
            {'geo': {**self.geo()['geo'], 'origin': {'latitude': 91, 'longitude': 0}}},
            {'geo': {**self.geo()['geo'], 'origin': {'latitude': 0, 'longitude': 181}}},
            {'geo': {**self.geo()['geo'], 'origin': {'latitude': True, 'longitude': 0}}},
            {'geo': {**self.geo()['geo'], 'origin': {'latitude': '0', 'longitude': 0}}},
            {'geo': {**self.geo()['geo'], 'origin': {'latitude': None, 'longitude': 0}}},
            {'geo': {**self.geo()['geo'], 'origin': {'latitude': 0}}},
            {'geo': {**self.geo()['geo'], 'extra': True}},
            {**self.geo(), 'order': 'invalid'}, [self.geo(), self.geo(1, 1)]]
        for option in bad:
            with self.subTest(option=option):self.service.request('POST', self.base + '/search', {'sort': option}, 400)
        fields = self.service.request('GET', self.base)['fields']
        next(f for f in fields if f['name'] == 'lat')['sortable'] = False
        self.service.request('PUT', self.base, {'fields': fields})
        self.service.request('POST', self.base + '/search', {'sort': self.geo()}, 400)
        self.assertEqual(self.status()['error'], '')

    def test_last_numeric_slots_do_not_allocate_extra_business_fields(self):
        fields = [{'name': 'id', 'type': 'id'}] + [{'name': f'f{i}'} for i in range(253)] + [
            {'name': 'lat', 'type': 'numeric'}, {'name': 'lon', 'type': 'numeric'}]
        self.service.request('PUT', self.base, {'fields': fields})
        before = self.service.request('GET', self.base)['fields']
        self.assertEqual([f['vno'] for f in before[-2:]], [254, 255])
        self.put('last', {'lat': 0, 'lon': 1}); self.wait()
        hit = self.query(sort=self.geo())['hits'][0]
        self.assertEqual(hit['fields']['id'], 'last')
        self.assertEqual(hit['fields']['lon'], 1)
        self.assertTrue(110000 < hit['distance'] < 112000)
        self.assertEqual(self.service.request('GET', self.base)['fields'], before)

    def test_concurrent_origins_and_directions_are_isolated(self):
        self.configure()
        self.service.request('POST', self.base + '/documents', [
            {'id': str(i), 'lat': 0, 'lon': i} for i in range(3)], 202); self.wait()
        def query(i):
            longitude = 0 if i % 2 else 3
            direction = 'desc' if i % 3 else 'asc'
            hits = self.query(sort=self.geo(0, longitude, direction))['hits']
            expected = ['0', '1', '2'] if longitude == 0 else ['2', '1', '0']
            if direction == 'desc':expected.reverse()
            self.assertEqual([h['fields']['id'] for h in hits], expected)
            self.assertTrue(all(0 <= h['distance'] < 400000 for h in hits))
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:list(pool.map(query, range(32)))


class QueryDeadlines(unittest.TestCase):
    def start(self, timeout=300, grace=1000, drain=1500, threads=2):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-deadlines-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.service = Service(self.root, '--workers', '1', '--query-threads', str(threads),
                               '--query-timeout-ms', str(timeout), '--query-cancel-grace-ms', str(grace),
                               '--worker-drain-ms', str(drain), '--import-idle-ms', '0',
                               '--archive-documents', '0', '--archive-bytes', '0')
        self.addCleanup(lambda: self.service.stop())
        for project in ['demo', 'healthy']:
            base = '/api/v1/projects/' + project
            self.service.request('PUT', base, {'fields': FIELDS}, 201)
            self.service.request('POST', base + '/documents', {'id': 'one', 'title': 'alpha'}, 202)
            until = time.monotonic() + 10
            while time.monotonic() < until:
                state = self.service.request('GET', base + '/status')
                if state['applied'] >= state['accepted']:break
                time.sleep(.03)
        self.old = self.registry()['workers'][0]

    def registry(self):return json.loads((self.root / 'processes.json').read_text())

    def wait_state(self, predicate, timeout=5):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            state = self.registry()
            if predicate(state):return state
            time.sleep(.02)
        self.fail('Worker state did not settle: ' + str(self.registry()) + '\n' + (self.root / 'server.log').read_text()[-3000:])

    def connection(self):return http.client.HTTPConnection('127.0.0.1', self.service.port, timeout=5)

    def search(self, project='demo', connection=None):
        owned = connection is None
        connection = connection or self.connection()
        try:
            connection.request('POST', '/api/v1/projects/' + project + '/search', json.dumps({'query': 'alpha'}), {'Content-Type': 'application/json'})
            response = connection.getresponse()
            return response.status, json.loads(response.read()), dict(response.getheaders())
        finally:
            if owned:connection.close()

    def lock(self, project='demo'):
        lock = (self.root / 'projects' / project / 'publish.lock').open('r+b')
        fcntl.flock(lock, fcntl.LOCK_EX)
        return lock

    def test_request_and_queued_timeouts_return_once_without_worker_restart(self):
        self.start(timeout=300, grace=1500, threads=1)
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            with self.lock():
                first = pool.submit(self.search)
                time.sleep(.05)
                second = pool.submit(self.search, 'healthy')
                for future in [first, second]:
                    status, body, headers = future.result(timeout=3)
                    self.assertEqual(status, 504)
                    self.assertEqual(body['error']['code'], 'query_timeout')
                    self.assertEqual(int(headers['X-Xunsearch-Worker']), self.old)
        time.sleep(.2)
        status, result, headers = self.search('healthy')
        self.assertEqual(status, 200); self.assertEqual([h['fields']['id'] for h in result['hits']], ['one'])
        self.assertEqual(int(headers['X-Xunsearch-Worker']), self.old)
        self.assertEqual(self.registry()['draining_workers'], [])
        self.assertNotIn('HTTP worker retiring;', (self.root / 'server.log').read_text())

    def test_manual_retirement_rejects_keepalive_and_drains_admitted_request(self):
        self.start(timeout=3000, drain=2000)
        keepalive = self.connection(); self.addCleanup(keepalive.close)
        self.assertEqual(int(self.search('healthy', keepalive)[2]['X-Xunsearch-Worker']), self.old)
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            with self.lock():
                admitted = pool.submit(self.search)
                time.sleep(.1)
                os.kill(self.old, signal.SIGUSR1)
                state = self.wait_state(lambda s: self.old in s['draining_workers'] and len(s['workers']) == 1 and s['workers'][0] != self.old)
                status, rejected, headers = self.search('healthy', keepalive)
                self.assertEqual(status, 503); self.assertEqual(headers.get('Connection'), 'close')
                self.assertEqual(rejected['error']['code'], 'server_busy')
                self.assertIn('draining', rejected['error']['message'])
                self.assertEqual(int(headers['X-Xunsearch-Worker']), self.old)
                self.assertEqual(int(self.search('healthy')[2]['X-Xunsearch-Worker']), state['workers'][0])
            status, result, headers = admitted.result(timeout=3)
            self.assertEqual(status, 200); self.assertTrue(result['hits'])
            self.assertEqual(headers.get('Connection'), 'close')
        self.wait_state(lambda s: self.old not in s['draining_workers'])
        self.assertNotIn('deadline expired; killing', (self.root / 'server.log').read_text())

    def test_persistent_timeout_replaces_worker_then_forces_old_process(self):
        self.start(timeout=200, grace=150, drain=700)
        coordinator = self.registry()['coordinator']
        with self.lock():
            status, result, _ = self.search()
            self.assertEqual(status, 504)
            state = self.wait_state(lambda s: self.old in s['draining_workers'] and len(s['workers']) == 1 and s['workers'][0] != self.old)
            started = time.monotonic()
            connection = self.connection(); self.addCleanup(connection.close)
            until = time.monotonic() + 3
            while time.monotonic() < until:
                status, _, headers = self.search('healthy', connection)
                if status == 200:break
                self.assertEqual(status, 503)
                time.sleep(.02)
            self.assertEqual(status, 200)
            self.assertEqual(int(headers['X-Xunsearch-Worker']), state['workers'][0])
            connection.request('PUT', '/api/v1/projects/healthy/documents/during',
                               json.dumps({'title': 'alpha'}), {'Content-Type': 'application/json'})
            accepted = connection.getresponse(); accepted.read()
            self.assertEqual(accepted.status, 202)
            self.wait_state(lambda s: self.old not in s['draining_workers'])
            self.assertLess(time.monotonic() - started, 3)
        self.assertEqual(self.registry()['coordinator'], coordinator)
        self.assertIn('deadline expired; killing', (self.root / 'server.log').read_text())
        self.assertEqual(self.search()[0], 200)
        until = time.monotonic() + 10
        while time.monotonic() < until:
            state = self.service.request('GET', '/api/v1/projects/healthy/status')
            if state['accepted'] == state['applied']:break
            time.sleep(.03)
        self.assertEqual({h['fields']['id'] for h in self.search('healthy')[1]['hits']}, {'one', 'during'})

    def test_retired_worker_can_finish_before_forced_deadline(self):
        self.start(timeout=200, grace=150, drain=2000)
        with self.lock():
            self.assertEqual(self.search()[0], 504)
            self.wait_state(lambda s: self.old in s['draining_workers'] and len(s['workers']) == 1 and s['workers'][0] != self.old)
        self.wait_state(lambda s: self.old not in s['draining_workers'])
        self.assertNotIn('deadline expired; killing', (self.root / 'server.log').read_text())
        self.assertEqual(self.search()[0], 200)

    def test_repeated_stalls_keep_worker_process_count_bounded(self):
        self.start(timeout=200, grace=100, drain=2500, threads=1)
        with self.lock():
            self.assertEqual(self.search()[0], 504)
            self.wait_state(lambda s: self.old in s['draining_workers'] and len(s['workers']) == 1 and s['workers'][0] != self.old)
            until = time.monotonic() + 3
            while time.monotonic() < until:
                status, _, _ = self.search()
                if status != 503:break
                time.sleep(.05)
            self.assertEqual(status, 504)
            until = time.monotonic() + .7
            while time.monotonic() < until:
                state = self.registry()
                self.assertLessEqual(len(state['workers']) + len(state['draining_workers']), 2)
                self.assertEqual(state['draining_workers'], [self.old])
                time.sleep(.03)
        self.wait_state(lambda s: not s['draining_workers'])
        self.assertEqual(self.search()[0], 200)

    def test_native_block_and_stopped_worker_release_reader_lock_on_forced_exit(self):
        self.start(timeout=300, grace=200, drain=700)
        base = '/api/v1/projects/demo'
        until = time.monotonic() + 10
        while time.monotonic() < until:
            state = self.service.request('GET', base + '/candidates/status')
            if state['ready'] and state['job'] is None and not state.get('full_pending') and not state.get('incremental_pending'):break
            time.sleep(.05)
        else:self.fail('Background candidate job did not settle')
        project = self.root / 'projects/demo'
        marker = project / 'db/postlist.glass'; original = marker.with_name('postlist-saved')
        marker.rename(original); os.mkfifo(marker, 0o600)
        try:
            self.assertEqual(self.search()[0], 504)
            reader = next(project.glob('reader.db.g*.lock'))
            with reader.open('r+b') as lock:
                with self.assertRaises(BlockingIOError):fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                self.wait_state(lambda s: self.old in s['draining_workers'] and len(s['workers']) == 1 and s['workers'][0] != self.old)
                os.kill(self.old, signal.SIGSTOP)
                self.wait_state(lambda s: self.old not in s['draining_workers'])
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            marker.unlink(); original.rename(marker)
        self.assertEqual(self.search()[0], 200)
        self.assertIn('deadline expired; killing', (self.root / 'server.log').read_text())

    def test_slow_output_finishes_before_retired_worker_exits(self):
        self.start(timeout=5000, drain=3000)
        documents = [{'id': str(i), 'title': 'alpha', 'body': 'x' * 40000} for i in range(20)]
        self.service.request('POST', '/api/v1/projects/healthy/documents', documents, 202)
        until = time.monotonic() + 10
        while time.monotonic() < until:
            state = self.service.request('GET', '/api/v1/projects/healthy/status')
            if state['accepted'] == state['applied']:break
            time.sleep(.03)
        connection = self.connection(); self.addCleanup(connection.close)
        connection.connect(); connection.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32768)
        connection.request('POST', '/api/v1/projects/healthy/search', json.dumps({'query': 'alpha', 'limit': 100}), {'Content-Type': 'application/json'})
        response = connection.getresponse(); self.assertEqual(response.status, 200)
        first = response.read(1)
        os.kill(self.old, signal.SIGUSR1)
        self.wait_state(lambda s: self.old in s['draining_workers'] and len(s['workers']) == 1 and s['workers'][0] != self.old)
        data = json.loads(first + response.read())
        self.assertEqual(len(data['hits']), 21)
        self.wait_state(lambda s: self.old not in s['draining_workers'])
        self.assertNotIn('deadline expired; killing', (self.root / 'server.log').read_text())

    def test_disabled_query_deadline_and_default_drain_parameter(self):
        self.start(timeout=0)
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            with self.lock():
                future = pool.submit(self.search)
                time.sleep(.4)
                self.assertFalse(future.done())
            self.assertEqual(future.result(timeout=3)[0], 200)
        self.assertEqual(self.registry()['workers'], [self.old])
        help = subprocess.check_output([BINARY, '--help'], text=True)
        self.assertIn('默认 60000 ms；范围 1..600000', help)
        self.assertEqual(subprocess.check_output([BINARY, '-h'], text=True), help)
        self.assertIn('--worker-drain-ms', help)


class QueryScoring(unittest.TestCase):
    base = '/api/v1/projects/demo'
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-scoring-')
        self.addCleanup(self.temp.cleanup)
        self.service = Service(self.temp.name, '--import-idle-ms', '0', '--archive-documents', '0', '--archive-bytes', '0')
        self.addCleanup(lambda: self.service.stop())
        fields = json.loads(json.dumps(FIELDS)); fields[2]['index_field'] = True
        self.service.request('PUT', self.base, {'fields': fields}, 201)
        for id, title, body, tag, price in [('a', 'alpha', 'beta', 'A B', 1), ('b', 'alpha', 'gamma', 'C D', 2), ('c', 'beta', 'gamma', 'A B', 3)]:
            self.put(id, {'title': title, 'body': body, 'tag': tag, 'price': price})
        self.wait()

    def ids(self, query='', **options):return {h['fields']['id'] for h in self.query(query, **options)['hits']}

    def test_extras_order_and_global_filters(self):
        f = {'op': 'filter', 'field': 'price', 'to': 2}
        more = {'op': 'or', 'term': 'beta'}
        bonus = {'op': 'maybe', 'term': 'gamma'}
        self.assertEqual(self.ids('alpha', extras=[f, more]), {'a', 'b'})
        self.assertEqual(self.ids('alpha', extras=[more, {'term': 'GAMMA'}]), {'b', 'c'})
        self.assertEqual(self.ids(extras=[f, more]), {'a'})
        self.assertEqual(self.ids(extras=[bonus]), {'a', 'b', 'c'})
        self.assertEqual(self.query('alpha', extras=[bonus, f, more])['hits'],
                         self.query('alpha', extras=[more, f, bonus])['hits'])

    def test_extras_priority_and_brand_group(self):
        for brand in ['华为', '苹果', '三星', '小米']:
            self.put(brand, {'title': '手机', 'tag': brand})
        self.wait()
        brands = {'query': 'tag:华为 OR tag:苹果 OR tag:三星', 'field': 'missing', 'term': []}
        self.assertEqual(self.ids('手机', extras=[brands]), {'华为', '苹果', '三星'})
        self.assertEqual(self.ids('手机', extras=[dict(brands, op='filter', value=0, to=None)]),
                         {'华为', '苹果', '三星'})
        f = {'op': 'filter', 'field': 'price', 'value': 1, 'term': [], 'weight': 'ignored'}
        self.assertEqual(self.ids(extras=[f]), {'a'})
        self.assertEqual(self.ids(extras=[dict(f, **{'from': 2})]), {'b', 'c'})
        self.assertEqual(self.ids(extras=[{'term': 'alpha', 'value': 1, 'to': None}]), {'a', 'b'})

    def test_extras_score_and_membership(self):
        def scores(**options):
            return {h['fields']['id']: h['weight'] for h in self.query('alpha', **options)['hits']}
        original = scores()
        term = {'field': 'body', 'term': 'beta'}
        self.assertEqual(scores(extras=[dict(term, op='filter', weight=8)]), {'a': original['a']})
        self.assertEqual(scores(extras=[dict(term, weight=0)]), {'a': original['a']})
        self.assertGreater(scores(extras=[term])['a'], original['a'])
        bonus = dict(term, op='maybe', weight=10)
        boosted = scores(extras=[bonus])
        self.assertEqual(set(boosted), {'a', 'b'})
        self.assertEqual(boosted['b'], original['b'])
        self.assertGreater(boosted['a'], scores(extras=[term])['a'])
        self.assertGreater(scores(extras=[bonus, bonus])['a'], boosted['a'])


    def test_maybe_rejects_direct_terms_on_zero_weight_fields(self):
        tag = {'field': 'tag', 'term': 'A B'}
        for item in [dict(tag, op='maybe'), dict(tag, op='maybe', weight=100),
                     {'op': 'maybe', 'field': 'id', 'term': 'a'}]:
            for mode in [0, 2]:
                with self.subTest(item=item, diagnostics=mode):
                    body = {'query': 'alpha', 'extras': [item], 'diagnostics': mode}
                    error = self.service.request('POST', self.base + '/search', body, 400)['error']
                    self.assertEqual(error['code'], 'invalid_request')
                    self.assertIn('field ' + item['field'], error['message'])
                    self.assertIn('weight is 0', error['message'])
        for op in ['and', 'filter']:
            self.assertEqual(self.ids('alpha', extras=[dict(tag, op=op)]), {'a'})
        self.assertEqual(self.ids('alpha', extras=[dict(tag, op='or')]), {'a', 'b', 'c'})
        self.assertEqual(self.ids('alpha', extras=[dict(tag, op='maybe', query='beta')]), {'a', 'b'})

    def test_scoring_schemes_absolute_and_percent_cutoffs(self):
        for scheme in ['bm25', 'bool', 'tfidf', 'trad']:
            result = self.query('alpha OR beta', weighting=scheme, match_info=True)
            self.assertEqual({h['fields']['id'] for h in result['hits']}, {'a', 'b', 'c'})
            self.assertTrue(all(h['weight'] >= 0 for h in result['hits']))
        self.assertTrue(all(h['weight'] == 0 for h in self.query('alpha', weighting='bool')['hits']))
        self.assertEqual(self.ids('alpha', weighting='bool', cutoff={'weight': .001}), set())
        self.assertEqual(self.ids('alpha', weighting='bool', cutoff={'percent': 100}), {'a', 'b'})
        base = self.query('alpha OR beta', match_info=True)['hits']
        weights = sorted({h['weight'] for h in base}); self.assertGreater(len(weights), 1)
        threshold = (weights[0] + weights[-1]) / 2
        expected = {h['fields']['id'] for h in base if h['weight'] >= threshold}
        self.assertEqual(self.ids('alpha OR beta', cutoff={'weight': threshold}), expected)
        self.assertEqual(self.ids('alpha OR beta', cutoff={'weight': weights[-1] + 1}), set())
        result = self.query('alpha OR beta', cutoff={'percent': 80}, match_info=True)
        self.assertTrue(result['hits'])
        self.assertTrue(all(h['match']['percent'] >= 80 for h in result['hits']))

    def test_facets_are_before_cutoff_collapse_and_pagination(self):
        query = 'alpha OR beta'
        result = self.query(query, cutoff={'weight': 1e12}, facets={'fields': ['tag'], 'exact': True})
        self.assertEqual(result['hits'], [])
        self.assertTrue(result['facets']['before_cutoff'])
        self.assertTrue(result['facets']['exact'])
        self.assertEqual(result['facets']['checked'], 3)
        self.assertEqual(result['facets']['fields']['tag']['items'], [{'value': 'A B', 'count': 2}, {'value': 'C D', 'count': 1}])
        combined = self.query(query, cutoff={'percent': 80}, facets={'fields': ['tag'], 'exact': True},
                              collapse={'field': 'tag'}, limit=1, diagnostics=1, match_info=True,
                              sort={'field': 'price', 'order': 'desc'}, sort_mode='relevance', snippets={'fields': ['title', 'body']})
        self.assertEqual(combined['facets'], result['facets'])
        self.assertLessEqual(len(combined['hits']), 1)
        limited = self.query(query, cutoff={'weight': 1e12}, facets={'fields': ['tag'], 'budget': 1}, limit=0)
        self.assertFalse(limited['facets']['exact']); self.assertEqual(limited['facets']['checked'], 1)

    def test_custom_literals_synonyms_primary_and_concurrent_queries(self):
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['alpha']}}, 202); self.wait()
        left = 'id:a AND tag:"A B" AND phone'
        right = 'id:b AND tag:"C D" AND phone'
        self.assertEqual(self.ids(extras=[{'query': left}]), {'a'})
        self.assertEqual(self.ids(extras=[{'query': right}]), {'b'})
        self.assertEqual(self.ids(extras=[{'query': left}], synonyms=False), set())
        self.assertEqual(self.ids(extras=[{'term': 'phone'}]), set())
        self.assertEqual(self.ids(extras=[{'op': 'filter', 'query': 'phone'}]), {'a', 'b'})
        self.assertEqual(self.ids(extras=[{'op': 'filter', 'term': 'phone'}]), set())
        self.assertEqual(self.ids(left, extras=[{'op': 'or', 'query': right}]), {'a', 'b'})
        def run(i):
            result = self.query(extras=[{'query': left if i % 2 else right}],
                                diagnostics=1, snippets={'fields': ['tag']})
            self.assertEqual([h['fields']['id'] for h in result['hits']], ['a' if i % 2 else 'b'])
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:list(pool.map(run, range(32)))

    def test_structured_filter_is_not_highlighted_and_boost_is(self):
        result = self.query('alpha', extras=[{'op': 'filter', 'query': 'body:beta'}], snippets={'fields': ['title', 'body']})
        self.assertTrue(result['hits'][0]['snippets']['title']['matches'])
        self.assertEqual(result['hits'][0]['snippets']['body']['matches'], [])
        boosted = self.query('alpha', extras=[{'op': 'maybe', 'query': 'body:beta'}], snippets={'fields': ['title', 'body']})
        a = next(h for h in boosted['hits'] if h['fields']['id'] == 'a')
        self.assertTrue(a['snippets']['body']['matches'])

    def test_logging_keeps_positive_leaf_order_excludes_filter_and_boost(self):
        self.put('words', {'title': 'alpha beta gamma delta epsilon eta zeta bonus optional'}); self.wait()
        tree = 'alpha beta gamma delta epsilon eta NOT excluded'
        self.query(tree, extras=[{'op': 'filter', 'query': 'title:zeta'}, {'op': 'maybe', 'query': 'bonus'},
                                 {'term': 'optional'}])
        self.query(tree, limit=0)
        self.query(tree, cutoff={'weight': 1e12})
        until = time.monotonic() + 15
        while time.monotonic() < until:
            items = self.service.request('POST', self.base + '/hot', {})['items']
            if items:break
            time.sleep(.05)
        self.assertEqual(items, [{'text': 'alpha beta gamma delta epsilon eta', 'count': 1}])

    def test_composition_survives_archive_rebuild_reset_and_mixed_rules(self):
        self.service.stop()
        self.service = Service(self.temp.name, '--import-idle-ms', '0', '--archive-documents', '1', '--archive-bytes', '0')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            if self.status()['archive']['count'] and self.status()['mode'] == 'normal':break
            time.sleep(.05)
        else:self.fail('Archive did not complete')
        tree = 'alpha OR beta'
        self.assertEqual(self.ids(tree, extras=[{'op': 'maybe', 'query': 'title:alpha', 'weight': 3}]), {'a', 'b', 'c'})
        self.put('a', {'title': 'omega', 'body': 'beta'})
        self.service.request('DELETE', self.base + '/documents/b', expected=202); self.wait()
        self.assertEqual(self.ids(tree), {'a', 'c'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202); self.wait(mode='rebuilding')
        self.put('new', {'title': 'alpha'}); self.wait(mode='rebuilding')
        self.assertEqual(self.ids(tree), {'a', 'c'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202); self.wait(mode='normal')
        self.assertEqual(self.ids(tree), {'new'})
        fields = self.service.request('GET', self.base)['fields']
        fields[3]['index'] = True
        self.service.request('PUT', self.base, {'fields': fields})
        self.assertEqual(self.ids(tree), set())
        self.put('AbC', {'title': 'alpha', 'tag': 'A B'})
        self.put('Other', {'title': 'beta', 'tag': 'C D'}); self.wait()
        self.assertEqual(self.ids('alpha', extras=[{'field': 'id', 'term': 'AbC'}]), {'AbC'})
        self.assertEqual(self.ids('alpha', extras=[{'field': 'id', 'term': 'abc'}]), set())

    def test_invalid_shapes_weights_and_budgets(self):
        for query in [None, 1, [], {}, {'query': 'alpha'}, {'op': 'or', 'args': ['alpha']}, 'x' * 4097]:
            self.service.request('POST', self.base + '/search', {'query': query}, 400)
        for item in [None, [], {}, {'query': ''}, {'query': {}}, {'term': ['alpha']},
                     {'term': ''}, {'op': 'not', 'term': 'x'}, {'op': 'maybe', 'extras': []},
                     {'term': 'alpha', 'extras': []}, {'op': 'filter', 'value': 1},
                     {'value': 1}, {'query': 'alpha', 'weight': True}, {'term': 'x', 'weight': -1},
                     {'query': 'alpha', 'weight': 1001}, {'query': 'x' * 4097}]:
            with self.subTest(item=item):
                self.service.request('POST', self.base + '/search', {'extras': [item]}, 400)
        for options in [{'boost': []}, {'filters': []}, {'extras': {}},
                        {'extras': [{'term': 'alpha'}] * 33}, {'weighting': 'unknown'},
                        {'cutoff': []}, {'cutoff': {'percent': 101}}, {'cutoff': {'percent': 1.5}},
                        {'cutoff': {'weight': -1}}, {'cutoff': {'weight': 1e13}}, {'cutoff': {'other': 1}},
                        {'cutoff': {'percent': 80}, 'sort': {'field': 'price'}}]:
            self.service.request('POST', self.base + '/search', options, 400)
        large = {'query': 'a ' * 2048, 'extras': [{'query': 'a ' * 2048}] * 4}
        self.service.request('POST', self.base + '/search', large, 413)
        self.assertEqual(self.ids('alpha'), {'a', 'b'})


class QueryParsing(unittest.TestCase):
    setUp = Integration.setUp
    wait = Integration.wait
    status = Integration.status
    put = Integration.put
    query = Integration.query

    def test_diagnostics_only_shares_final_query_and_ignores_result_options(self):
        self.put('one', {'title': 'alpha beta', 'tag': 'mobile', 'price': 15}); self.wait()
        self.service.request('PUT', self.base + '/synonyms/phone', {'synonyms': ['alpha']}, 202)
        self.wait()
        options = {'diagnostics': 1, 'default_op': 'or',
                   'extras': [{'op': 'filter', 'field': 'tag', 'term': 'mobile'},
                              {'op': 'filter', 'field': 'price', 'from': 10},
                              {'op': 'maybe', 'query': 'title:beta', 'weight': 2}]}
        searched = self.query('phone', limit=0, **options)
        parsed = self.query('phone', **{**options, 'diagnostics': 2},
                            limit='ignored', offset=-1, sort={'field': 'missing'}, sort_mode='bad',
                            collapse={}, facets={'fields': ['missing'], 'exact': True},
                            snippets=False, weighting='bad', cutoff='bad', match_info='ignored')
        self.assertEqual(set(parsed), {'diagnostics', 'elapsed_ms'})
        self.assertEqual(parsed['diagnostics'], searched['diagnostics'])
        self.assertIsInstance(parsed['elapsed_ms'], (int, float))
        self.assertGreaterEqual(parsed['elapsed_ms'], 0)
        self.assertIn('FILTER', parsed['diagnostics']['description'])
        self.assertGreaterEqual(searched['elapsed_ms'], 0)
        self.assertEqual(self.query('phone', diagnostics=2, synonyms=False)['diagnostics']['terms'], [{'term': 'phone'}])

    def test_diagnostic_modes_and_invalid_values(self):
        self.put('one', {'title': 'alpha'}); self.wait()
        for options in [{}, {'diagnostics': 0}]:
            value = self.query('alpha', **options)
            self.assertEqual(value['hits'][0]['fields']['id'], 'one')
            self.assertIn('total', value); self.assertIn('elapsed_ms', value)
            self.assertNotIn('diagnostics', value)
        normal = self.query('alpha', diagnostics=1)
        self.assertIn('hits', normal); self.assertIn('diagnostics', normal)
        self.service.request('POST', self.base + '/search', {'diagnostics': 0, 'limit': 'invalid'}, 400)
        for mode in [True, False, -1, 3, 1.0, '2', None]:
            with self.subTest(mode=mode):
                self.service.request('POST', self.base + '/search', {'diagnostics': mode}, 400)
        self.service.request('POST', self.base + '/search', {'diagnostics_only': True}, 400)
        self.assertEqual(set(self.query(diagnostics=2)), {'diagnostics', 'elapsed_ms'})

    def test_query_options_are_validated_even_without_matching(self):
        invalid = [{'query': 'missing:alpha'},
                   {'default_op': 'bad'}, {'synonyms': 'bad'}, {'synonym_weight': -1},
                   {'extras': [{'op': 'filter', 'field': 'price', 'value': 'not numeric'}]},
                   {'extras': [{'op': 'maybe', 'weight': -1, 'query': 'alpha'}]}]
        for options in invalid:
            with self.subTest(options=options):
                self.service.request('POST', self.base + '/search',
                                     {'diagnostics': 2, **options}, 400)
        self.service.request('POST', self.base + '/search',
                             {'extras': [{'query': 'a ' * 2048}] * 5, 'diagnostics': 2}, 413)

    def test_only_diagnostics_never_records_search_logs(self):
        self.put('one', {'title': 'alpha'}); self.wait()
        for _ in range(4):self.query('alpha', diagnostics=2, limit=10)
        time.sleep(2.2)
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])
        self.query('alpha')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            items = self.service.request('POST', self.base + '/hot', {})['items']
            if items:break
            time.sleep(.05)
        self.assertEqual(items, [{'text': 'alpha', 'count': 1}])


class QueryFeatures(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    add_fields = Integration.add_fields

    def test_default_operator_and_explicit_boolean_precedence(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'alpha', 'title': 'alpha'}, {'id': 'beta', 'title': 'beta'},
            {'id': 'both', 'title': 'alpha beta'}], 202)
        self.wait()
        self.assertEqual({h['fields']['id'] for h in self.query('alpha beta')['hits']}, {'both'})
        loose = self.query('alpha beta', default_op='or', diagnostics=1)
        self.assertEqual({h['fields']['id'] for h in loose['hits']}, {'alpha', 'beta', 'both'})
        self.assertEqual(loose['diagnostics']['default_op'], 'or')
        self.assertEqual(loose['diagnostics']['expression']['op'], 'or')
        self.assertEqual({h['fields']['id'] for h in self.query('alpha AND beta', default_op='or')['hits']}, {'both'})
        self.assertEqual({h['fields']['id'] for h in self.query('alpha OR beta', default_op='and')['hits']}, {'alpha', 'beta', 'both'})
        self.add_fields([{'name': 'pieces', 'index': True, 'tokenizer': 'split(,)'}])
        self.put('custom', {'pieces': 'alpha,beta'})
        self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query('alpha missing', default_op='or')['hits']], ['custom'])
        self.assertEqual(self.query('alpha missing')['hits'], [])

    def test_diagnostics_and_actual_matches_preserve_id_case_and_decode_field_prefixes(self):
        fields = [{'name': 'sku', 'type': 'id'}] + [
            {'name': 'f' + str(i), 'index_field': True, 'tokenizer': 'full'} for i in range(1, 256)]
        self.service.request('PUT', self.base, {'fields': fields})
        self.put('AbC', {'f255': 'MiXeD'})
        self.wait()
        result = self.query('sku:AbC f255:MiXeD', diagnostics=1, match_info=True)
        self.assertEqual([h['fields']['sku'] for h in result['hits']], ['AbC'])
        expected = [{'field': 'sku', 'term': 'AbC'}, {'field': 'f255', 'term': 'mixed'}]
        self.assertCountEqual(result['diagnostics']['terms'], expected)
        self.assertNotIn('id', result['hits'][0])
        self.assertNotIn('docid', result['hits'][0])
        self.assertIn('QAbC', result['diagnostics']['description'])
        self.assertIn('PPmixed', result['diagnostics']['description'])
        self.assertFalse(result['diagnostics']['truncated'])
        self.assertCountEqual(result['hits'][0]['match']['terms'], expected)
        self.assertTrue(0 <= result['hits'][0]['match']['percent'] <= 100)
        self.assertFalse(result['hits'][0]['match']['truncated'])
        plain = self.query('sku:AbC')
        self.assertNotIn('diagnostics', plain)
        self.assertNotIn('match', plain['hits'][0])
        self.assertEqual(self.query('sku:abc')['hits'], [])

    def test_matched_synonym_and_filters_are_readable(self):
        self.put('one', {'title': 'handset', 'tag': 'Mobile'})
        self.wait()
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['handset']}}, 202)
        self.wait()
        filters = [{'op': 'filter', 'field': 'tag', 'term': 'mobile'}]
        result = self.query('phone', extras=filters, diagnostics=1, match_info=True)
        self.assertIn({'field': 'tag', 'term': 'mobile'}, result['diagnostics']['terms'])
        terms = result['hits'][0]['match']['terms']
        self.assertIn({'term': 'handset'}, terms)
        self.assertIn({'field': 'tag', 'term': 'mobile'}, terms)
        self.assertNotIn({'term': 'phone'}, terms)
        count = self.query('phone', limit=0, diagnostics=1)
        self.assertEqual(count['hits'], [])
        self.assertIn('diagnostics', count)
        self.assertEqual(self.query('nothing', match_info=True)['hits'], [])

    def test_native_description_preserves_position_windows_and_final_filters(self):
        self.put('one', {'title': 'alpha beta bonus', 'tag': 'mobile', 'price': 15})
        self.wait()
        simple = self.query('title:alpha', limit=0, diagnostics=1, synonyms=False)
        self.assertEqual(simple['diagnostics']['description'], 'Query(Balpha@1)')
        self.assertEqual(simple['hits'], [])
        narrow = self.query('title:(alpha NEAR/4 beta)', limit=0, diagnostics=1, synonyms=False)
        wider = self.query('title:(alpha NEAR/8 beta)', limit=0, diagnostics=1, synonyms=False)
        self.assertEqual(narrow['diagnostics']['expression']['op'], 'near')
        self.assertIn('NEAR', narrow['diagnostics']['description'])
        self.assertNotEqual(narrow['diagnostics']['description'], wider['diagnostics']['description'])
        filters = [{'op': 'filter', 'field': 'tag', 'term': 'mobile'}, {'op': 'filter', 'field': 'price', 'from': 10, 'to': 20}]
        filtered = self.query('title:alpha', limit=0, diagnostics=1, synonyms=False,
                              extras=filters + [{'op': 'maybe', 'query': 'title:bonus', 'weight': 2}])
        diagnostic = filtered['diagnostics']
        self.assertIn('FILTER', diagnostic['description'])
        self.assertIn('VALUE_RANGE', diagnostic['description'])
        self.assertIn('AND_MAYBE', diagnostic['description'])
        self.assertIn('Bbonus', diagnostic['description'])
        self.assertIn('Dmobile', diagnostic['description'])
        self.assertEqual(diagnostic['expression']['op'], 'and_maybe')
        self.assertNotIn('filters', diagnostic)
        self.assertNotIn('diagnostics', self.query('title:alpha'))
        self.assertNotIn('diagnostics', self.query('title:alpha', diagnostics=0))

    def test_proximity_group_boundaries_fail_instead_of_becoming_words(self):
        self.put('a', {'title': 'alpha beta gamma'}); self.wait()
        for query in ['alpha NEAR/4 beta', 'title:alpha NEAR/4 title:beta',
                      'title:(alpha NEAR/4 beta)', 'title:(alpha ADJ/4 beta)']:
            with self.subTest(query=query):
                result = self.query(query, diagnostics=1, synonyms=False)
                self.assertEqual(result['hits'][0]['fields']['id'], 'a')
                self.assertIn(result['diagnostics']['expression']['op'], ['near', 'phrase'])
        invalid = ['title:alpha NEAR/4 title:(beta gamma)', '(alpha beta) NEAR gamma',
                   'alpha NEAR (beta gamma)', 'alpha NEAR "beta gamma"',
                   '"alpha beta" ADJ gamma', 'NEAR alpha', 'alpha NEAR',
                   'alpha NEAR OR beta', 'alpha NEAR/0 beta', 'alpha NEAR/x beta',
                   'alpha ADJ/1000000 beta']
        for query in invalid:
            with self.subTest(query=query):
                self.service.request('POST', self.base + '/search', {'query': query}, 400)
                self.service.request('POST', self.base + '/search', {'query': query, 'diagnostics': 2}, 400)

    def test_hit_metadata_percent_and_rank_follow_sort_paging_and_collapse(self):
        documents = [{'id': 'a', 'title': 'alpha', 'price': 3, 'tag': 'group'},
                     {'id': 'b', 'title': 'alpha alpha alpha', 'price': 1, 'tag': 'group'},
                     {'id': 'c', 'title': 'alpha beta', 'price': 2, 'tag': 'other'}]
        self.service.request('POST', self.base + '/documents', documents, 202)
        self.wait()
        options = {'sort': {'field': 'price'}, 'match_info': True}
        hits = self.query('alpha', **options)['hits']
        self.assertEqual([h['fields']['id'] for h in hits], ['b', 'c', 'a'])
        self.assertEqual([h['rank'] for h in hits], [1, 2, 3])
        for hit in hits:
            self.assertEqual(set(hit), {'fields', 'rank', 'weight', 'percent', 'match'})
            self.assertIsInstance(hit['percent'], int)
            self.assertTrue(0 <= hit['percent'] <= 100)
            self.assertEqual(hit['percent'], hit['match']['percent'])
            self.assertGreaterEqual(hit['weight'], 0)
        page = self.query('alpha', offset=1, limit=1, **options)['hits']
        self.assertEqual(page[0]['fields']['id'], 'c')
        self.assertEqual(page[0]['rank'], 2)
        collapsed = self.query('alpha', collapse={'field': 'tag'}, **options)['hits']
        self.assertEqual([h['rank'] for h in collapsed], [1, 2])
        self.assertEqual([h['fields']['id'] for h in collapsed], ['b', 'c'])
        for hit in self.query('alpha', weighting='bool')['hits']:
            self.assertEqual(hit['weight'], 0)
            self.assertEqual(hit['percent'], 100)
            self.assertNotIn('match', hit)
        self.assertEqual(self.query('alpha', limit=0)['hits'], [])

    def test_multifield_sort_modes_and_collapse_facets(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'a', 'title': 'alpha', 'rating': 2, 'price': 20, 'tag': 'one'},
            {'id': 'b', 'title': 'alpha', 'rating': 2, 'price': 10, 'tag': 'one'},
            {'id': 'c', 'title': 'alpha', 'rating': 1, 'price': 5, 'tag': 'two'},
            {'id': 'd', 'title': 'alpha', 'rating': 1, 'price': 30, 'tag': 'two'}], 202)
        self.wait()
        order = [{'field': 'rating'}, {'field': 'price', 'order': 'desc'}]
        result = self.query(sort=order)
        self.assertEqual([h['fields']['id'] for h in result['hits']], ['d', 'c', 'a', 'b'])
        page = self.query(sort=order, offset=1, limit=2)
        self.assertEqual([h['fields']['id'] for h in page['hits']], ['c', 'a'])
        grouped = self.query(sort=order, collapse={'field': 'tag'}, facets={'fields': ['tag'], 'exact': True})
        self.assertEqual([h['fields']['id'] for h in grouped['hits']], ['d', 'a'])
        self.assertEqual(grouped['facets']['checked'], 4)
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.put('light', {'title': 'alpha', 'price': 1})
        self.put('heavy', {'title': 'alpha alpha alpha alpha alpha', 'price': 100})
        self.wait()
        native = self.query('alpha')['hits']
        self.assertGreater(native[0]['weight'], native[1]['weight'])
        self.assertEqual(self.query('alpha', sort={'field': 'price'})['hits'][0]['fields']['id'], 'light')
        self.assertEqual(self.query('alpha', sort={'field': 'price'}, sort_mode='relevance')['hits'][0]['fields']['id'], native[0]['fields']['id'])

    def test_large_synonym_diagnostics_and_matches_are_bounded(self):
        terms = [f'target{i:04d}' for i in range(4096)]
        self.put('large', {'title': ' '.join(terms)})
        self.wait()
        synonyms = {f'source{i}': terms[i * 128:(i + 1) * 128] for i in range(32)}
        self.service.request('POST', self.base + '/synonyms', {'synonyms': synonyms}, 202)
        self.wait()
        result = self.query(' '.join(synonyms), limit=1, diagnostics=1, match_info=True)
        self.assertEqual([h['fields']['id'] for h in result['hits']], ['large'])
        self.assertTrue(result['diagnostics']['truncated'])
        self.assertLessEqual(len(result['diagnostics']['terms']), 2048)
        self.assertTrue(result['hits'][0]['match']['truncated'])
        self.assertEqual(len(result['hits'][0]['match']['terms']), 256)
        self.assertEqual(self.query(limit=1)['hits'][0]['fields']['id'], 'large')

    def test_default_or_keeps_clean_search_log_and_count_only_does_not_repeat(self):
        self.put('only', {'title': 'alpha'})
        self.wait()
        result = self.query('alpha beta', default_op='or', diagnostics=1, match_info=True)
        self.assertEqual([h['fields']['id'] for h in result['hits']], ['only'])
        until = time.monotonic() + 15
        hot = []
        while time.monotonic() < until:
            hot = self.service.request('POST', self.base + '/hot', {})['items']
            if hot: break
            time.sleep(.05)
        self.assertEqual(hot, [{'text': 'alpha beta', 'count': 1}])
        self.query('alpha beta', default_op='or', limit=0, diagnostics=1)
        time.sleep(1.2)
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], hot)

    def test_concurrent_query_options_and_scopes_are_isolated(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'a', 'title': 'alpha'}, {'id': 'b', 'title': 'beta'},
            {'id': 'both', 'title': 'alpha beta'}], 202)
        self.wait()
        def run(i):
            fielded = bool(i % 2)
            result = self.query('title:alpha title:beta' if fielded else 'alpha beta',
                                default_op='or' if fielded else 'and', diagnostics=1, match_info=True)
            return fielded, result
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results = list(pool.map(run, range(32)))
        for fielded, result in results:
            self.assertEqual({h['fields']['id'] for h in result['hits']}, {'a', 'b', 'both'} if fielded else {'both'})
            self.assertEqual(result['diagnostics']['default_op'], 'or' if fielded else 'and')
            for hit in result['hits']:
                for term in hit['match']['terms']:
                    self.assertEqual(term.get('field'), 'title' if fielded else None)

    def test_query_feature_validation(self):
        invalid = [{'default_op': 'AND'}, {'default_op': 1}, {'default_op': None},
                   {'match_info': 1}, {'diagnostics': 'yes'}, {'sort_mode': 'relevance'},
                   {'sort': [], 'sort_mode': 'fields'}, {'sort': [{'field': 'price'}] * 9},
                   {'sort': [{'field': 'price'}, {'field': 'price'}]},
                   {'sort': {'field': 'price'}, 'sort_mode': 'bad'},
                   {'sort': [{'field': 'title'}]}, {'sort': [{'field': 'price', 'order': 1}]},
                   {'sort': [None]}, {'sort': [{'field': 'price', 'other': 1}]}]
        for body in invalid: self.service.request('POST', self.base + '/search', body, 400)
        self.assertEqual(self.query()['hits'], [])


class Facets(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    seed_internal = Integration.seed_internal
    canonical_schema = Integration.canonical_schema
    seed_groups = ResultFeatures.seed_groups

    def test_term_facets_and_auto_fallback(self):
        fields = FIELDS + [{'name': 'tags', 'tokenizer': 'split(,)', 'index_field': True,
                            'sortable': True, 'weight': 0}]
        self.service.request('PUT', self.base, {'fields': fields})
        self.put('a', {'tags': 'Phone,APPLE,phone', 'price': 1,
                       '_index': {'tags': {'terms': ['apple', '5G']}}})
        self.put('b', {'tags': '', '_index': {'tags': {'terms': ['Phone', '5g']}}})
        self.put('c', {'_index': {'tags': {'terms': ['5G', '5g']}}})
        self.put('d', {'title': 'other'})
        self.wait()
        def collect(mode):
            return self.query(limit=0, facets={'mode': mode, 'fields': ['tags'], 'exact': True})['facets']['fields']['tags']
        terms = collect('terms')
        self.assertEqual(terms['items'], [{'value': '5g', 'count': 3}, {'value': 'phone', 'count': 2},
                                          {'value': 'apple', 'count': 1}])
        self.assertEqual(terms['missing'], 1)
        auto = collect('auto')
        self.assertEqual(auto['items'], [{'value': '5g', 'count': 2}, {'value': 'Phone,APPLE,phone', 'count': 1},
                                         {'value': 'phone', 'count': 1}])
        self.assertEqual(auto['missing'], 1)
        self.assertEqual(collect('value')['missing'], 2)
        auto = self.query(facets={'mode': 'auto', 'fields': ['tags', 'price'], 'exact': True})
        self.assertEqual(auto['facets']['fields']['price']['items'], [{'value': 1, 'count': 1}])
        self.assertEqual(auto['facets']['fields']['price']['missing'], 3)
        stats = self.query('tags:phone', limit=0,
                           facets={'mode': 'terms', 'fields': ['tags'], 'budget': 1})['facets']
        self.assertEqual(stats['checked'], 1)
        self.assertFalse(stats['exact'])
        for mode, field in [('terms', 'price'), ('terms', 'id'), ('terms', 'body'), ('bad', 'tags')]:
            self.service.request('POST', self.base + '/search',
                                 {'facets': {'fields': [field], 'mode': mode}}, 400)

    def test_term_facets_isolate_overlapping_prefixes(self):
        fields = FIELDS + [{'name': 'pad' + str(i)} for i in range(len(FIELDS), 17)]
        fields.append({'name': 'other', 'index_field': True, 'tokenizer': 'full'})
        self.service.request('PUT', self.base, {'fields': fields})
        self.put('a', {'title': 'Alpha alpha', 'other': 'Beta'})
        self.put('b', {'other': 'Beta'})
        self.wait()
        for mode in ('terms', 'auto'):
            result = self.query(facets={'mode': mode, 'fields': ['title', 'other'], 'exact': True})
            counts = result['facets']['fields']
            self.assertEqual(counts['title']['items'], [{'value': 'alpha', 'count': 1}])
            self.assertEqual(counts['title']['missing'], 1)
            self.assertEqual(counts['other']['items'], [{'value': 'beta', 'count': 2}])

    def test_exact_values_missing_filters_and_result_limit(self):
        self.seed_groups()
        result = self.query('common', limit=0, facets={'fields': ['tag', 'price'], 'exact': True, 'limit': 2})
        stats = result['facets']
        self.assertEqual(result['hits'], [])
        self.assertTrue(stats['exact'])
        self.assertEqual(stats['checked'], 8)
        self.assertNotIn('budget', stats)
        self.assertEqual(stats['fields']['tag'], {'items': [{'value': '', 'count': 2}, {'value': 'A', 'count': 2}], 'missing': 2, 'distinct': 3, 'truncated': True})
        self.assertEqual(stats['fields']['price']['items'], [{'value': 1, 'count': 1}, {'value': 2, 'count': 1}])
        filtered = self.query('common', limit=0, extras=[{'op': 'filter', 'field': 'price', 'from': 5}], facets={'fields': ['tag'], 'exact': True})['facets']
        self.assertEqual(filtered['checked'], 4)
        self.assertEqual(filtered['fields']['tag']['items'], [{'value': '', 'count': 2}])
        self.assertEqual(filtered['fields']['tag']['missing'], 2)
        self.assertNotIn('facets', self.query())
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_default_and_bounded_counts_are_explicit(self):
        self.seed_groups()
        limited = self.query('common', limit=100, facets={'fields': ['tag'], 'budget': 1})['facets']
        self.assertEqual(limited['checked'], 1)
        self.assertFalse(limited['exact'])
        self.assertEqual(limited['budget'], 1)
        field = limited['fields']['tag']
        self.assertEqual(sum(i['count'] for i in field['items']) + field['missing'], 1)
        default = self.query('common', facets={'fields': ['tag']})['facets']
        self.assertTrue(default['exact'])
        self.assertEqual((default['budget'], default['checked']), (10000, 8))
        empty = self.query('nohit', facets={'fields': ['tag'], 'exact': True})['facets']
        self.assertTrue(empty['exact'])
        self.assertEqual(empty['checked'], 0)
        self.assertEqual(empty['fields']['tag']['items'], [])

    def test_facets_count_before_collapse_and_ignore_page(self):
        self.seed_groups()
        result = self.query('common', limit=1, offset=1, collapse={'field': 'tag'}, facets={'fields': ['tag'], 'exact': True})
        self.assertEqual(len(result['hits']), 1)
        self.assertEqual(result['facets']['checked'], 8)
        self.assertEqual(result['facets']['fields']['tag']['items'], [{'value': '', 'count': 2}, {'value': 'A', 'count': 2}, {'value': 'B', 'count': 2}])

    def test_joint_archive_delta_updates_and_deletions(self):
        self.seed_internal('db_a', [{'id': 'old', 'title': 'common', 'tag': 'old'}])
        self.put('live', {'title': 'common', 'tag': 'live'})
        self.wait()
        option = {'fields': ['tag'], 'exact': True}
        self.assertEqual(self.query('common', facets=option)['facets']['checked'], 2)
        self.put('old', {'title': 'common', 'tag': 'live'})
        self.wait()
        self.assertEqual(self.query('common', facets=option)['facets']['fields']['tag']['items'], [{'value': 'live', 'count': 2}])
        self.service.request('DELETE', self.base + '/documents/live', expected=202)
        self.wait()
        self.assertEqual(self.query('common', facets=option)['facets']['fields']['tag']['items'], [{'value': 'live', 'count': 1}])

    def test_validation_does_not_poison_search(self):
        invalid = [None, False, {}, {'fields': []}, {'fields': 'tag'}, {'fields': [1]},
                   {'fields': ['id']}, {'fields': ['title']}, {'fields': ['missing']},
                   {'fields': ['tag', 'tag']}, {'fields': ['tag'] * 9}]
        invalid += [{'fields': ['tag'], **extra} for extra in [
            {'limit': 0}, {'limit': 101}, {'limit': True}, {'limit': 1.2},
            {'budget': 0}, {'budget': 100001}, {'budget': True}, {'budget': 1.1},
            {'exact': 1}, {'exact': True, 'budget': 100}, {'unknown': 1}]]
        for option in invalid:
            self.service.request('POST', self.base + '/search', {'facets': option}, 400)
        self.assertEqual(self.query()['hits'], [])

    def test_high_cardinality_is_bounded_and_recovers(self):
        for start in range(0, 10001, 500):
            docs = [{'id': str(i), 'title': 'common', 'price': i} for i in range(start, min(10001, start + 500))]
            self.service.request('POST', self.base + '/documents', docs, 202)
        self.wait()
        self.service.request('POST', self.base + '/search', {'query': 'common', 'limit': 0, 'facets': {'fields': ['price'], 'exact': True}}, 413)
        parsed = self.query('common', diagnostics=2, facets={'fields': ['price'], 'exact': True})
        self.assertEqual(set(parsed), {'diagnostics', 'elapsed_ms'})
        default = self.query('common', limit=0, facets={'fields': ['price']})['facets']
        self.assertEqual((default['checked'], default['exact']), (10000, False))
        stats = self.query('common', limit=0, facets={'fields': ['price'], 'budget': 10})['facets']
        self.assertEqual(stats['checked'], 10)
        self.assertFalse(stats['exact'])
        self.assertEqual(len(self.query(limit=1)['hits']), 1)

    def test_concurrent_collectors_keep_request_state_separate(self):
        self.seed_groups()
        def collect(i):
            option = {'fields': ['price'], 'exact': True} if i % 2 else {'fields': ['tag'], 'budget': 1}
            return i, self.query('common', limit=0, facets=option)['facets']
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results = list(pool.map(collect, range(32)))
        for i, stats in results:
            self.assertEqual(stats['checked'], 8 if i % 2 else 1)
            self.assertEqual(stats['exact'], bool(i % 2))
            self.assertEqual(set(stats['fields']), {'price'} if i % 2 else {'tag'})
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_value_memory_and_response_limits_are_separate(self):
        self.service.request('PUT', self.base, {'fields': FIELDS + [{'name': 'group', 'sortable': True}]})
        for i in range(34):
            value = 'x' * (256 * 1024 - 10) + f'{i:010d}'
            self.put(str(i), {'title': 'common', 'price': i, 'group': value})
        self.wait()
        body = {'query': 'common', 'limit': 0, 'facets': {'fields': ['group'], 'exact': True, 'limit': 100}}
        error = self.service.request('POST', self.base + '/search', body, 413)
        self.assertEqual(error['error']['code'], 'facets_too_large')
        body['extras'] = [{'op': 'filter', 'field': 'price', 'to': 19}]
        error = self.service.request('POST', self.base + '/search', body, 413)
        self.assertEqual(error['error']['code'], 'result_too_large')
        body['facets']['limit'] = 1
        result = self.service.request('POST', self.base + '/search', body)['facets']
        self.assertEqual((result['checked'], result['exact']), (20, True))
        self.assertEqual(len(result['fields']['group']['items']), 1)
        self.assertTrue(result['fields']['group']['truncated'])


class Candidates(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    canonical_schema = Integration.canonical_schema
    seed_internal = Integration.seed_internal

    def candidate_status(self):
        return self.service.request('GET', self.base + '/candidates/status')

    def wait_candidates(self, predicate=None):
        until = time.monotonic() + 30
        while time.monotonic() < until:
            state = self.candidate_status()
            if state['ready'] and state['job'] is None and not state.get('full_pending') and not state.get('incremental_pending') and (predicate is None or predicate(state)):
                return state
            time.sleep(.05)
        self.fail('Candidates did not settle: ' + str(state) + '\n' + (Path(self.temp.name) / 'server.log').read_text()[-7000:])

    def entries(self, command='candidates'):
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'publish.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_SH)
            output = subprocess.check_output([str(Path(BINARY).parent / 'index_fixture'), command, str(project / 'log')])
        return json.loads(output)

    def refresh(self, kind='full'):
        self.service.request('POST', self.base + '/candidates/refresh', {'kind': kind}, 202)

    def recover_business_commit(self, damaged_record=None):
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        project = Path(self.temp.name) / 'projects/demo'
        self.put('changed', {'title': 'oldtoken'})
        self.wait(); self.refresh(); self.wait_candidates()
        self.assertEqual(self.entries()['oldtoken']['business_count'], 1)
        saved = Path(self.temp.name) / 'before-native.sqlite3'
        with (project / 'log.import.lock').open('r+b') as log_lock:
            fcntl.flock(log_lock, fcntl.LOCK_EX)
            with (project / 'db.import.lock').open('r+b') as writer:
                fcntl.flock(writer, fcntl.LOCK_EX)
                self.put('changed', {'title': 'newtoken'})
                with closing(sqlite3.connect(f'file:{project / "metadata.sqlite3"}?mode=ro', uri=True)) as source, \
                     closing(sqlite3.connect(saved)) as target:
                    source.backup(target)
            self.wait()
            self.service.stop()
        if damaged_record is not None:
            subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'metadata', str(project / 'db'),
                            json.dumps({'xs.candidate_changes': damaged_record})], check=True, capture_output=True)
        # Keep the native commit but restore the durable SQL state from before
        # its acknowledgement. The log source still contains only oldtoken.
        shutil.copyfile(saved, project / 'metadata.sqlite3')
        for suffix in ['-wal', '-shm']:(project / ('metadata.sqlite3' + suffix)).unlink(missing_ok=True)
        with (project / 'db.import.lock').open('r+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.service = Service(self.temp.name)
            self.addCleanup(lambda: self.service.stop())
            self.put('later', {'title': 'latertoken'})
        self.wait()
        self.refresh('incremental'); self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        entries = self.entries()
        self.assertNotIn('oldtoken', entries)
        self.assertEqual(entries['newtoken']['business_count'], 1)
        self.assertEqual(entries['latertoken']['business_count'], 1)
        self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'changed', 'later'})
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_business_commit_recovery_merges_unacknowledged_candidate_changes(self):
        self.recover_business_commit()

    def test_business_commit_recovery_rescans_unusable_change_records(self):
        for record in ['', '{broken', '{"generation":-1,"sequence":-1,"full":false,"terms":[]}']:
            with self.subTest(record=record):
                self.recover_business_commit(record)

    def test_cold_start_includes_delta_archive_and_rare_terms_without_hot_counts(self):
        self.seed_internal('db_a', [{'id': 'archive-only', 'title': 'archived raremodel', 'tag': 'hidden'}])
        self.put('live', {'title': 'live 茶', 'body': '123456', 'tag': 'private'})
        self.wait()
        self.refresh()
        self.wait_candidates()
        terms = self.entries()
        for key in ['archived', 'raremodel', 'live', '茶']:
            self.assertIn(key, terms)
            self.assertEqual(terms[key]['count'], 0)
            self.assertEqual(terms[key]['business_count'], 1)
        self.assertNotIn('123456', terms)
        self.assertNotIn('hidden', terms)
        self.assertNotIn('private', terms)
        self.assertFalse(any(key.startswith('Q') for key in terms))
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_bulk_deletions_refresh_sources_and_preserve_true_history(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'ids', 'title': 'alpha', 'tag': 'ids'},
            {'id': 'terms', 'title': 'beta', 'tag': 'gone'},
            {'id': 'keep', 'title': 'gamma', 'tag': 'keep'}], 202)
        self.wait(); self.wait_candidates()
        self.query('alpha')
        until = time.monotonic() + 15
        while not self.service.request('POST', self.base + '/hot', {})['items'] and time.monotonic() < until:
            time.sleep(.05)
        self.service.request('DELETE', self.base + '/documents', {'ids': ['ids']}, 202)
        self.service.request('DELETE', self.base + '/documents', {'field': 'tag', 'terms': ['gone']}, 202)
        self.wait(); self.refresh('incremental')
        self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        entries = self.entries()
        self.assertEqual(entries['alpha']['count'], 1)
        self.assertEqual(entries['alpha']['business_count'], 0)
        self.assertNotIn('beta', entries)
        self.assertEqual(entries['gamma']['business_count'], 1)
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [{'text': 'alpha', 'count': 1}])

    def test_incremental_updates_remove_sources_and_preserve_true_search_counts(self):
        self.put('one', {'title': 'alpha beta'})
        self.put('two', {'title': 'alpha'})
        self.wait(); self.wait_candidates()
        self.assertEqual(self.entries()['alpha']['business_count'], 2)
        self.query('alpha')
        until = time.monotonic() + 20
        while time.monotonic() < until:
            if self.service.request('POST', self.base + '/hot', {})['items']: break
            time.sleep(.05)
        self.put('one', {'title': 'gamma'})
        self.service.request('DELETE', self.base + '/documents/two', expected=202)
        self.wait()
        self.assertEqual(self.entries()['alpha']['business_count'], 2)
        self.assertGreater(self.candidate_status()['dirty_terms'], 0)
        self.refresh('incremental')
        self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        terms = self.entries()
        self.assertNotIn('beta', terms)
        self.assertEqual(terms['alpha']['business_count'], 0)
        self.assertEqual(terms['alpha']['count'], 1)
        self.assertEqual(terms['gamma']['business_count'], 1)
        self.assertEqual(terms['gamma']['count'], 0)
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [{'text': 'alpha', 'count': 1}])

    def test_reset_and_online_rebuild_refresh_source_but_preserve_history(self):
        self.put('old', {'title': 'oldword'})
        self.wait(); self.wait_candidates()
        self.query('oldword')
        until = time.monotonic() + 20
        while not self.service.request('POST', self.base + '/hot', {})['items'] and time.monotonic() < until: time.sleep(.05)
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.wait_candidates()
        self.assertEqual(self.entries()['oldword']['business_count'], 0)
        self.assertEqual(self.entries()['oldword']['count'], 1)
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('new', {'title': 'newword'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
        self.wait(mode='normal'); self.wait_candidates()
        self.assertEqual(self.entries()['newword']['business_count'], 1)
        self.assertEqual(self.entries()['oldword']['count'], 1)

    def test_pinyin_recipe_change_refreshes_derived_data_and_preserves_counts(self):
        self.put('one', {'title': 'alpha'})
        self.wait(); self.wait_candidates()
        self.query('alpha')
        until = time.monotonic() + 20
        while not self.service.request('POST', self.base + '/hot', {})['items'] and time.monotonic() < until:
            time.sleep(.05)
        expected = self.entries()
        project = Path(self.temp.name) / 'projects/demo'
        self.service.stop()
        with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
            state = json.loads(db.execute("SELECT value FROM metadata WHERE key='candidates.state'").fetchone()[0])
            previous_full = state['completed_full']
            state['completed_recipe'] = 'different-pinyin-resource'
            db.execute("UPDATE metadata SET value=? WHERE key='candidates.state'", (json.dumps(state),))
            db.commit()
        subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'candidate-stale', str(project / 'log')], check=True, capture_output=True)
        # A resource/logic change must trigger a full refresh independently of
        # regular intervals, without changing business documents or true counts.
        self.service = Service(self.temp.name, '--candidate-full-seconds', '2592000',
                               '--candidate-update-seconds', '2592000')
        self.wait_candidates()
        actual = self.entries()
        self.assertEqual(set(actual), set(expected))
        self.assertEqual(actual['alpha']['derived_epoch'], expected['alpha']['derived_epoch'])
        self.assertNotIn('obsoletepinyin', actual['alpha']['spellings'])
        with self.service.metadata(project / 'metadata.sqlite3') as db:
            current = json.loads(db.execute("SELECT value FROM metadata WHERE key='candidates.state'").fetchone()[0])
        self.assertNotEqual(current['completed_full'], previous_full)
        self.assertEqual(actual['alpha']['business_count'], 1)
        self.assertEqual(actual['alpha']['count'], 1)
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [{'text': 'alpha', 'count': 1}])
        self.assertEqual(self.auxiliary('suggest', 'alp')[0]['text'], 'alpha')
        self.service.stop(); self.service = Service(self.temp.name)
        self.wait_candidates()
        self.assertEqual(self.entries(), actual)

    def test_short_configured_incremental_interval_applies_after_restart(self):
        self.put('one', {'title': 'firstword'})
        self.wait(); self.wait_candidates()
        self.service.stop()
        self.service = Service(self.temp.name, '--candidate-update-seconds', '1')
        self.addCleanup(lambda: self.service.stop())
        self.put('one', {'title': 'secondword'})
        self.wait(); self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        self.assertNotIn('firstword', self.entries())
        self.assertIn('secondword', self.entries())

    def wait_candidate_failure(self):
        until = time.monotonic() + 20
        while time.monotonic() < until:
            state = self.candidate_status()
            if state['failed']:
                return state
            time.sleep(.05)
        self.fail(str(state))

    def fail_first_candidate_checkpoint(self):
        # Fail the SQL progress write *after* Xapian has committed the first chunk.
        # Keep the native checkpoint intact and let business imports continue.
        db = self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3')
        with db:
            db.execute("""CREATE TRIGGER reject_progress BEFORE UPDATE ON metadata
                          WHEN NEW.key='candidates.state' AND NEW.value LIKE '%"progress":%'
                          BEGIN SELECT RAISE(ABORT, 'candidate progress write failed'); END""")
        self.put('source', {'title': 'aaobsolete zzobsolete ' + ' '.join('middle%04d' % i for i in range(600))})
        watermark = self.wait()['applied']
        self.wait_candidate_failure()
        with db:
            db.execute('DROP TRIGGER reject_progress')
            state = json.loads(db.execute("SELECT value FROM metadata WHERE key='candidates.state'").fetchone()[0])
        self.assertEqual(state['job']['watermark'], watermark)
        self.assertNotIn('progress', state['job'])
        partial = self.entries()
        self.assertIn('aaobsolete', partial)
        self.assertNotIn('zzobsolete', partial)

    def test_failed_full_chunk_replays_across_archive_and_newer_writes(self):
        self.fail_first_candidate_checkpoint()
        self.service.stop()
        self.service = Service(self.temp.name, '--archive-documents', '2', '--archive-bytes', '0',
                               '--import-idle-ms', '0')
        # Change terms on both sides of the persisted scan cursor. Archive the
        # changes, then change the same terms again in the new delta.
        self.put('source', {'title': 'aanew zznew'})
        self.put('second', {'title': 'aanew zznew'})
        AutoArchive.wait(self, archives=1)
        self.put('source', {'title': 'aanew zzlast'})
        self.wait()
        self.assertGreater(self.candidate_status()['dirty_terms'], 0)
        self.refresh('incremental')
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        entries = self.entries()
        self.assertEqual({k: v['business_count'] for k, v in entries.items()},
                         {'aanew': 2, 'zznew': 1, 'zzlast': 1})
        self.assertEqual(self.entries('spellings'), {'aanew': 1, 'zznew': 1, 'zzlast': 1})
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_reset_discards_failed_candidate_scan_and_its_spellings(self):
        self.fail_first_candidate_checkpoint()
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.put('source', {'title': 'replacement'})
        self.wait()
        # Reset may have scheduled the new full scan before this write.
        self.refresh('incremental')
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        self.assertEqual(set(self.entries()), {'replacement'})
        self.assertEqual(self.entries('spellings'), {'replacement': 1})

    def test_failed_native_candidate_commit_preserves_newer_dirty_terms(self):
        self.put('source', {'title': 'before'})
        self.wait(); self.wait_candidates()
        self.put('source', {'title': 'intermediate'})
        self.wait()
        # Glass commits its new revision via v.tmp. Occupy this path in the
        # disposable log only, leaving business and SQL storage writable.
        obstacle = Path(self.temp.name) / 'projects/demo/log/v.tmp'
        obstacle.mkdir()
        self.refresh('incremental')
        failed = self.wait_candidate_failure()
        self.assertEqual(failed['job']['kind'], 'incremental')
        self.assertEqual(failed['dirty_terms'], 2)
        self.assertEqual(self.entries('spellings'), {'before': 1})
        self.put('source', {'title': 'latest'})
        self.wait()
        obstacle.rmdir()
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.wait_candidates()
        # Only the old watermark was acknowledged. Newer changes survive.
        self.assertEqual(self.candidate_status()['dirty_terms'], 2)
        self.refresh('incremental')
        self.wait_candidates(lambda state: state['dirty_terms'] == 0)
        self.assertEqual(set(self.entries()), {'latest'})
        self.assertEqual(self.entries('spellings'), {'latest': 1})

    def test_multichunk_full_refresh_resumes_across_service_restart(self):
        docs = [{'id': 'id' + str(i), 'title': 'rareword' + str(i)} for i in range(1400)]
        for start in range(0, len(docs), 500):
            self.service.request('POST', self.base + '/documents', docs[start:start + 500], 202)
        self.wait(); self.refresh(); self.wait_candidates()
        self.assertEqual(len(self.entries()), 1400)
        self.refresh()
        self.service.stop()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.wait_candidates()
        entries = self.entries()
        self.assertEqual(len(entries), 1400)
        self.assertTrue(all(v['business_count'] == 1 and v['count'] == 0 for v in entries.values()))
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_native_candidate_commit_replays_after_lost_sql_completion(self):
        self.put('source', {'title': 'alpha beta'})
        self.wait(); self.wait_candidates()
        self.query('alpha')
        until = time.monotonic() + 20
        while not self.service.request('POST', self.base + '/hot', {})['items'] and time.monotonic() < until:
            time.sleep(.05)
        project = Path(self.temp.name) / 'projects/demo'
        for kind in ['full', 'incremental']:
            with self.subTest(kind=kind):
                if kind == 'incremental':
                    self.put('source', {'title': 'alpha gamma'})
                    self.wait()
                # Hold publication so native candidate transactions cannot commit,
                # while the coordinator can persist a new job and its watermark.
                with (project / 'publish.lock').open('r+b') as gate:
                    fcntl.flock(gate, fcntl.LOCK_SH)
                    self.refresh(kind)
                    until = time.monotonic() + 10
                    while time.monotonic() < until:
                        with self.service.metadata(project / 'metadata.sqlite3') as db:
                            state = json.loads(db.execute("SELECT value FROM metadata WHERE key='candidates.state'").fetchone()[0])
                            dirty = db.execute('SELECT term,sequence FROM candidate_dirty').fetchall()
                        if 'job' in state: break
                        time.sleep(.03)
                    self.assertEqual(state.get('job', {}).get('kind'), kind)
                self.wait_candidates()
                expected = self.entries()
                self.service.stop()
                # Restore the durable SQL state from before native completion.
                # The native checkpoint and candidate documents stay committed.
                with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
                    db.execute("UPDATE metadata SET value=? WHERE key='candidates.state'", (json.dumps(state),))
                    db.executemany('INSERT OR REPLACE INTO candidate_dirty(term,sequence) VALUES(?,?)', dirty)
                    db.commit()
                self.service = Service(self.temp.name)
                self.addCleanup(lambda: self.service.stop())
                self.wait_candidates(lambda status: status['dirty_terms'] == 0)
                self.assertEqual(self.entries(), expected)
                self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [{'text': 'alpha', 'count': 1}])

    def auxiliary(self, mode, query, **extra):
        return self.service.request('POST', self.base + '/' + mode, {'query': query, **extra})['items']

    def test_phonetic_english_and_mixed_candidates_without_search_history(self):
        # A full tokenizer keeps the mixed model name as a real business term;
        # cold-start candidates must not invent phrases from adjacent words.
        self.service.request('PUT', self.base, {'fields': FIELDS + [
            {'name': 'model', 'index': True, 'tokenizer': 'full'}]})
        self.service.request('POST', self.base + '/documents', [
            {'id': 'cq', 'title': '重庆'}, {'id': 'nj', 'title': '南京'},
            {'id': 'en', 'title': 'search engine'}, {'id': 'bank', 'title': '银行'},
            {'id': 'mixed', 'title': '南京iPhone16', 'model': '南京iPhone16'}], 202)
        self.wait(); self.wait_candidates()
        def texts(mode, query): return [i['text'] for i in self.auxiliary(mode, query)]
        self.assertIn('重庆', texts('suggest', 'chong'))
        self.assertIn('重庆', texts('suggest', 'cq'))
        self.assertIn('银行', texts('suggest', 'yinhan'))
        self.assertIn('南京', texts('correct', 'nanjing'))
        self.assertIn('南京', texts('correct', 'lanjin'))
        self.assertIn('search', texts('correct', 'serch'))
        self.assertIn('iphone16', texts('suggest', 'iph'))
        for query in ['南京iphone', 'nanjingiphone']:
            self.assertIn('南京iphone16', texts('suggest', query))
        for mode in ['correct', 'suggest', 'related']:
            self.assertNotIn('南京', texts(mode, '南京'))
        self.assertEqual(self.service.request('POST', self.base + '/hot', {})['items'], [])

    def test_related_uses_terms_and_successful_phrase_history(self):
        self.put('related', {'title': 'alpha beta'})
        self.wait(); self.wait_candidates()
        self.query('alpha beta')
        until = time.monotonic() + 20
        while not self.service.request('POST', self.base + '/hot', {})['items'] and time.monotonic() < until:
            time.sleep(.05)
        self.assertIn({'text': 'alpha beta', 'count': 1}, self.auxiliary('related', 'beta'))
        self.assertIn({'text': 'alpha beta', 'count': 1}, self.auxiliary('suggest', 'al'))
        self.service.request('DELETE', self.base + '/documents/related', expected=202)
        self.wait()
        self.assertEqual(self.auxiliary('correct', 'alfa beta'), [])
        self.assertEqual(self.auxiliary('suggest', 'al'), [])
        self.assertEqual(self.auxiliary('related', 'beta'), [])

    def test_empty_inputs_limits_and_long_prefixes(self):
        self.refresh()
        self.wait_candidates()
        self.assertEqual(self.entries(), {})
        self.assertEqual(self.auxiliary('suggest', '   '), [])
        self.service.request('POST', self.base + '/correct', {'query': 'a', 'limit': 21}, 400)
        self.service.request('POST', self.base + '/correct', {'query': 'x' * 181}, 400)
        self.service.request('POST', self.base + '/correct', {'query': 'a', 'limit': True}, 400)
        self.put('long', {'title': 'longprefix' * 5})
        self.wait(); self.refresh(); self.wait_candidates()
        self.assertIn('longprefix' * 5, [i['text'] for i in self.auxiliary('suggest', 'longprefix' * 4)])
        self.assertEqual(self.auxiliary('suggest', 'long', limit=0), [])


class SearchLogs(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query

    def hot(self, **body):
        return self.service.request('POST', self.base + '/hot', body)

    def counts(self, **body):
        return {entry['text']: entry['count'] for entry in self.hot(**body)['items']}

    def await_counts(self, expected, **body):
        until = time.monotonic() + 20
        while time.monotonic() < until:
            found = self.counts(**body)
            if found == expected:
                return
            time.sleep(.05)
        self.fail('Log counts differ: ' + str(found) + ' expected ' + str(expected))

    def identity(self):
        return self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3').execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]

    def inject(self, source='fixture', sequence=1, text='direct', count=1, identity=None):
        import datetime
        return self.service.control({'type': 'search_logs', 'project': 'demo', 'identity': identity or self.identity(), 'source': source, 'sequence': sequence, 'created_ms': int(time.time() * 1000), 'entries': [{'text': text, 'day': datetime.datetime.now().date().isoformat(), 'count': count}]})

    def test_normalization_excludes_fields_negative_terms_and_expansions(self):
        self.put('a', {'title': 'Apple red green', 'tag': 'phone'})
        self.put('b', {'title': 'Apple red blue', 'tag': 'phone'})
        self.wait()
        for text in ['APPLE   red', 'apple, red', 'apple\tred', '"apple red"']:
            self.assertTrue(self.query(text)['hits'])
        self.assertTrue(self.query('Apple tag:phone title:(red OR green)')['hits'])
        self.assertTrue(self.query('apple NOT green')['hits'])
        self.query('title:Apple')
        self.query('missing')
        self.query('apple', limit=0)
        self.query('apple', offset=1)
        self.query('', extras=[{'op': 'filter', 'field': 'tag', 'term': 'phone'}])
        self.await_counts({'apple red': 4, 'apple': 2})
        self.assertEqual(self.counts(period='today'), {'apple red': 4, 'apple': 2})
        self.assertEqual(self.counts(period='week'), {'apple red': 4, 'apple': 2})
        self.assertEqual(self.counts(period='last_week'), {})
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'fruit': ['apple']}}, 202)
        self.wait()
        self.assertTrue(self.query('fruit')['hits'])
        self.await_counts({'apple red': 4, 'apple': 2, 'fruit': 1})

    def test_chinese_main_terms_and_repeated_control_characters(self):
        self.put('a', {'title': '南京市长江大桥 欢迎你'})
        self.wait()
        self.assertTrue(self.query('南京市长江大桥')['hits'])
        self.await_counts({'南京市 长江大桥': 1})
        self.assertTrue(self.query('南京市长江大桥\n\t  ')['hits'])
        self.await_counts({'南京市 长江大桥': 2})
        self.assertFalse(any('京市' in key.split() for key in self.counts()))

    def test_async_logs_survive_reset_and_graceful_restart(self):
        self.put('a', {'title': 'durable'})
        self.wait()
        self.query('durable')
        self.service.stop()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.await_counts({'durable': 1})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.assertEqual(self.query()['hits'], [])
        self.await_counts({'durable': 1})
        self.service.request('DELETE', self.base)
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.assertEqual(self.counts(), {})

    def test_retry_receipt_and_obsolete_project_identity(self):
        self.assertEqual(self.inject(count=3)['status'], 200)
        self.assertTrue(self.inject(count=3)['duplicate'])
        self.await_counts({'direct': 3})
        self.assertEqual(self.inject(sequence=2, count=4)['status'], 200)
        self.await_counts({'direct': 7})
        old = self.identity()
        self.service.request('DELETE', self.base)
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.assertTrue(self.inject(identity=old)['obsolete'])
        self.assertEqual(self.counts(), {})

    def test_retention_sweeps_idle_log_and_preserves_total_and_previous_week(self):
        import datetime
        self.assertEqual(self.inject()['status'], 200)
        self.await_counts({'direct': 1})
        self.service.stop()
        now = datetime.datetime.now().date()
        project = Path(self.temp.name) / 'projects/demo'
        def week(day):
            year, value, _ = day.isocalendar()
            return f'{year}-W{value:02}'
        entries = [
            {'bucket': 'D' + (now - datetime.timedelta(days=31)).isoformat(), 'text': 'expired', 'count': 9},
            {'bucket': 'D' + (now - datetime.timedelta(days=29)).isoformat(), 'text': 'retained', 'count': 4},
            {'bucket': 'T', 'text': 'historical', 'count': 50},
            {'bucket': 'W' + week(now - datetime.timedelta(days=7)), 'text': 'last week', 'count': 7},
            {'bucket': 'W' + week(now - datetime.timedelta(days=28)), 'text': 'obsolete week', 'count': 90}]
        fixture = str(Path(BINARY).parent / 'index_fixture')
        subprocess.run([fixture, 'log-seed', str(project / 'log'), json.dumps({'entries': entries})], check=True)
        with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
            layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='log'").fetchone()[0])
            layout.pop('log_pruned_day', None)
            db.execute("UPDATE databases SET layout=? WHERE name='log'", (json.dumps(layout),)); db.commit()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.await_counts({'historical': 50, 'direct': 1})
        self.await_counts({'last week': 7}, period='last_week')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            native = json.loads(subprocess.check_output([fixture, 'read', str(project / 'log')]))
            if native['documents'] == 6: break
            time.sleep(.05)
        self.assertEqual(native['documents'], 6)
        self.assertEqual(self.counts(period='day', date=(now - datetime.timedelta(days=29)).isoformat()), {'retained': 4})
        self.service.stop()
        self.service = Service(self.temp.name, '--log-retention-days', '1')
        self.addCleanup(lambda: self.service.stop())
        until = time.monotonic() + 15
        while time.monotonic() < until:
            native = json.loads(subprocess.check_output([fixture, 'read', str(project / 'log')]))
            if native['documents'] == 5: break
            time.sleep(.05)
        self.assertEqual(native['documents'], 5)
        self.await_counts({'historical': 50, 'direct': 1})
        self.assertEqual(self.hot()['retention_days'], 1)

    def test_native_commit_before_queue_ack_does_not_double_count(self):
        import datetime
        self.inject(); self.await_counts({'direct': 1})
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'log.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.assertEqual(self.inject(source='crash', text='replayed', count=3)['status'], 200)
            self.service.stop()
            with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
                checkpoint = db.execute("SELECT accepted FROM databases WHERE name='log'").fetchone()[0]
            now = datetime.datetime.now().date()
            year, week, _ = now.isocalendar()
            entries = [{'bucket': bucket, 'text': 'replayed', 'count': 3} for bucket in ['T', 'D' + now.isoformat(), f'W{year}-W{week:02}']]
            subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'log-seed', str(project / 'log'), json.dumps({'entries': entries, 'checkpoint': checkpoint})], check=True)
            self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.await_counts({'direct': 1, 'replayed': 3})
        self.assertTrue(self.inject(source='crash', text='replayed', count=3)['duplicate'])
        time.sleep(1.2)
        self.assertEqual(self.counts(), {'direct': 1, 'replayed': 3})

    def test_concurrent_searches_are_batched_without_losing_frequency(self):
        self.put('a', {'title': 'parallel'})
        self.wait()
        with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
            results = list(pool.map(lambda _: self.query('parallel'), range(160)))
        self.assertTrue(all(item['hits'] for item in results))
        self.await_counts({'parallel': 160})
        self.assertEqual(self.counts(period='today'), {'parallel': 160})

    def test_logging_diagnostics_are_per_worker_and_log_failure_does_not_fail_search(self):
        self.put('a', {'title': 'visible'})
        self.wait()
        channel = http.client.HTTPConnection('127.0.0.1', self.service.port, timeout=10)
        self.addCleanup(channel.close)
        channel.request('POST', self.base + '/search', json.dumps({'query': 'visible'}), {'Content-Type': 'application/json'})
        response = channel.getresponse(); worker = int(response.getheader('X-Xunsearch-Worker'))
        self.assertEqual(response.status, 200); response.read()
        channel.request('GET', '/health/logging')
        response = channel.getresponse(); diagnostic = json.loads(response.read())
        self.assertEqual(diagnostic['worker'], worker)
        self.assertEqual(diagnostic['dropped_events'], 0)
        self.assertGreaterEqual(diagnostic['buffered_events'] + diagnostic['in_flight_events'] + diagnostic['persisted_events'], 1)
        self.await_counts({'visible': 1})
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            db.execute("UPDATE databases SET error='fixture failure' WHERE name='log'")
        self.assertTrue(self.status()['search_log']['failed'])
        self.assertEqual(self.service.request('GET', '/health/ready')['status'], 'ready')
        self.assertTrue(self.hot()['failed'])
        self.assertTrue(self.query('visible')['hits'])

    def test_multiple_projects_flush_in_one_round_without_per_project_delay(self):
        bases = ['/api/v1/projects/round' + str(i) for i in range(8)]
        for base in bases:
            self.service.request('PUT', base, {'fields': FIELDS}, 201)
            self.service.request('POST', base + '/documents', {'id': 'one', 'title': 'roundword'}, 202)
        until = time.monotonic() + 15
        for base in bases:
            while self.service.request('GET', base + '/status')['pending']['operations'] and time.monotonic() < until:
                time.sleep(.03)
        # Pin all requests to the same HTTP worker, exercising one aggregate buffer.
        channel = http.client.HTTPConnection('127.0.0.1', self.service.port, timeout=10)
        self.addCleanup(channel.close)
        for base in bases:
            channel.request('POST', base + '/search', json.dumps({'query': 'roundword'}), {'Content-Type': 'application/json'})
            response = channel.getresponse(); self.assertEqual(response.status, 200); response.read()
        start = time.monotonic()
        until = start + 5
        queued = set()
        while time.monotonic() < until:
            for base in bases:
                name = base.rsplit('/', 1)[1]
                db = self.service.metadata(Path(self.temp.name) / 'projects' / name / 'metadata.sqlite3')
                if db.execute("SELECT 1 FROM metadata WHERE key LIKE 'search_log.receipt.%'").fetchone(): queued.add(name)
            if len(queued) == len(bases): break
            time.sleep(.05)
        self.assertEqual(len(queued), len(bases))
        self.assertLess(time.monotonic() - start, 5)

    def test_default_sixty_second_window_and_shutdown_flush(self):
        self.put('one', {'title': 'window'})
        self.wait()
        self.service.stop()
        self.service = Service(self.temp.name, '--workers', '1', log_flush=None)
        self.addCleanup(lambda: self.service.stop())
        self.assertEqual(self.service.request('GET', '/health/logging')['flush_seconds'], 60)
        self.assertEqual(self.status()['search_log']['flush_seconds'], 60)
        self.assertTrue(self.query('window')['hits'])
        time.sleep(1.2)
        state = self.service.request('GET', '/health/logging')
        self.assertEqual(state['buffered_events'], 1)
        self.assertEqual(state['persisted_events'], 0)
        self.assertEqual(self.counts(), {})
        self.service.stop()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.await_counts({'window': 1})

    def test_continuous_searches_do_not_extend_configured_flush_window(self):
        self.put('one', {'title': 'window'})
        self.wait()
        self.service.stop()
        self.service = Service(self.temp.name, '--workers', '1', '--log-flush-seconds', '3')
        self.addCleanup(lambda: self.service.stop())
        self.assertEqual(self.service.request('GET', '/health/logging')['flush_seconds'], 3)
        start = time.monotonic()
        self.query('window')
        time.sleep(1)
        self.assertEqual(self.service.request('GET', '/health/logging')['persisted_events'], 0)
        self.query('window')
        time.sleep(1)
        self.query('window')
        until = start + 4.5
        while time.monotonic() < until:
            if self.service.request('GET', '/health/logging')['persisted_events'] == 3: break
            time.sleep(.03)
        self.assertEqual(self.service.request('GET', '/health/logging')['persisted_events'], 3)
        self.assertLess(time.monotonic() - start, 4.5)
        self.await_counts({'window': 3})

    def test_full_key_batch_flushes_before_sixty_second_interval(self):
        self.put('one', {'title': 'threshold'})
        self.wait()
        self.service.stop()
        self.service = Service(self.temp.name, '--workers', '1', log_flush=None)
        self.addCleanup(lambda: self.service.stop())
        start = time.monotonic()
        for n in range(256):
            self.assertTrue(self.query('threshold OR item' + str(n))['hits'])
            if n == 127: self.assertEqual(self.service.request('GET', '/health/logging')['persisted_events'], 0)
        until = time.monotonic() + 15
        found = 0
        while time.monotonic() < until:
            found = sum(len(self.hot(limit=100, offset=offset)['items']) for offset in [0, 100, 200])
            if found == 256: break
            time.sleep(.05)
        self.assertEqual(found, 256)
        self.assertLess(time.monotonic() - start, 30)
        self.assertEqual(self.service.request('GET', '/health/logging')['dropped_events'], 0)

    def test_fixed_utc_option_and_expired_batch_rejection(self):
        self.service.stop()
        self.service = Service(self.temp.name, '--log-timezone', 'UTC')
        self.addCleanup(lambda: self.service.stop())
        self.assertEqual(self.hot()['timezone'], 'UTC')
        message = {'type': 'search_logs', 'project': 'demo', 'identity': self.identity(), 'source': 'expired', 'sequence': 1, 'created_ms': int(time.time() * 1000) - 120000, 'entries': [{'text': 'old', 'day': time.strftime('%Y-%m-%d'), 'count': 1}]}
        self.assertEqual(self.service.control(message)['status'], 400)
        self.assertEqual(self.counts(), {})

    def test_hot_rules_before_paging_without_changing_counts(self):
        route = self.base + '/hot/rules'
        self.assertEqual(self.service.request('GET', route), {'rules': []})
        rules = {'rules': [{'text': '  NEW\t Promo ', 'weight': 5},
                           {'text': 'term11', 'weight': 11}, {'text': 'term01', 'blocked': True}]}
        saved = self.service.request('PUT', route, rules)
        rules['rules'][0]['text'] = 'new promo'
        self.assertEqual(saved, rules)
        self.assertEqual(self.service.request('GET', route), rules)
        self.assertEqual(self.hot()['items'], [{'text': 'term11', 'count': 0}, {'text': 'new promo', 'count': 0}])
        self.assertEqual(self.hot(limit=0)['items'], [])
        self.assertFalse(self.status()['search_log']['created'])
        day = time.strftime('%Y-%m-%d')
        natural = [{'text': 'term%02d' % n, 'day': day, 'count': 12 - n} for n in range(12)]
        self.assertEqual(self.service.control({'type': 'search_logs', 'project': 'demo',
            'identity': self.identity(), 'source': 'hot-test', 'sequence': 1,
            'created_ms': int(time.time() * 1000), 'entries': natural})['status'], 200)
        expected = [{'text': e['text'], 'count': e['count']} for e in natural]
        adjusted = [expected[0], expected[11], *expected[2:7], {'text': 'new promo', 'count': 0}, *expected[7:11]]
        self.await_counts({i['text']: i['count'] for i in adjusted}, limit=100)
        for options in [{}, {'period': 'today'}, {'period': 'week'}, {'period': 'day', 'date': day}]:
            self.assertEqual(self.hot(limit=100, **options)['items'], adjusted)
        for offset in range(len(adjusted) + 2):
            self.assertEqual(self.hot(offset=offset, limit=2)['items'], adjusted[offset:offset+2])
        self.assertEqual(self.hot(offset=10000)['items'], [])
        self.assertEqual(self.counts(period='yesterday'), {'term11': 0, 'new promo': 0})
        self.assertEqual(self.service.request('POST', self.base + '/suggest', {'query': 'new'})['items'], [])
        self.service.request('PUT', route, {'rules': []})
        self.assertEqual(self.hot(limit=100)['items'], expected)

    def test_hot_rule_validation_and_lifetime(self):
        route = self.base + '/hot/rules'
        entry = {'text': '推荐', 'weight': 1000000000}
        saved = {'rules': [entry]}
        self.service.request('PUT', route, saved)
        invalid = [{}, {'rules': 1}, {'rules': [entry] * 257}, {'rules': [entry, dict(entry, text=' 推荐 ')]},
                   {'rules': [], 'extra': True}]
        for bad in [0, -1, 1.5, True, 1000000001, None, '1']:
            invalid.append({'rules': [dict(entry, weight=bad)]})
        for bad in [None, {}, dict(entry, text=' '), dict(entry, text='x' * 181),
                    dict(entry, text='bad\0key'), dict(entry, blocked=True), dict(entry, extra=1),
                    {'text': 'a', 'blocked': False}, {'text': 'a', 'blocked': 1}]:
            invalid.append({'rules': [bad]})
        for body in invalid:
            with self.subTest(body=body):
                self.service.request('PUT', route, body, 400)
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.service.stop()
        self.service = Service(self.temp.name)
        self.assertEqual(self.service.request('GET', route), saved)
        self.assertEqual(self.counts(), {'推荐': 0})
        self.service.request('DELETE', self.base)
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.assertEqual(self.service.request('GET', route), {'rules': []})
        self.assertEqual(self.counts(), {})
        self.service.request('PUT', self.base, {'password': 'protected'})
        self.service.request('GET', route, expected=401)
        self.service.request('PUT', route, saved, 401)

    def test_hot_validation_and_no_recursive_counting(self):
        self.assertEqual(self.hot()['retention_days'], 30)
        self.assertEqual(self.hot()['timezone'], 'local')
        self.assertEqual(self.inject()['status'], 200)
        self.await_counts({'direct': 1})
        for _ in range(5): self.hot()
        self.assertEqual(self.counts(), {'direct': 1})
        for body in [{'period': 'bad'}, {'limit': 101}, {'offset': -1}, {'date': '2026-01-01'}, {'period': 'day', 'date': '2026-02-31'}, {'period': 'day', 'date': '2000-01-01'}, {'fields': []}]:
            self.service.request('POST', self.base + '/hot', body, 400)
        self.assertEqual(self.hot(limit=0)['items'], [])


class Dictionaries(unittest.TestCase):
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    add_fields = Integration.add_fields
    text_a = '星际蓝鲸号 1000000 nz\n'
    text_b = '量子云雀号 1000000 nz\n'

    def info(self, active=False):
        return self.service.request('GET', self.base + '/dictionary' + ('/active' if active else ''))

    def upload(self, text, expected=200):
        return self.service.request('PUT', self.base + '/dictionary', {'text': text}, expected)

    def tokens(self, text, **options):
        return self.service.request('POST', self.base + '/tokenize', {'text': text, **options})

    def reset(self):
        return self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})

    def rebuild(self, action):
        return self.service.request('POST', self.base + '/rebuild', {'action': action}, 202)

    def primary(self, text):
        return [x['text'] for x in self.tokens(text, mode='standard')['tokens'] if x['kind'] == 'primary']

    def test_pending_upload_does_not_activate_empty_index_or_restart(self):
        baseline = self.primary('星际蓝鲸号')
        self.assertNotEqual(baseline, ['星际蓝鲸号'])
        self.assertEqual(self.info()['active_version'], 'builtin')
        info = self.upload(self.text_a)
        self.assertTrue(info['pending'])
        self.assertEqual(self.info(True)['text'], '')
        self.assertEqual(self.primary('星际蓝鲸号'), baseline)
        self.service.stop()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.assertEqual(self.primary('星际蓝鲸号'), baseline)
        self.reset()
        active = self.info(True)
        self.assertEqual(active['text'], self.text_a)
        self.assertFalse(active['pending'])
        self.assertEqual(self.primary('星际蓝鲸号'), ['星际蓝鲸号'])
        self.put('one', {'title': '星际蓝鲸号'})
        self.wait()
        self.assertEqual(len(self.query('title:星际蓝鲸号')['hits']), 1)
        self.service.stop()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.assertEqual(self.info(True)['active_version'], active['active_version'])
        self.assertEqual(self.primary('星际蓝鲸号'), ['星际蓝鲸号'])
        self.assertEqual(len(self.query('星际蓝鲸号')['hits']), 1)

    def test_rebuild_freezes_source_and_cancel_preserves_online_dictionary(self):
        self.upload(self.text_a)
        self.reset()
        old = self.info(True)['active_version']
        self.upload(self.text_b)
        self.rebuild('begin')
        self.wait(mode='rebuilding')
        self.upload(self.text_a + '超级山猫号 1000000 nz\n')
        self.assertEqual(self.info(True)['active_version'], old)
        self.put('new', {'title': '量子云雀号'})
        self.rebuild('finish')
        self.wait(mode='normal')
        self.assertEqual(self.info(True)['text'], self.text_b)
        self.assertTrue(self.info()['pending'])
        self.assertEqual(self.primary('量子云雀号'), ['量子云雀号'])
        self.assertEqual(len(self.query('title:量子云雀号')['hits']), 1)
        self.rebuild('begin')
        self.wait(mode='rebuilding')
        self.rebuild('cancel')
        self.wait(mode='normal')
        self.assertEqual(self.info(True)['text'], self.text_b)
        self.assertTrue(self.info()['pending'])
        self.assertEqual(len(self.query('量子云雀号')['hits']), 1)

    def test_clear_and_direct_file_edits_only_activate_at_reset(self):
        self.upload(self.text_a)
        self.reset()
        source = Path(self.temp.name) / 'projects/demo/dict.txt'
        source.write_text(self.text_b)
        self.assertEqual(self.primary('星际蓝鲸号'), ['星际蓝鲸号'])
        self.reset()
        self.assertEqual(self.primary('量子云雀号'), ['量子云雀号'])
        source.unlink()
        self.reset()
        self.assertEqual(self.info(True)['text'], self.text_b)
        self.assertFalse(self.info()['source_exists'])
        self.service.request('DELETE', self.base + '/dictionary')
        self.assertEqual(self.info(True)['text'], self.text_b)
        self.reset()
        self.assertEqual(self.info(True)['active_version'], 'builtin')
        self.assertNotEqual(self.primary('量子云雀号'), ['量子云雀号'])

    def test_validation_and_project_isolation(self):
        self.upload(self.text_a)
        for text in ['# comment only\n', '坏词 -1 n\n', '坏词 1 toolong\n', '词 1 n extra\n', '词\x00 1 n\n']:
            self.upload(text, 400)
            self.assertEqual(self.info()['text'], self.text_a)
        self.service.request('PUT', '/api/v1/projects/other', {'fields': FIELDS}, 201)
        self.assertEqual(self.service.request('GET', '/api/v1/projects/other/dictionary')['text'], '')
        self.put('old', {'title': '保留文档'})
        self.wait()
        source = Path(self.temp.name) / 'projects/demo/dict.txt'
        source.write_text('非法 -100 n\n')
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'}, 400)
        self.assertEqual(len(self.query()['hits']), 1)
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 400)
        self.assertEqual(self.status()['mode'], 'normal')
        source.unlink()
        source.symlink_to(Path(self.temp.name) / 'server.log')
        self.service.request('GET', self.base + '/dictionary', expected=503)

    def test_snapshots_survive_archive_and_reader_lease_then_are_collected(self):
        self.upload(self.text_a)
        self.reset()
        old = self.info(True)['active_version']
        project = Path(self.temp.name) / 'projects/demo'
        state = self.status()
        self.service.stop()
        self.service = Service(self.temp.name, '--archive-documents', '1', '--archive-bytes', '0')
        self.addCleanup(lambda: self.service.stop())
        self.put('one', {'title': '星际蓝鲸号'})
        until = time.monotonic() + 20
        while self.status()['archive']['count'] == 0 and time.monotonic() < until:
            time.sleep(.05)
        self.assertEqual(self.status()['archive']['count'], 1)
        self.assertEqual(self.info(True)['active_version'], old)
        self.assertEqual(len(self.query('星际蓝鲸号')['hits']), 1)
        generation = self.service.metadata(project / 'metadata.sqlite3').execute("SELECT active_generation FROM databases WHERE name='db'").fetchone()[0]
        lease = project / ('reader.db.g' + str(generation) + '.lock')
        with lease.open('r+b') as handle:
            fcntl.flock(handle, fcntl.LOCK_SH)
            self.upload(self.text_b)
            self.reset()
            self.assertEqual(self.primary('量子云雀号'), ['量子云雀号'])
            self.assertTrue((project / ('.dict-' + old + '.txt')).is_file())
            time.sleep(1.2)
            self.assertTrue((project / ('.dict-' + old + '.txt')).is_file())
        until = time.monotonic() + 15
        while (project / ('.dict-' + old + '.txt')).exists() and time.monotonic() < until:
            time.sleep(.05)
        self.assertFalse((project / ('.dict-' + old + '.txt')).exists())
        self.assertTrue((project / ('.dict-' + self.info(True)['active_version'] + '.txt')).is_file())

    def test_rebuild_snapshot_persists_across_restart_and_source_change(self):
        self.upload(self.text_a)
        self.rebuild('begin')
        self.wait(mode='rebuilding')
        self.upload(self.text_b)
        self.service.stop()
        self.service = Service(self.temp.name)
        self.addCleanup(lambda: self.service.stop())
        self.assertEqual(self.info(True)['active_version'], 'builtin')
        self.put('one', {'title': '星际蓝鲸号'})
        self.rebuild('finish')
        self.wait(mode='normal')
        self.assertEqual(self.info(True)['text'], self.text_a)
        self.assertTrue(self.info()['pending'])
        self.assertEqual(len(self.query('星际蓝鲸号')['hits']), 1)
        self.assertEqual(self.primary('星际蓝鲸号'), ['星际蓝鲸号'])

    def test_diagnostic_offsets_and_custom_mixed_parser_use_active_snapshot(self):
        self.upload(self.text_a)
        self.reset()
        tokens = self.tokens('ABC 星际蓝鲸号', mode='standard')['tokens']
        word = next(x for x in tokens if x['text'] == '星际蓝鲸号')
        self.assertEqual((word['offset'], word['length'], word['char_offset'], word['char_length']), (4, 15, 4, 5))
        self.assertEqual((word['origin'], word['pos']), ('dictionary', 'nz'))
        self.assertEqual(tokens[0]['term'], 'abc')
        for body in [{'text': 'x', 'mode': 'bad'}, {'text': 3}, {'text': 'x', 'dictionary': 'pending'}, {'text': 'x' * 65537}]:
            self.service.request('POST', self.base + '/tokenize', body, 400)
        self.add_fields([{'name': 'custom', 'type': 'string', 'tokenizer': 'full'}])
        self.put('one', {'title': '星际蓝鲸号', 'custom': 'else'})
        self.wait()
        self.assertEqual(len(self.query('星际蓝鲸号')['hits']), 1)
        self.assertEqual(len(self.query('title:星际蓝鲸号')['hits']), 1)


class Synonyms(unittest.TestCase):
    base = "/api/v1/projects/demo"
    setUp = Integration.setUp
    status = Integration.status
    wait = Integration.wait
    put = Integration.put
    query = Integration.query
    canonical_schema = Integration.canonical_schema
    add_fields = Integration.add_fields
    seed_internal = Integration.seed_internal
    retired_delta = Integration.retired_delta

    def mutate(self, method, body=None, suffix=''):
        result = self.service.request(method, self.base + '/synonyms' + suffix, body, 202)
        self.wait()
        return result

    def table(self):
        return self.service.request('GET', self.base + '/synonyms')['synonyms']

    def native_table(self, name):
        result = subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'read', str(Path(self.temp.name) / 'projects/demo' / name)], check=True, capture_output=True, timeout=10)
        return json.loads(result.stdout)['synonyms']

    def test_management_normalization_direction_and_idempotent_deletion(self):
        route = self.base + '/synonyms'
        self.mutate('POST', {'synonyms': {' Phone ': ['Mobile', 'mobile', 'phone'], '其他': ['词语']}})
        self.assertEqual(self.table(), {'phone': ['mobile'], '其他': ['词语']})
        self.assertEqual(self.service.request('GET', route + '/PHONE')['synonyms'], ['mobile'])
        self.service.request('GET', route + '/mobile', expected=404)
        self.assertFalse((Path(self.temp.name) / 'projects/demo/db_a').exists())
        self.mutate('POST', {'synonyms': {'phone': ['handset']}})
        self.assertEqual(self.table()['phone'], ['handset', 'mobile'])
        self.mutate('POST', {'action': 'remove', 'synonyms': {'phone': [' PHONE ']}})
        self.assertEqual(self.table()['phone'], ['handset', 'mobile'])
        self.mutate('POST', {'action': 'set', 'synonyms': {'phone': ['new'], 'other': ['value']}})
        self.assertEqual(self.table()['phone'], ['new'])
        self.mutate('POST', {'action': 'remove', 'synonyms': {'other': [], 'phone': ['new']}})
        self.assertNotIn('phone', self.table()); self.assertNotIn('other', self.table())
        self.mutate('PUT', {'synonyms': ['mobile', 'handset']}, '/phone')
        self.mutate('DELETE', {}, '/phone/mobile')
        self.mutate('DELETE', {}, '/phone/mobile')
        self.assertEqual(self.table()['phone'], ['handset'])
        self.mutate('DELETE', {}, '/phone')
        self.mutate('PUT', {'synonyms': {'a': ['b']}})
        self.assertEqual(self.table(), {'a': ['b']})
        self.mutate('DELETE', {})
        self.assertEqual(self.table(), {})
        self.assertEqual(self.native_table('db'), {})
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            self.assertEqual(db.execute('SELECT count(*) FROM queue').fetchone()[0], 0)
            self.assertFalse(any('synonym' in row[0] for row in db.execute("SELECT name FROM sqlite_master WHERE type='table'")))

    def test_global_field_default_weight_disable_and_exact_id_filters(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'original', 'title': 'alpha', 'tag': 'alpha'},
            {'id': 'expanded', 'title': 'beta', 'tag': 'beta'},
            {'id': 'alpha', 'body': 'beta'},
        ], 202)
        self.mutate('POST', {'synonyms': {'alpha': ['beta'], 'xsrawa': ['beta']}})
        hits = self.query('title:alpha')['hits']
        self.assertEqual([hit['fields']['id'] for hit in hits], ['original', 'expanded'])
        self.assertGreater(hits[0]['weight'], hits[1]['weight'])
        self.assertEqual({h['fields']['id'] for h in self.query('alpha')['hits']}, {'original', 'expanded', 'alpha'})
        for query in ('alpha', 'title:alpha', '~alpha'):
            self.assertEqual([h['fields']['id'] for h in self.query(query, synonyms=False)['hits']], ['original'])
        hits = {hit['fields']['id']: hit for hit in self.query('title:alpha', synonym_weight=0)['hits']}
        self.assertEqual(hits['expanded']['weight'], 0)
        self.assertGreater(hits['original']['weight'], 0)
        self.assertEqual({h['fields']['id'] for h in self.query('tag:ALPHA')['hits']}, {'original', 'expanded'})
        self.assertEqual([h['fields']['id'] for h in self.query('id:alpha')['hits']], ['alpha'])
        self.assertEqual([h['fields']['id'] for h in self.query(extras=[{'op': 'filter', 'field': 'tag', 'term': 'alpha'}])['hits']], ['original'])

    def test_chinese_multiword_sources_targets_and_literal_boolean_words(self):
        self.service.request('POST', self.base + '/documents', [
            {'id': 'cn', 'title': '移动电话'}, {'id': 'phrase', 'title': 'cell phone'},
            {'id': 'single', 'title': 'smartphone'}, {'id': 'injection', 'title': 'alpha'},
            {'id': 'literal', 'title': 'alpha or beta'},
        ], 202)
        self.mutate('PUT', {'synonyms': {'手机': ['移动电话', 'cell phone'], 'mobile phone': ['smartphone'], 'trigger': ['alpha OR beta']}})
        self.assertEqual({h['fields']['id'] for h in self.query('手机')['hits']}, {'cn', 'phrase'})
        self.assertEqual({h['fields']['id'] for h in self.query('title:手机')['hits']}, {'cn', 'phrase'})
        self.assertEqual([h['fields']['id'] for h in self.query('mobile phone')['hits']], ['single'])
        self.assertEqual([h['fields']['id'] for h in self.query('title:(mobile phone)')['hits']], ['single'])
        self.assertEqual([h['fields']['id'] for h in self.query('trigger')['hits']], ['literal'])

    def test_custom_tokenizers_and_mixed_default_queries_expand_using_field_rules(self):
        self.add_fields([{'name': 'full', 'index': True, 'index_field': True, 'tokenizer': 'full'},
                         {'name': 'split', 'index_field': True, 'tokenizer': 'split(|)'},
                         {'name': 'fixed', 'index_field': True, 'tokenizer': 'xlen(2)'}])
        self.service.request('POST', self.base + '/documents', [
            {'id': 'whole', 'full': 'cell phone'}, {'id': 'split', 'split': 'gamma|delta'},
            {'id': 'fixed', 'fixed': 'abcd'}, {'id': 'default', 'title': 'beta'},
        ], 202)
        self.mutate('PUT', {'synonyms': {'mobile': ['cell phone'], 'alias': ['gamma|delta'], 'xy': ['abcd'], 'alpha': ['beta']}})
        for query, expected in [('full:mobile', {'whole'}), ('mobile', {'whole'}), ('split:alias', {'split'}), ('fixed:xy', {'fixed'}), ('alpha', {'default'})]:
            self.assertEqual({h['fields']['id'] for h in self.query(query)['hits']}, expected, query)
            self.assertEqual(self.query(query, synonyms=False)['hits'], [])

    def test_union_removal_clear_and_text_export_cover_both_components(self):
        self.seed_internal('db_a', [{'id': 'old', 'title': 'archived'}])
        root = Path(self.temp.name) / 'projects/demo'
        fixture = str(Path(BINARY).parent / 'index_fixture')
        for name, table in [('db', {'phone': ['left', 'shared']}), ('db_a', {'phone': ['right', 'shared']})]:
            subprocess.run([fixture, 'write', str(root / name), json.dumps(table)], check=True, capture_output=True)
        self.assertEqual(self.table(), {'phone': ['left', 'right', 'shared']})
        self.mutate('DELETE', {}, '/phone/shared')
        self.assertEqual(self.table()['phone'], ['left', 'right'])
        self.mutate('PUT', {'synonyms': ['latest']}, '/phone')
        self.assertEqual(self.native_table('db'), {})
        self.assertEqual(self.native_table('db_a'), {'phone': ['latest']})
        with urllib.request.urlopen(f'http://127.0.0.1:{self.service.port}' + self.base + '/synonyms?format=text') as response:
            self.assertEqual(response.read(), b'phone\tlatest\n')
        self.mutate('DELETE', {})
        self.assertEqual(self.native_table('db'), {}); self.assertEqual(self.native_table('db_a'), {})

    def test_online_rebuild_uses_latest_complete_table_and_later_updates(self):
        self.put('old', {'title': 'handset'}); self.wait()
        self.mutate('POST', {'synonyms': {'phone': ['mobile']}})
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('new', {'title': 'handset'})
        self.mutate('POST', {'synonyms': {'phone': ['handset']}})
        self.mutate('DELETE', {}, '/phone/mobile')
        self.assertEqual([h['fields']['id'] for h in self.query('phone')['hits']], ['old'])
        subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'write', str(Path(self.temp.name) / 'projects/demo/db_re'), '{"phone":["mobile"]}'], check=True, capture_output=True)
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['smartphone']}}, 202)
        self.wait(mode='normal')
        self.assertEqual(self.table(), {'phone': ['handset', 'smartphone']})
        self.assertEqual([h['fields']['id'] for h in self.query('phone')['hits']], ['new'])
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.mutate('DELETE', {}, '/phone/handset')
        self.service.request('POST', self.base + '/rebuild', {'action': 'cancel'}, 202)
        self.wait(mode='normal')
        self.assertEqual(self.table(), {'phone': ['smartphone']})

    def test_reset_preserves_pending_configuration_but_discards_document_queue(self):
        self.service.stop(); self.service = Service(self.temp.name, '--importers', '1')
        other = '/api/v1/projects/busy'
        self.service.request('PUT', other, {'fields': FIELDS}, 201)
        directory = Path(self.temp.name) / 'projects/busy'
        with (directory / 'publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_SH)
            self.service.request('PUT', other + '/documents/occupied', {'title': 'occupies importer slot'}, 202)
            until = time.monotonic() + 10
            while time.monotonic() < until:
                with closing(sqlite3.connect(f'file:{directory}/metadata.sqlite3?mode=ro', uri=True)) as db:
                    nonce = db.execute("SELECT writer_nonce FROM databases WHERE name='db'").fetchone()[0]
                if nonce: break
                time.sleep(.03)
            self.assertTrue(nonce)
            self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['handset']}}, 202)
            self.put('discarded', {'title': 'handset'})
            with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
                self.assertEqual(db.execute("SELECT count(*) FROM queue WHERE kind='synonyms'").fetchone()[0], 1)
            result = self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
            self.assertEqual(result['discarded'], {'operations': 1, 'documents': 1})
            self.assertEqual(self.table(), {'phone': ['handset']})
            self.assertEqual(self.query()['hits'], [])
        self.put('fresh', {'title': 'handset'}); self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query('phone')['hits']], ['fresh'])

    def test_queued_changes_survive_archive_publication_in_original_order(self):
        self.service.request('POST', self.base + '/documents', [{'id': 'a', 'title': 'beta'}, {'id': 'b', 'title': 'beta'}], 202)
        self.mutate('POST', {'synonyms': {'alpha': ['beta']}})
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('r+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.service.stop(); self.service = Service(self.temp.name, '--archive-documents', '2', '--archive-bytes', '0')
            self.service.request('PUT', self.base + '/synonyms/alpha', {'synonyms': ['gamma']}, 202)
            with (project / 'publish.lock').open('r+b') as gate:
                fcntl.flock(gate, fcntl.LOCK_SH)
                fcntl.flock(writer, fcntl.LOCK_UN)
                until = time.monotonic() + 10
                while self.status()['mode'] != 'publishing' and time.monotonic() < until: time.sleep(.03)
                self.assertEqual(self.status()['mode'], 'publishing')
                self.service.request('POST', self.base + '/synonyms', {'synonyms': {'alpha': ['delta']}}, 202)
                self.assertEqual(self.table(), {'alpha': ['beta']})
        state = self.wait(mode='normal')
        self.assertEqual(state['archive']['count'], 1)
        self.assertEqual(self.table(), {'alpha': ['delta', 'gamma']})
        self.assertEqual(self.query('alpha')['hits'], [])
        self.put('fresh', {'title': 'gamma'}); self.wait()
        self.assertEqual([h['fields']['id'] for h in self.query('alpha')['hits']], ['fresh'])

    def test_interrupted_two_component_update_replays_without_stale_relations(self):
        self.seed_internal('db_a', [{'id': 'old', 'title': 'archived'}])
        self.mutate('POST', {'synonyms': {'phone': ['old']}})
        project = Path(self.temp.name) / 'projects/demo'
        fixture = str(Path(BINARY).parent / 'index_fixture')
        subprocess.run([fixture, 'write', str(project / 'db'), '{"phone":["stale"]}'], check=True, capture_output=True)
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            sequence = self.service.request('PUT', self.base + '/synonyms/phone', {'synonyms': ['latest']}, 202)['sequence']
            self.service.stop()
            with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db:
                layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0])
            subprocess.run([fixture, 'replace', str(project / 'db_a'), '{"phone":["latest"]}'], check=True, capture_output=True)
            (project / 'db.pending').write_text(json.dumps({'delta': layout['delta'], 'sequence': sequence}))
            self.service = Service(self.temp.name)
            self.service.request('GET', self.base + '/synonyms', expected=503)
        self.wait()
        self.assertEqual(self.table(), {'phone': ['latest']})
        self.assertEqual(self.native_table('db'), {})
        self.assertEqual(self.native_table('db_a'), {'phone': ['latest']})
        self.assertFalse((project / 'db.pending').exists())

    def test_list_pagination_and_validation_do_not_poison_queue(self):
        self.mutate('PUT', {'synonyms': {key: ['target'] for key in ('aaa', 'aab', 'aac', 'other')}})
        first = self.service.request('GET', self.base + '/synonyms?prefix=aa&limit=2')
        self.assertEqual(first, {'synonyms': {'aaa': ['target'], 'aab': ['target']}, 'next': 'aab'})
        second = self.service.request('GET', self.base + '/synonyms?prefix=aa&limit=2&after=' + first['next'])
        self.assertEqual(second, {'synonyms': {'aac': ['target']}})
        accepted = self.status()['accepted']
        for body in ({'synonyms': {'bad': [3]}}, {'synonyms': {'a': ['b']}, 'field': 'title'},
                     {'synonyms': {'A': ['b'], 'a': ['c']}}, {'synonyms': {'bad\t': ['x']}}):
            self.service.request('POST', self.base + '/synonyms', body, 400)
        for suffix in ('?limit=0', '?limit=1001', '?limit=no', '?limit=1&limit=2', '?field=title', '?format=text&limit=1'):
            self.service.request('GET', self.base + '/synonyms' + suffix, expected=400)
        for options in ({'synonyms': 1}, {'synonym_weight': -1}, {'synonym_weight': 11}, {'synonym_weight': '0.8'}):
            self.service.request('POST', self.base + '/search', {'query': 'aaa', **options}, 400)
        self.assertEqual(self.status()['accepted'], accepted)
        self.assertEqual(self.status()['error'], '')


class AutoArchive(unittest.TestCase):
    base = '/api/v1/projects/demo'
    status = Integration.status
    put = Integration.put
    query = Integration.query

    def start(self, *options):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-archive-')
        self.addCleanup(self.temp.cleanup)
        self.service = Service(self.temp.name, '--import-idle-ms', '0', *options)
        self.addCleanup(lambda: self.service.stop())
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.project = Path(self.temp.name) / 'projects/demo'

    def restart(self, *options):
        self.service.stop()
        self.service = Service(self.temp.name, '--import-idle-ms', '0', *options)

    def wait(self, archives=0):
        until = time.monotonic() + 20
        while time.monotonic() < until:
            state = self.status()
            self.assertFalse(state['error'], state)
            if state['applied'] >= state['accepted'] and state['mode'] == 'normal' and state['archive']['count'] >= archives:
                return state
            time.sleep(.03)
        self.fail(str(state))

    def native(self, name):
        result = subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'read', str(self.project / name)],
                                check=True, capture_output=True, timeout=10)
        return json.loads(result.stdout)

    def test_first_and_successive_compaction_preserve_unique_ids_and_synonyms(self):
        self.start('--archive-documents', '3', '--archive-bytes', '0')
        self.assertFalse((self.project / 'db_a').exists())
        subprocess.run([str(Path(BINARY).parent / 'index_fixture'), 'write', str(self.project / 'db'), '{"phone":["mobile"]}'], check=True, capture_output=True)
        self.service.request('POST', self.base + '/documents', [{'id': x, 'title': 'first ' + x} for x in 'abc'], 202)
        self.wait(1)
        self.assertEqual(self.native('db_a'), {'documents': 3, 'synonyms': {'phone': ['mobile']}})
        self.assertEqual(self.native('db')['documents'], 0)
        self.put('a', {'title': 'replacement'})
        self.service.request('DELETE', self.base + '/documents/b', {}, 202)
        self.service.request('POST', self.base + '/documents', [{'id': x, 'title': 'next ' + x} for x in 'de'], 202)
        self.wait(2)
        self.assertEqual({hit['fields']['id'] for hit in self.query()['hits']}, set('acde'))
        self.assertEqual(self.query('first a')['hits'], [])
        self.assertEqual(self.native('db_a'), {'documents': 4, 'synonyms': {'phone': ['mobile']}})
        self.assertEqual(self.native('db')['documents'], 0)

    def test_byte_threshold_disable_and_configuration_after_restart(self):
        self.start('--archive-documents', '0', '--archive-bytes', '1')
        self.put('a', {'title': 'capacity trigger'})
        self.wait(1)
        self.restart('--archive-documents', '0', '--archive-bytes', '0')
        self.put('b', {'title': 'retained realtime'})
        self.put('c', {'title': 'retained realtime'})
        state = self.wait(1)
        self.assertEqual(state['archive']['realtime_documents'], 2)
        self.assertGreater(state['archive']['realtime_bytes'], 0)
        self.assertFalse(state['archive']['due'])
        time.sleep(1.3)
        self.assertEqual(self.status()['archive']['count'], 1)
        self.restart('--archive-documents', '2', '--archive-bytes', '0')
        self.wait(2)
        self.assertEqual({hit['fields']['id'] for hit in self.query()['hits']}, set('abc'))

    def test_writes_before_and_during_publication_survive_generation_rebase(self):
        self.start('--archive-documents', '0', '--archive-bytes', '0')
        self.service.request('POST', self.base + '/documents', [{'id': x, 'title': 'source'} for x in 'abc'], 202)
        self.wait()
        with (self.project / 'db.import.lock').open('r+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.restart('--archive-documents', '3', '--archive-bytes', '0')
            self.put('d', {'title': 'queued before archive'})
            with (self.project / 'publish.lock').open('r+b') as gate:
                fcntl.flock(gate, fcntl.LOCK_SH)
                fcntl.flock(writer, fcntl.LOCK_UN)
                until = time.monotonic() + 10
                while self.status()['mode'] != 'publishing' and time.monotonic() < until: time.sleep(.03)
                self.assertEqual(self.status()['mode'], 'publishing')
                self.put('e', {'title': 'queued during publication'})
                self.assertEqual({hit['fields']['id'] for hit in self.query()['hits']}, set('abc'))
                self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 409)
        self.wait(1)
        self.assertEqual({hit['fields']['id'] for hit in self.query()['hits']}, set('abcde'))
        self.assertEqual(self.native('db_a')['documents'] + self.native('db')['documents'], 5)

    def test_reset_interrupts_archive_publication_and_discards_queued_documents(self):
        self.start('--archive-documents', '0', '--archive-bytes', '0')
        self.service.request('POST', self.base + '/documents', [{'id': x, 'title': 'source'} for x in 'abc'], 202)
        self.wait()
        with (self.project / 'db.import.lock').open('r+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            self.restart('--archive-documents', '3', '--archive-bytes', '0')
            with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
                with (self.project / 'publish.lock').open('r+b') as gate:
                    fcntl.flock(gate, fcntl.LOCK_SH)
                    fcntl.flock(writer, fcntl.LOCK_UN)
                    until = time.monotonic() + 10
                    while self.status()['mode'] != 'publishing' and time.monotonic() < until: time.sleep(.03)
                    self.assertEqual(self.status()['mode'], 'publishing')
                    coordinator = json.loads((Path(self.temp.name) / 'processes.json').read_text())['coordinator']
                    output = subprocess.check_output(['ps', '-ww', '-axo', 'pid=,ppid=,args='], text=True)
                    children = [int(parts[0]) for line in output.splitlines()
                                if len(parts := line.split(None, 2)) == 3 and int(parts[1]) == coordinator
                                and parts[2].strip().startswith('xunsearch2: importer ')
                                and parts[2].strip().endswith(' demo/db')]
                    self.assertEqual(len(children), 1, '\n'.join(line for line in output.splitlines()
                        if len(parts := line.split(None, 2)) == 3 and int(parts[1]) == coordinator))
                    os.kill(children[0], signal.SIGSTOP)
                    def resume_if_alive():
                        try: os.kill(children[0], signal.SIGCONT)
                        except ProcessLookupError: pass
                    self.addCleanup(resume_if_alive)
                    self.put('queued', {'title': 'discarded'})
                    reset = pool.submit(self.service.request, 'POST', self.base + '/rebuild', {'action': 'reset'})
                    time.sleep(.1)
                self.assertEqual(reset.result(timeout=10)['result'], 'reset')
        self.assertEqual(self.query()['hits'], [])
        self.put('fresh', {'title': 'after reset'})
        self.wait()
        self.assertEqual([hit['fields']['id'] for hit in self.query()['hits']], ['fresh'])
        time.sleep(1.3)
        self.assertEqual(self.status()['archive']['count'], 0)
        self.assertFalse((self.project / 'db_a').exists())

    def test_only_one_archive_actor_while_other_project_imports_continue(self):
        self.start('--archive-documents', '0', '--archive-bytes', '0')
        other = '/api/v1/projects/other'
        self.service.request('PUT', other, {'fields': FIELDS}, 201)
        for base in (self.base, other):
            self.service.request('POST', base + '/documents', [{'id': x, 'title': 'source'} for x in 'abc'], 202)
        self.wait()
        until = time.monotonic() + 10
        while time.monotonic() < until:
            state = self.service.request('GET', other + '/status')
            if state['accepted'] == state['applied']: break
            time.sleep(.03)
        with (self.project / 'db.import.lock').open('r+b') as first, (Path(self.temp.name) / 'projects/other/db.import.lock').open('r+b') as second:
            fcntl.flock(first, fcntl.LOCK_EX); fcntl.flock(second, fcntl.LOCK_EX)
            self.restart('--archive-documents', '3', '--archive-bytes', '0')
            with (self.project / 'publish.lock').open('r+b') as gate:
                fcntl.flock(gate, fcntl.LOCK_SH)
                fcntl.flock(first, fcntl.LOCK_UN)
                until = time.monotonic() + 10
                while self.status()['mode'] != 'publishing' and time.monotonic() < until: time.sleep(.03)
                self.assertEqual(self.status()['mode'], 'publishing')
                self.service.request('PUT', other + '/documents/d', {'title': 'parallel import'}, 202)
                fcntl.flock(second, fcntl.LOCK_UN)
                until = time.monotonic() + 10
                while time.monotonic() < until:
                    state = self.service.request('GET', other + '/status')
                    if state['accepted'] == state['applied']: break
                    time.sleep(.03)
                self.assertEqual(state['accepted'], state['applied'])
                self.assertEqual(state['mode'], 'normal')
                self.assertEqual(state['archive']['count'], 0)
                self.assertEqual(self.service.request('GET', other + '/documents/d')['id'], 'd')
        self.wait(1)
        until = time.monotonic() + 15
        while time.monotonic() < until:
            state = self.service.request('GET', other + '/status')
            if state['archive']['count'] == 1 and state['mode'] == 'normal': break
            time.sleep(.03)
        self.assertEqual(state['archive']['count'], 1)

    def test_restart_resumes_reserved_compaction_without_queue(self):
        import uuid
        self.start('--archive-documents', '0', '--archive-bytes', '0')
        self.service.request('POST', self.base + '/documents', [{'id': x, 'title': 'source'} for x in 'abc'], 202)
        self.wait()
        self.service.stop()
        with closing(sqlite3.connect(self.project / 'metadata.sqlite3')) as db, db:
            encoded, generation, sequence = db.execute("SELECT layout,next_generation,applied FROM databases WHERE name='db'").fetchone()
            layout = json.loads(encoded)
            layout['archive_job'] = {'generation': generation, 'delta': uuid.uuid4().hex, 'archive': uuid.uuid4().hex, 'sequence': sequence}
            db.execute("UPDATE databases SET layout=?,mode='archiving',next_generation=next_generation+1,writer_nonce='' WHERE name='db'", (json.dumps(layout),))
        self.service = Service(self.temp.name, '--archive-documents', '0', '--archive-bytes', '0')
        self.wait(1)
        self.assertEqual({hit['fields']['id'] for hit in self.query()['hits']}, set('abc'))
        self.assertEqual(self.native('db_a')['documents'], 3)
        self.assertEqual(self.native('db')['documents'], 0)


class PublicationRecovery(unittest.TestCase):
    base = '/api/v1/projects/demo'
    status = Integration.status
    put = Integration.put
    query = Integration.query
    start = AutoArchive.start
    restart = AutoArchive.restart
    wait = AutoArchive.wait
    native = AutoArchive.native

    def frozen_publication(self, kind):
        self.start('--archive-documents', '0', '--archive-bytes', '0')
        self.service.request('PUT', self.base + '/dictionary', {'text': '星际蓝鲸号 1000000 nz\n'})
        self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['mobile']}}, 202)
        self.service.request('POST', self.base + '/documents',
                             [{'id': key, 'title': 'original ' + key} for key in ['a', 'b', 'keep']], 202)
        self.wait()
        self.restart('--archive-documents', '3', '--archive-bytes', '0'); self.wait(1)
        self.restart('--archive-documents', '0', '--archive-bytes', '0')
        self.put('a', {'title': 'updated a'})
        self.service.request('DELETE', self.base + '/documents/b', {}, 202)
        self.put('c', {'title': 'current c'}); self.wait(1)
        self.assertEqual(self.native('db_a')['documents'], 1)
        self.assertEqual(self.native('db')['documents'], 2)
        if kind == 'rebuild':
            self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
            self.service.request('POST', self.base + '/documents', [
                {'id': 'a', 'title': 'rebuilt a'}, {'id': 'd', 'title': 'rebuilt d'},
                {'id': 'pre', 'title': 'before finish'}], 202)
            Integration.wait(self, mode='rebuilding')
            gate = (self.project / 'publish.lock').open('r+b')
            fcntl.flock(gate, fcntl.LOCK_SH)
            self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
        else:
            with (self.project / 'db.import.lock').open('r+b') as writer:
                fcntl.flock(writer, fcntl.LOCK_EX)
                self.restart('--archive-documents', '2', '--archive-bytes', '0')
                self.put('pre', {'title': 'before archive'})
                gate = (self.project / 'publish.lock').open('r+b')
                fcntl.flock(gate, fcntl.LOCK_SH)
        try:
            until = time.monotonic() + 15
            while self.status()['mode'] != 'publishing' and time.monotonic() < until:time.sleep(.03)
            self.assertEqual(self.status()['mode'], 'publishing')
            self.put('post', {'title': 'after publication'})
            self.put('a', {'title': 'last accepted a'})
            self.service.request('DELETE', self.base + '/documents', {'ids': ['keep']}, 202)
            self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['handset']}}, 202)
            self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'a', 'c', 'keep'})
            self.service.stop()
        finally:gate.close()
        with closing(sqlite3.connect(self.project / 'metadata.sqlite3')) as db:
            layout, accepted = db.execute("SELECT layout,accepted FROM databases WHERE name='db'").fetchone()
        plan = json.loads(layout)['publication']
        self.assertEqual(plan['kind'], kind)
        self.assertEqual(len(plan['moves']), 4)
        return self.project, plan, accepted

    def clone(self, source, plan, moved=0):
        temp = tempfile.TemporaryDirectory(prefix='xs2-pub-')
        self.addCleanup(temp.cleanup)
        self.addCleanup(lambda: self.service.stop())
        self.project = Path(temp.name) / 'projects/demo'
        self.project.parent.mkdir()
        shutil.copytree(source, self.project)
        for move in plan['moves'][:moved]:
            (self.project / move['from']).rename(self.project / move['to'])
        return temp.name

    def check_recovered(self, kind, accepted):
        state = self.wait(2 if kind == 'archive' else 1)
        self.assertEqual(state['accepted'], accepted)
        self.assertEqual(state['applied'], accepted)
        expected = {'a', 'c', 'pre', 'post'} if kind == 'archive' else {'a', 'd', 'pre', 'post'}
        result = self.query()
        self.assertEqual({h['fields']['id'] for h in result['hits']}, expected)
        self.assertEqual(len(result['hits']), 4)
        self.assertEqual(self.service.request('GET', self.base + '/documents/a')['fields']['title'], 'last accepted a')
        self.assertEqual(self.native('db_a')['documents'] + self.native('db')['documents'], 4)
        self.assertEqual(self.service.request('GET', self.base + '/synonyms')['synonyms'], {'phone': ['handset', 'mobile']})
        self.assertNotEqual(self.service.request('GET', self.base + '/dictionary')['active_version'], 'builtin')
        tokens = self.service.request('POST', self.base + '/tokenize', {'text': '星际蓝鲸号'})['tokens']
        self.assertTrue(any(t['text'] == '星际蓝鲸号' for t in tokens))

    def move_prefix_matrix(self, kind):
        source, plan, accepted = self.frozen_publication(kind)
        for moved in range(len(plan['moves']) + 1):
            with self.subTest(kind=kind, completed_moves=moved):
                root = self.clone(source, plan, moved)
                with (self.project / 'db.import.lock').open('r+b') as lock:
                    fcntl.flock(lock, fcntl.LOCK_EX)
                    self.service = Service(root, '--archive-documents', '0', '--archive-bytes', '0')
                    self.assertEqual(self.status()['mode'], 'publishing')
                    self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'a', 'c', 'keep'})
                self.check_recovered(kind, accepted)
                self.service.stop()

    def test_archive_recovers_after_every_move_and_before_sql_acknowledgement(self):
        self.move_prefix_matrix('archive')

    def test_rebuild_recovers_after_every_move_and_before_sql_acknowledgement(self):
        self.move_prefix_matrix('rebuild')

    def wait_for_publication_error(self, mode, accepted):
        until = time.monotonic() + 15
        while time.monotonic() < until:
            state = self.status()
            if state['error']:
                self.assertEqual(state['mode'], mode)
                self.assertEqual(state['accepted'], accepted)
                self.assertLess(state['applied'], accepted)
                return
            time.sleep(.03)
        self.fail(str(state))

    def test_rebuild_synonym_copy_failure_keeps_old_view_and_pending_updates(self):
        self.start('--archive-documents', '0', '--archive-bytes', '0')
        self.put('old', {'title': 'online'})
        self.service.request('POST', self.base + '/synonyms', {'synonyms': {'phone': ['mobile']}}, 202)
        self.wait()
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.put('new', {'title': 'mobile'})
        Integration.wait(self, mode='rebuilding')
        # Block the native writable open for synonym copying, after db_re is complete.
        with (self.project / 'db.import.lock').open('r+b') as writer:
            fcntl.flock(writer, fcntl.LOCK_EX)
            lock = self.project / 'db_re/flintlock'
            lock.unlink()
            lock.mkdir()
            self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
            self.service.request('DELETE', self.base + '/documents/new', expected=202)
            last = self.put('new', {'title': 'mobile replacement'})
        self.wait_for_publication_error('finishing', last['sequence'])
        self.assertEqual([h['fields']['id'] for h in self.query()['hits']], ['old'])
        self.assertEqual(self.native('db_re')['synonyms'], {})
        lock.rmdir()
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.assertEqual(self.wait()['applied'], last['sequence'])
        self.assertEqual([h['fields']['title'] for h in self.query('phone')['hits']], ['mobile replacement'])
        self.assertEqual(self.native('db_a')['documents'] + self.native('db')['documents'], 1)
        until = time.monotonic() + 10
        while list(self.project.glob('.prepared-*')) and time.monotonic() < until:
            time.sleep(.05)
        self.assertFalse(list(self.project.glob('.prepared-*')))

    def test_archive_sql_rollback_after_moves_and_cleanup_retry(self):
        source, plan, accepted = self.frozen_publication('archive')
        root = self.clone(source, plan)
        metadata = self.project / 'metadata.sqlite3'
        with closing(sqlite3.connect(metadata)) as db, db:
            db.execute("""CREATE TRIGGER fail_publish BEFORE UPDATE OF mode ON databases
                          WHEN OLD.name='db' AND OLD.mode='publishing' AND NEW.mode='normal'
                          BEGIN SELECT RAISE(ABORT,'publication rollback'); END""")
        self.service = Service(root, '--import-idle-ms', '0', '--archive-documents', '0', '--archive-bytes', '0')
        self.wait_for_publication_error('publishing', accepted)
        for move in plan['moves']:
            self.assertTrue((self.project / move['to']).is_dir())
        self.assertCountEqual([h['fields']['id'] for h in self.query()['hits']], ['a', 'c', 'keep'])
        retired = plan['retired'][0]
        path = self.project / ('.retired-' + retired['id'])
        db = self.service.metadata(metadata)
        with db:
            db.execute('DROP TRIGGER fail_publish')
            # Roll back only the GC acknowledgement, after removal of the old files.
            db.execute(f"""CREATE TRIGGER fail_cleanup BEFORE UPDATE OF layout ON databases
                           WHEN OLD.name='db' AND instr(OLD.layout,'{retired["id"]}')>0
                           AND instr(NEW.layout,'{retired["id"]}')=0
                           BEGIN SELECT RAISE(ABORT,'cleanup rollback'); END""")
        def retained():
            layout = db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0]
            return retired['id'] in {item['id'] for item in json.loads(layout)['retired']}
        with (self.project / f'reader.db.g{retired["generation"]}.lock').open('r+b') as reader:
            fcntl.flock(reader, fcntl.LOCK_SH)
            self.service.request('POST', self.base + '/retry', {}, 202)
            # A concurrent reader may see any committed prefix of the queued writes.
            until = time.monotonic() + 15
            while time.monotonic() < until:
                ids = sorted(h['fields']['id'] for h in self.query()['hits'])
                self.assertIn(ids, [['a', 'c', 'keep'], ['a', 'c', 'keep', 'pre'],
                                    ['a', 'c', 'keep', 'post', 'pre'], ['a', 'c', 'post', 'pre']])
                if self.status()['applied'] == accepted:
                    break
                time.sleep(.02)
            self.check_recovered('archive', accepted)
            self.assertTrue(path.is_dir())
            self.assertTrue(retained())
        until = time.monotonic() + 10
        while 'cleanup rollback' not in (Path(root) / 'server.log').read_text() and time.monotonic() < until:
            time.sleep(.05)
        self.assertIn('cleanup rollback', (Path(root) / 'server.log').read_text())
        self.assertFalse(path.exists())
        self.assertTrue(retained())
        with db:
            db.execute('DROP TRIGGER fail_cleanup')
        until = time.monotonic() + 10
        while retained() and time.monotonic() < until:
            time.sleep(.05)
        self.assertFalse(retained())
        self.check_recovered('archive', accepted)

    def test_occupied_publication_destination_keeps_old_view_and_retry_preserves_queue(self):
        source, plan, accepted = self.frozen_publication('archive')
        root = self.clone(source, plan)
        obstacle = self.project / plan['moves'][1]['to']
        obstacle.write_text('reserved destination')
        self.service = Service(root, '--archive-documents', '0', '--archive-bytes', '0')
        self.wait_for_publication_error('publishing', accepted)
        self.assertEqual({h['fields']['id'] for h in self.query()['hits']}, {'a', 'c', 'keep'})
        self.assertTrue((self.project / plan['moves'][0]['to']).exists())
        obstacle.unlink()
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.check_recovered('archive', accepted)

    def test_ready_compact_output_is_reused_after_restart(self):
        source, plan, accepted = self.frozen_publication('archive')
        root = self.clone(source, plan)
        output = self.project / ('.prepared-' + plan['archive'])
        (output / 'reuse-proof').write_text('already committed')
        with closing(sqlite3.connect(self.project / 'metadata.sqlite3')) as db, db:
            layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0])
            del layout['publication']
            db.execute("UPDATE databases SET layout=?,mode='archiving' WHERE name='db'", (json.dumps(layout),))
        self.service = Service(root, '--archive-documents', '0', '--archive-bytes', '0')
        self.check_recovered('archive', accepted)
        self.assertEqual((self.project / 'db_a/reuse-proof').read_text(), 'already committed')

    def test_incomplete_compact_output_is_discarded_before_retry(self):
        source, plan, accepted = self.frozen_publication('archive')
        root = self.clone(source, plan)
        output = self.project / ('.prepared-' + plan['archive'])
        shutil.rmtree(output)
        fixture = str(Path(BINARY).parent / 'index_fixture')
        subprocess.run([fixture, 'create', str(output), plan['archive'], str(plan['generation']), str(plan['sequence'])], check=True, capture_output=True)
        (output / 'incomplete-proof').write_text('must not publish')
        with closing(sqlite3.connect(self.project / 'metadata.sqlite3')) as db, db:
            layout = json.loads(db.execute("SELECT layout FROM databases WHERE name='db'").fetchone()[0])
            del layout['publication']
            db.execute("UPDATE databases SET layout=?,mode='archiving' WHERE name='db'", (json.dumps(layout),))
        self.service = Service(root, '--archive-documents', '0', '--archive-bytes', '0')
        self.check_recovered('archive', accepted)
        self.assertFalse((self.project / 'db_a/incomplete-proof').exists())


class ImportScheduling(unittest.TestCase):
    base = '/api/v1/projects/demo'

    def start(self, *options):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-trigger-')
        self.addCleanup(self.temp.cleanup)
        self.options = options
        self.service = Service(self.temp.name, *options)
        self.addCleanup(lambda: self.service.stop())
        self.service.request('PUT', self.base, {'fields': FIELDS}, 201)
        self.wait()

    def state(self):
        return self.service.request('GET', self.base + '/status')

    def post(self, documents):
        return self.service.request('POST', self.base + '/documents', documents, 202)['sequence']

    def wait(self, sequence=None, timeout=10):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            state = self.state()
            self.assertFalse(state['error'], state)
            if state['applied'] >= (state['accepted'] if sequence is None else sequence):
                return state
            time.sleep(.03)
        self.fail('Import did not complete: ' + str(self.state()))

    def importer_command(self, root, nonce):
        path = Path(self.temp.name) / 'projects/demo/metadata.sqlite3'
        with closing(sqlite3.connect(f'file:{path}?mode=ro', uri=True)) as db:
            identity = db.execute("SELECT value FROM metadata WHERE key='instance'").fetchone()[0]
            epoch = db.execute("SELECT retry_epoch FROM databases WHERE name='db'").fetchone()[0]
        return [BINARY, '--import', str(root), 'demo', 'db', str(epoch), identity,
                str(os.getpid()), nonce, 'import', '30', 'local']

    def test_empty_queue_exit_preserves_writes_and_excludes_second_writer(self):
        self.start('--import-documents', '2', '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        project = Path(self.temp.name) / 'projects/demo'
        journal = project / 'db.pending'
        with self.service.metadata(project / 'metadata.sqlite3') as db:
            def actor():
                return db.execute("SELECT writer_nonce FROM databases WHERE name='db'").fetchone()[0]
            # Reproduce an acknowledged checkpoint with a leftover journal. The
            # importer sees an empty queue and needs the exclusive gate to exit.
            with (project / 'publish.lock').open('r+b') as gate:
                fcntl.flock(gate, fcntl.LOCK_SH)
                previous = actor()
                layout, applied = db.execute("SELECT layout,applied FROM databases WHERE name='db'").fetchone()
                journal.write_text(json.dumps({'delta': json.loads(layout)['delta'], 'sequence': applied}))
                until = time.monotonic() + 10
                while actor() == previous:
                    if time.monotonic() >= until:
                        self.fail('Journal cleanup was not scheduled')
                    time.sleep(.02)
                owner = actor()
                subprocess.run(self.importer_command(self.temp.name, 'f' * 32),
                               check=True, timeout=5, capture_output=True)
                self.assertEqual(actor(), owner)
                first = self.post({'id': 'same', 'title': 'before exit'})
            with (project / 'db.import.lock').open('r+b') as writer:
                fcntl.flock(writer, fcntl.LOCK_EX)
                self.assertFalse(journal.exists())
                self.assertLess(self.state()['applied'], first)
                last = self.post({'id': 'same', 'title': 'after exit'})
            self.wait(last)
            self.assertNotEqual(actor(), owner)
        self.assertEqual(self.service.request('GET', self.base + '/documents/same')['fields']['title'], 'after exit')

    def test_crash_between_native_commit_and_ack_with_later_writes(self):
        self.start('--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        self.post([{'id': 'same', 'title': 'old'}, {'id': 'gone', 'title': 'delete me'}])
        committed = self.service.request('DELETE', self.base + '/documents/gone', expected=202)['sequence']
        # Route only this importer's claim through to the real coordinator.
        # Receiving applied proves the native transaction has committed.
        root = Path(self.temp.name) / 'relay'
        root.mkdir()
        (root / 'projects').symlink_to(root.parent / 'projects')
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as relay:
            relay.settimeout(10)
            relay.bind(str(root / 'control.sock'))
            relay.listen()
            actor = subprocess.Popen(self.importer_command(root, 'e' * 32))
            try:
                with relay.accept()[0] as channel, channel.makefile('rb') as stream:
                    channel.settimeout(10)
                    def receive():
                        return json.loads(stream.read(struct.unpack('!I', stream.read(4))[0]))
                    claim = receive()
                    self.assertEqual(claim['type'], 'claim')
                    reply = json.dumps(self.service.control(claim)).encode()
                    channel.sendall(struct.pack('!I', len(reply)) + reply)
                    report = receive()
                    self.assertEqual((report['type'], report['sequence']), ('applied', committed))
                    self.assertLess(self.state()['applied'], committed)
                    last = self.post({'id': 'same', 'title': 'latest'})
                    actor.kill()
                    self.assertEqual(actor.wait(timeout=5), -signal.SIGKILL)
            finally:
                if actor.poll() is None:
                    actor.kill()
                    actor.wait(timeout=5)
        self.assertEqual(self.state()['pending']['operations'], 3)
        self.service.stop()
        self.service = Service(self.temp.name, '--import-idle-ms', '0')
        self.assertEqual(self.wait(last)['pending']['operations'], 0)
        self.assertTrue(self.service.control(report)['obsolete'])
        self.assertEqual(self.service.request('GET', self.base + '/documents/same')['fields']['title'], 'latest')
        self.service.request('GET', self.base + '/documents/gone', expected=404)

    def test_flush_survives_restart_drains_multiple_importers_and_expires(self):
        self.start('--import-idle-ms', '60000', '--import-max-wait-ms', '60000',
                   '--import-bytes', '67108864')
        route = self.base + '/flush'
        before = self.state()['accepted']
        self.assertEqual(self.service.request('POST', route, expected=202),
                         {'accepted': True, 'sequence': before})
        for body in [[], {'unknown': True}]:
            self.service.request('POST', route, body, 400)
        # One importer handles at most eight 64-operation batches. The tail
        # must also be scheduled, even though it is below all thresholds.
        for i in range(513):
            seq = self.post({'id': 'same', 'title': str(i)})
        self.assertFalse(self.state()['import_trigger']['eligible'])
        with (Path(self.temp.name) / 'projects/demo/db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            for _ in range(2):
                self.assertEqual(self.service.request('POST', route, {}, 202),
                                 {'accepted': True, 'sequence': seq})
            state = self.state()
            self.assertEqual(state['import_trigger']['reason'], 'manual')
            self.assertEqual(state['pending']['operations'], 513)
            self.assertEqual(state['accepted'], seq)
            self.service.stop()
        self.service = Service(self.temp.name, *self.options)
        self.assertEqual(self.wait(seq)['pending']['operations'], 0)
        self.assertEqual(self.service.request('GET', self.base + '/documents/same')['fields']['title'], '512')
        self.service.stop()
        self.service = Service(self.temp.name, *self.options)
        self.post({'id': 'later'})
        self.assertFalse(self.state()['import_trigger']['eligible'])

    def test_flush_respects_failure_and_rebuild_visibility(self):
        self.start('--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        route = self.base + '/flush'
        seq = self.post({'id': 'old'})
        with self.service.metadata(Path(self.temp.name) / 'projects/demo/metadata.sqlite3') as db:
            db.execute("UPDATE databases SET error='blocked' WHERE name='db'")
        self.assertEqual(self.service.request('POST', route, {}, 503)['error']['code'], 'importer_failed')
        self.assertTrue(self.state()['error'])
        self.service.request('POST', self.base + '/retry', {}, 202)
        self.assertEqual(self.service.request('POST', route, {}, 202)['sequence'], seq)
        self.wait(seq, timeout=5)
        self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)
        self.wait()
        seq = self.post({'id': 'new'})
        self.assertEqual(self.service.request('POST', route, {}, 202)['sequence'], seq)
        self.assertEqual(self.wait(seq, timeout=5)['mode'], 'rebuilding')
        self.service.request('GET', self.base + '/documents/old')
        self.service.request('GET', self.base + '/documents/new', expected=404)
        self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)
        self.wait()
        self.service.request('GET', self.base + '/documents/new')

    def test_flush_is_project_local_and_reset_discards_its_target(self):
        self.start('--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        other = '/api/v1/projects/other'
        self.service.request('PUT', other, {'fields': FIELDS}, 201)
        self.service.request('POST', other + '/documents', {'id': 'other'}, 202)
        project = Path(self.temp.name) / 'projects/demo'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.post({'id': 'old'})
            self.service.request('POST', self.base + '/flush', {}, 202)
            self.assertEqual(self.state()['import_trigger']['reason'], 'manual')
            with self.service.metadata(project / 'metadata.sqlite3') as db:
                db.execute("UPDATE databases SET error='blocked' WHERE name='db'")
        reset = self.service.request('POST', self.base + '/rebuild', {'action': 'reset'})
        self.assertEqual(reset['discarded']['documents'], 1)
        self.post({'id': 'new'})
        for project in [self.base, other]:
            state = self.service.request('GET', project + '/status')
            self.assertEqual(state['pending']['documents'], 1)
            self.assertFalse(state['import_trigger']['eligible'])

    def test_document_threshold_counts_documents_and_orders_batches(self):
        self.start('--import-documents', '4', '--import-bytes', '67108864',
                   '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        first = self.post([{'id': 'same', 'title': str(i)} for i in range(3)])
        time.sleep(1.2)
        state = self.state()
        self.assertEqual((state['pending']['operations'], state['pending']['documents']), (1, 3))
        self.assertFalse(state['import_trigger']['eligible'])
        self.assertLess(state['applied'], first)
        sequence = self.post({'id': 'same', 'title': 'last'})
        self.wait(sequence, timeout=4)
        self.assertEqual(self.service.request('GET', self.base + '/documents/same')['fields']['title'], 'last')
        self.assertEqual(self.state()['pending']['operations'], 0)

    def test_partial_http_batch_is_not_visible_until_fully_accepted(self):
        self.start('--import-documents', '1', '--import-idle-ms', '0')
        before = self.state()['accepted']
        data = json.dumps([{'id': 'part-a', 'title': '完整请求'},
                           {'id': 'part-b', 'title': '禁止半批入库'}], ensure_ascii=False).encode()
        with socket.create_connection(('127.0.0.1', self.service.port), timeout=10) as sock:
            headers = (f'POST {self.base}/documents HTTP/1.1\r\nHost: localhost\r\n'
                       f'Content-Type: application/json\r\nContent-Length: {len(data)}\r\n\r\n').encode()
            cut = len(data) // 2
            sock.sendall(headers + data[:cut])
            time.sleep(1.2)
            self.assertEqual(self.state()['accepted'], before)
            self.assertEqual(self.service.request('POST', self.base + '/search', {})['hits'], [])
            sock.sendall(data[cut:])
            response = http.client.HTTPResponse(sock)
            response.begin()
            self.assertEqual(response.status, 202)
            sequence = json.loads(response.read())['sequence']
            response.close()
        self.wait(sequence, timeout=4)
        result = self.service.request('POST', self.base + '/search', {})
        self.assertEqual({hit['fields']['id'] for hit in result['hits']}, {'part-a', 'part-b'})

    def test_byte_threshold(self):
        self.start('--import-documents', '10000', '--import-bytes', '10000',
                   '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        sequence = self.post({'id': 'large', 'title': '南京 大桥 ' * 1500})
        self.wait(sequence, timeout=4)
        self.assertEqual(self.service.request('GET', self.base + '/documents/large')['id'], 'large')

    def test_small_burst_uses_idle_time(self):
        self.start('--import-documents', '10000', '--import-bytes', '67108864',
                   '--import-idle-ms', '1200', '--import-max-wait-ms', '60000')
        started = time.monotonic()
        sequence = self.post({'id': 'small', 'title': '空闲触发'})
        self.wait(sequence, timeout=4)
        elapsed = time.monotonic() - started
        self.assertGreaterEqual(elapsed, 1)
        self.assertLess(elapsed, 4)

    def test_continuous_writes_use_max_wait_and_preserve_later_writes(self):
        self.start('--import-documents', '10000', '--import-bytes', '67108864',
                   '--import-idle-ms', '3000', '--import-max-wait-ms', '2000')
        first = self.post({'id': 'same', 'title': '0'})
        stop = threading.Event()
        accepted = [(first, 0)]
        def publish():
            i = 1
            while not stop.wait(.1):
                accepted.append((self.post({'id': 'same', 'title': str(i)}), i))
                i += 1
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(publish)
            try:
                self.wait(first, timeout=4.5)
                count = len(accepted)
                time.sleep(.3)
                self.assertGreater(len(accepted), count, 'Publisher stopped before import completed')
            finally:
                stop.set()
            future.result(timeout=5)
        self.wait(timeout=6)
        self.assertEqual(self.service.request('GET', self.base + '/documents/same')['fields']['title'], str(max(accepted)[1]))

    def test_control_operations_push_preceding_writes(self):
        self.start('--import-documents', '10000', '--import-bytes', '67108864',
                   '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        self.post({'id': 'old', 'title': '在线'})
        begin = self.service.request('POST', self.base + '/rebuild', {'action': 'begin'}, 202)['sequence']
        self.wait(begin, timeout=4)
        self.assertEqual(self.service.request('GET', self.base + '/documents/old')['id'], 'old')
        self.post({'id': 'new', 'title': '重建'})
        self.service.request('GET', self.base + '/documents/new', expected=404)
        finish = self.service.request('POST', self.base + '/rebuild', {'action': 'finish'}, 202)['sequence']
        self.wait(finish, timeout=4)
        self.service.request('GET', self.base + '/documents/old', expected=404)
        self.assertEqual(self.service.request('GET', self.base + '/documents/new')['id'], 'new')

    def test_waiting_age_survives_restart(self):
        self.start('--import-documents', '10000', '--import-bytes', '67108864',
                   '--import-idle-ms', '60000', '--import-max-wait-ms', '4000')
        sequence = self.post({'id': 'pending', 'title': '等待年龄'})
        self.service.stop()
        time.sleep(4.2)
        restarted = time.monotonic()
        self.service = Service(self.temp.name, *self.options)
        self.wait(sequence, timeout=2)
        self.assertLess(time.monotonic() - restarted, 2)

    def test_project_thresholds_are_independent(self):
        self.start('--import-documents', '4', '--import-bytes', '67108864',
                   '--import-idle-ms', '60000', '--import-max-wait-ms', '60000')
        other = '/api/v1/projects/other'
        self.service.request('PUT', other, {'fields': FIELDS}, 201)
        until = time.monotonic() + 5
        while time.monotonic() < until:
            state = self.service.request('GET', other + '/status')
            if state['applied'] >= state['accepted']: break
            time.sleep(.03)
        self.post([{'id': str(i)} for i in range(3)])
        self.service.request('POST', other + '/documents', {'id': 'first'}, 202)
        time.sleep(1.2)
        self.assertLess(self.state()['applied'], self.state()['accepted'])
        state = self.service.request('GET', other + '/status')
        self.assertLess(state['applied'], state['accepted'])
        self.service.request('POST', other + '/documents', [{'id': 'b'}, {'id': 'c'}, {'id': 'd'}], 202)
        until = time.monotonic() + 4
        while time.monotonic() < until:
            state = self.service.request('GET', other + '/status')
            if state['applied'] >= state['accepted']: break
            time.sleep(.03)
        self.assertEqual(state['applied'], state['accepted'])
        self.assertLess(self.state()['applied'], self.state()['accepted'])
        self.wait(self.post({'id': 'fourth'}), timeout=4)


class Authorization(unittest.TestCase):
    def test_startup_does_not_remove_an_unrelated_socket_path_file(self):
        with tempfile.TemporaryDirectory(prefix="xs2-reserved-path-") as root:
            path = Path(root) / "control.sock"
            path.write_text("keep this file")
            result = subprocess.run([BINARY, "--data", root, "--port", "0"], capture_output=True, timeout=10)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"non-socket file", result.stderr)
            self.assertEqual(path.read_text(), "keep this file")

    def test_global_basic(self):
        with tempfile.TemporaryDirectory(prefix="xs2-auth-") as root:
            service = Service(root, auth=("admin", "test-secret"))
            try:
                service.request("GET", "/health/live", expected=401)
                value = base64.b64encode(b"admin:test-secret").decode()
                self.assertEqual(service.request("GET", "/health/live", headers={"Authorization": "Basic " + value})["status"], "live")
            finally:
                service.stop()


class ProjectAuthorization(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-project-auth-')
        self.addCleanup(self.temp.cleanup)
        self.secrets = {'admin': 'root-secret', 'alpha': 'shared:密码', 'beta': 'shared:密码'}
        self.service = Service(self.temp.name, auth=('admin', self.secrets['admin']))
        self.addCleanup(lambda: self.service.stop())
        for project in ['alpha', 'beta']:
            self.call('admin', 'PUT', '/api/v1/projects/' + project,
                      {'fields': FIELDS, 'password': self.secrets[project]}, 201)

    def headers(self, role, password=None):
        secret = self.secrets[role] if password is None else password
        return {'Authorization': 'Basic ' + base64.b64encode((role + ':' + secret).encode()).decode()}

    def call(self, role, method, path, body=None, expected=200, password=None):
        return self.service.request(method, path, body, expected,
                                    headers=None if role is None else self.headers(role, password))

    def wait(self, project='alpha'):
        until = time.monotonic() + 20
        while time.monotonic() < until:
            state = self.call(project, 'GET', '/api/v1/projects/' + project + '/status')
            self.assertFalse(state['error'], state)
            if state['applied'] >= state['accepted'] and state['mode'] == 'normal':return
            time.sleep(.03)
        self.fail('Project importer did not settle')

    def test_global_and_project_scope_and_documentation(self):
        root = '/api/v1/projects'
        self.call(None, 'GET', root + '/alpha', expected=401)
        self.assertEqual(self.call('admin', 'GET', root)['projects'], ['alpha', 'beta'])
        for path in [root, '/health/live', '/health/ready', '/health/logging']:
            self.call('alpha', 'GET', path, expected=401)
        self.call('alpha', 'PUT', root + '/new', {'fields': FIELDS}, 401)
        self.call('alpha', 'GET', root + '/beta', expected=401)
        self.call('alpha', 'DELETE', root + '/beta', expected=401)
        self.call('alpha', 'PUT', root + '/beta/documents/wrong', {}, 401)
        self.assertEqual(self.call('admin', 'POST', root + '/beta/search', {})['hits'], [])
        for path in ['/docs/', '/docs/api/', '/openapi.json', '/docs/api/swagger-ui.css']:
            self.call('alpha', 'GET', path)
        self.call('admin', 'GET', '/health/logging')

    def test_project_administrator_manages_full_project_lifecycle(self):
        base = '/api/v1/projects/alpha'
        self.call('alpha', 'PUT', base + '/documents/one', {'title': 'alpha'}, 202); self.wait()
        fields = self.call('alpha', 'GET', base)['fields'] + [{'name': 'extra', 'index': True}]
        self.assertEqual(self.call('alpha', 'PUT', base, {'fields': fields})['result'], 'reset')
        self.call('alpha', 'POST', base + '/synonyms', {'synonyms': {'phone': ['handset']}}, 202); self.wait()
        self.assertEqual(self.call('alpha', 'GET', base + '/synonyms')['synonyms'], {'phone': ['handset']})
        self.call('alpha', 'PUT', base + '/dictionary', {'text': '火星项目 100 n\n'})
        self.call('alpha', 'POST', base + '/rebuild', {'action': 'begin'}, 202)
        self.call('alpha', 'PUT', base + '/documents/new', {'title': 'handset'}, 202)
        self.call('alpha', 'POST', base + '/rebuild', {'action': 'finish'}, 202); self.wait()
        self.assertEqual([h['fields']['id'] for h in self.call('alpha', 'POST', base + '/search', {'query': 'phone'})['hits']], ['new'])
        self.call('alpha', 'POST', base + '/tokenize', {'text': '火星项目'})
        self.call('alpha', 'DELETE', base + '/documents', {'ids': ['new']}, 202); self.wait()
        self.call('alpha', 'POST', base + '/rebuild', {'action': 'reset'})
        self.call('alpha', 'DELETE', base)
        self.call('admin', 'GET', base, expected=404)
        self.call('admin', 'PUT', base, {'fields': FIELDS, 'password': 'replacement'}, 201)
        self.call('alpha', 'GET', base, expected=401)
        self.call('alpha', 'GET', base, password='replacement')

    def test_rotation_preserves_documents_and_invalidates_worker_cache(self):
        base = '/api/v1/projects/alpha'
        self.call('alpha', 'PUT', base + '/documents/kept', {'title': 'kept'}, 202); self.wait()
        for _ in range(12):self.call('alpha', 'GET', base)
        before = self.call('alpha', 'GET', base)
        self.assertEqual(before['authorization'], {'enabled': True, 'username': 'alpha'})
        self.assertEqual(self.call('alpha', 'PUT', base, before)['result'], 'unchanged')
        self.assertNotIn(self.secrets['alpha'], json.dumps(before, ensure_ascii=False))
        self.assertNotIn('hash', before['authorization'])
        updated = self.call('alpha', 'PUT', base, {'password': 'rotated'})
        self.assertEqual(updated['result'], 'updated')
        self.assertEqual(updated['revision'], before['revision'])
        for _ in range(8): self.call('alpha', 'GET', base, expected=401)
        # A request already forwarded by a worker still needs fresh authorization.
        replay = self.service.control({'type': 'http', 'method': 'PUT',
                                      'path': base + '/documents/stale', 'body': '{}',
                                      'authorization': self.headers('alpha')['Authorization']})
        self.assertEqual(replay['status'], 401)
        self.secrets['alpha'] = 'rotated'
        self.assertEqual(self.call('alpha', 'GET', base + '/documents/kept')['id'], 'kept')
        self.call('admin', 'GET', base)
        self.service.stop()
        self.service = Service(self.temp.name, auth=('admin', self.secrets['admin']))
        self.call('alpha', 'GET', base)
        self.call('alpha', 'GET', base, expected=401, password='shared:密码')

    def test_atomic_fields_password_update_and_preparation_failure(self):
        base = '/api/v1/projects/alpha'
        self.call('alpha', 'PUT', base + '/documents/kept', {'title': 'kept'}, 202); self.wait()
        fields = self.call('alpha', 'GET', base)['fields']
        self.call('alpha', 'PUT', base, {'fields': fields + [{'name': 'bad', 'type': 'invalid'}], 'password': 'new'}, 400)
        self.call('alpha', 'PUT', base, {'fields': fields + [{'name': 'new'}], 'password': 10}, 400)
        self.assertEqual(self.call('alpha', 'GET', base + '/documents/kept')['id'], 'kept')
        project = Path(self.temp.name) / 'projects/alpha'
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.call('alpha', 'PUT', base, {'fields': fields + [{'name': 'extra'}], 'password': 'new'}, 503)
        self.assertEqual(self.call('alpha', 'GET', base)['fields'], fields)
        self.call('alpha', 'GET', base + '/documents/kept')
        result = self.call('alpha', 'PUT', base, {'fields': fields + [{'name': 'extra'}], 'password': 'new'})
        self.assertEqual(result['result'], 'reset')
        self.call('alpha', 'GET', base, expected=401)
        self.secrets['alpha'] = 'new'
        self.assertEqual(self.call('alpha', 'POST', base + '/search', {})['hits'], [])

    def test_reset_publication_recovery_updates_fields_and_password_together(self):
        import hashlib
        import uuid
        base = '/api/v1/projects/alpha'
        self.call('alpha', 'PUT', base + '/documents/old', {'title': 'old'}, 202); self.wait()
        self.service.stop()
        project = Path(self.temp.name) / 'projects/alpha'
        delta = uuid.uuid4().hex
        salt = os.urandom(16)
        record = {'algorithm': 'pbkdf2-sha256', 'iterations': 600000, 'salt': salt.hex(),
                  'hash': hashlib.pbkdf2_hmac('sha256', b'recovered', salt, 600000).hex()}
        with closing(sqlite3.connect(project / 'metadata.sqlite3')) as db, db:
            layout, generation, sequence = db.execute("SELECT layout,next_generation,accepted FROM databases WHERE name='db'").fetchone()
            layout = json.loads(layout)
            schema = json.loads(db.execute("SELECT schema FROM projects WHERE name='alpha'").fetchone()[0])
            schema['revision'] += 1
            old = layout['delta']
            plan = {'id': uuid.uuid4().hex, 'kind': 'reset', 'generation': generation,
                    'delta': delta, 'sequence': sequence, 'schema': schema, 'authorization': record,
                    'retired': [{'id': old, 'generation': 1}],
                    'moves': [{'id': old, 'from': 'db', 'to': '.retired-' + old},
                              {'id': delta, 'from': '.prepared-' + delta, 'to': 'db'}]}
            layout['publication'] = plan
            db.execute("UPDATE databases SET layout=?,mode='publishing',next_generation=next_generation+1,retry_epoch=retry_epoch+1,writer_nonce='' WHERE name='db'", (json.dumps(layout),))
        fixture = Path(BINARY).parent / 'index_fixture'
        subprocess.run([str(fixture), 'create', str(project / ('.prepared-' + delta)), delta,
                        str(generation), str(sequence)], check=True, capture_output=True)
        (project / f'reader.db.g{generation}.lock').touch()
        (project / 'db').rename(project / ('.retired-' + old))
        with (project / 'db.import.lock').open('r+b') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.service = Service(self.temp.name, auth=('admin', self.secrets['admin']))
            self.call('alpha', 'GET', base)
            self.call('alpha', 'GET', base, expected=401, password='recovered')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            state = self.call('admin', 'GET', base)
            if state['status']['mode'] == 'normal': break
            time.sleep(.03)
        self.assertEqual(state['status']['mode'], 'normal')
        self.assertEqual(state['revision'], schema['revision'])
        self.call('alpha', 'GET', base, expected=401)
        self.secrets['alpha'] = 'recovered'
        self.assertEqual(self.call('alpha', 'POST', base + '/search', {})['hits'], [])

    def test_clear_password_and_default_open_service_policy(self):
        base = '/api/v1/projects/alpha'
        self.assertFalse(self.call('alpha', 'PUT', base, {'password': None})['authorization']['enabled'])
        self.call(None, 'GET', base, expected=401)
        self.call('alpha', 'GET', base, expected=401)
        self.call('admin', 'PUT', base, {'password': self.secrets['alpha']})
        self.service.stop(); self.service = Service(self.temp.name)
        self.call(None, 'GET', '/api/v1/projects')
        self.call(None, 'GET', '/health/ready')
        self.call(None, 'GET', '/docs/')
        self.call(None, 'GET', base, expected=401)
        self.call('alpha', 'GET', base)
        self.call('admin', 'GET', base, expected=401)
        self.call(None, 'PUT', '/api/v1/projects/public', {'fields': FIELDS}, 201)
        self.call(None, 'POST', '/api/v1/projects/public/search', {})
        self.call('alpha', 'PUT', base, {'password': None})
        self.call(None, 'GET', base)

    def test_storage_is_salted_and_secrets_are_not_returned(self):
        records = []
        for project in ['alpha', 'beta']:
            path = Path(self.temp.name) / 'projects' / project / 'metadata.sqlite3'
            with closing(sqlite3.connect(f'file:{path}?mode=ro', uri=True)) as db:
                value = db.execute("SELECT value FROM metadata WHERE key='authorization'").fetchone()[0]
            self.assertNotIn(self.secrets[project], value)
            record = json.loads(value); records.append(record)
            self.assertEqual((record['algorithm'], record['iterations']), ('pbkdf2-sha256', 600000))
            self.assertEqual((len(record['salt']), len(record['hash'])), (32, 64))
            visible = self.call(project, 'GET', '/api/v1/projects/' + project)
            self.assertNotIn('salt', visible['authorization'])
            self.assertNotIn('hash', visible['authorization'])
        self.assertNotEqual(records[0]['salt'], records[1]['salt'])
        self.assertNotEqual(records[0]['hash'], records[1]['hash'])

    def test_malformed_credentials_password_validation_and_concurrency(self):
        base = '/api/v1/projects/alpha'
        with self.assertRaises(urllib.error.HTTPError) as denied:
            urllib.request.urlopen(f'http://127.0.0.1:{self.service.port}' + base, timeout=5)
        with denied.exception as response:
            self.assertEqual(response.code, 401)
            self.assertIn('charset="UTF-8"', response.headers['WWW-Authenticate'])
        lower = self.headers('alpha')['Authorization'].replace('Basic ', 'basic ')
        self.service.request('GET', base, headers={'Authorization': lower})
        for header in ['Bearer token', 'Basic ', 'Basic =AAA', 'Basic aaaa?', 'Basic '+('a'*4100)]:
            self.service.request('GET', base, expected=401, headers={'Authorization': header})
        for password in ['', 'x' * 257, True, {}, 'bad\n']:
            self.call('alpha', 'PUT', base, {'password': password}, 400)
        for project in ['alpha', 'beta']:
            self.call(project, 'PUT', '/api/v1/projects/' + project + '/documents/' + project, {'title': project}, 202)
            self.wait(project)
        def query(i):
            role = 'alpha' if i % 2 else 'beta'
            return role, self.call(role, 'POST', '/api/v1/projects/' + role + '/search', {})
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            results = list(pool.map(query, range(32)))
        for role, result in results:self.assertEqual([h['fields']['id'] for h in result['hits']], [role])


class QueueBudgetIsolation(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='xs2-budget-')
        self.addCleanup(self.temp.cleanup)
        self.locks = []
        self.service = Service(self.temp.name)
        self.addCleanup(self.finish)
        for project in ['bad', 'good']:
            self.service.request('PUT', '/api/v1/projects/' + project, {'fields': FIELDS}, 201)
            lock = (self.path(project) / 'db.import.lock').open('r+b')
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.locks.append(lock)

    def finish(self):
        try:self.service.stop()
        finally:
            for lock in self.locks:lock.close()

    def path(self, project='bad'):
        return Path(self.temp.name) / 'projects' / project

    def put(self, key, *, project='good', body=None, expected=202):
        return self.service.request('PUT', '/api/v1/projects/' + project + '/documents/' + key,
                                    body or {'title': key}, expected)

    def seed_count(self, count):
        with self.service.metadata(self.path() / 'metadata.sqlite3') as db:
            db.execute("WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<?) "
                       "INSERT INTO queue(project,db,generation,kind,payload,schema) "
                       "SELECT 'bad','db',1,'init','{}',schema FROM n,projects", (count,))
            db.execute("UPDATE databases SET accepted=(SELECT max(id) FROM queue) WHERE name='db'")

    def test_budget_reader_observes_new_commits_and_releases_wal_snapshot(self):
        self.put('warm')
        self.seed_count(9999)
        self.assertEqual(self.put('blocked', expected=503)['error']['code'], 'write_queue_full')
        db = self.service.metadata(self.path() / 'metadata.sqlite3')
        with db:
            db.execute("DELETE FROM queue WHERE id=(SELECT min(id) FROM queue)")
        self.assertEqual(db.execute('PRAGMA wal_checkpoint(TRUNCATE)').fetchone()[0], 0)
        self.put('last')
        self.assertEqual(self.put('full', expected=503)['error']['code'], 'write_queue_full')

    def test_known_failed_project_keeps_count_reserved_and_other_writes_progress(self):
        self.seed_count(9998)
        self.put('prime')
        metadata = self.path() / 'metadata.sqlite3'
        mode = metadata.stat().st_mode
        metadata.chmod(0)
        try:
            self.put('last')
            rejected = self.put('full', expected=503)
            self.assertEqual(rejected['error']['code'], 'write_queue_full')
            self.assertEqual(self.service.request('GET', '/health/live')['status'], 'live')
            self.service.request('POST', '/api/v1/projects/good/search', {'limit': 0})
        finally:metadata.chmod(mode)
        with self.service.metadata(self.path('good') / 'metadata.sqlite3') as db:
            self.assertEqual(db.execute('SELECT count FROM queue_usage').fetchone()[0], 2)

    def test_known_failed_project_keeps_byte_budget_reserved(self):
        payload = '"' + 'x' * (64 * 1024 * 1024 - 250000) + '"'
        with self.service.metadata(self.path() / 'metadata.sqlite3') as db:
            db.execute("INSERT INTO queue(project,db,generation,kind,payload,schema) VALUES('bad','db',1,'init',?,'{}')", (payload,))
            db.execute("UPDATE databases SET accepted=(SELECT max(id) FROM queue) WHERE name='db'")
        self.put('prime')
        metadata = self.path() / 'metadata.sqlite3'
        mode = metadata.stat().st_mode
        metadata.chmod(0)
        try:
            self.put('large-one', body={'body': 'y' * 100000})
            self.put('large-two', body={'body': 'y' * 100000})
            rejected = self.put('large-three', body={'body': 'y' * 100000}, expected=503)
            self.assertEqual(rejected['error']['code'], 'write_queue_full')
        finally:metadata.chmod(mode)

    def test_restart_requires_known_usage_and_recovers_after_repair(self):
        self.put('bad-pending', project='bad')
        self.put('prime')
        metadata = self.path() / 'metadata.sqlite3'
        mode = metadata.stat().st_mode
        metadata.chmod(0)
        try:
            self.put('known-before-restart')
            self.service.stop()
            self.service = Service(self.temp.name)
            rejected = self.put('unknown-after-restart', expected=503)
            self.assertEqual(rejected['error']['code'], 'write_budget_unknown')
            self.assertEqual(self.service.request('GET', '/health/live')['status'], 'live')
            self.service.request('POST', '/api/v1/projects/good/search', {})
        finally:metadata.chmod(mode)
        self.put('repaired')

    def test_directory_replacement_cannot_reuse_previous_instance_snapshot(self):
        self.put('prime')
        original = self.path().with_name('.held-bad')
        self.path().rename(original)
        self.path().mkdir()
        (self.path() / 'metadata.sqlite3').write_bytes(b'not a database')
        try:
            rejected = self.put('unknown-instance', expected=503)
            self.assertEqual(rejected['error']['code'], 'write_budget_unknown')
        finally:
            shutil.rmtree(self.path())
            original.rename(self.path())
        self.put('restored-instance')
        # Replace the SQLite file family: a retained valid WAL can recover a
        # damaged main file, which would legitimately provide fresh usage.
        metadata = self.path() / 'metadata.sqlite3'
        with (self.path() / 'publish.lock').open('r+b') as gate:
            fcntl.flock(gate, fcntl.LOCK_EX)
            saved = []
            for suffix in ('', '-wal', '-shm'):
                path = Path(str(metadata) + suffix)
                if path.exists():
                    held = path.with_name('.held-' + path.name)
                    path.rename(held); saved.append((path, held))
            metadata.write_bytes(b'not a database')
            try:
                rejected = self.put('unknown-metadata', expected=503)
                self.assertEqual(rejected['error']['code'], 'write_budget_unknown')
            finally:
                for suffix in ('', '-wal', '-shm'):
                    Path(str(metadata) + suffix).unlink(missing_ok=True)
                for path, held in saved:held.rename(path)
        self.put('restored-metadata')

    def test_bounded_identity_cache_does_not_limit_normal_project_count(self):
        # More healthy projects than the identity-pin cache remain usable. An
        # unavailable, evicted project has unknown usage rather than a zero charge.
        with (self.path() / 'publish.lock').open('r+b') as gate:
            # Avoid a background metadata transaction refreshing this entry
            # between admission's deterministic scan and the fault injection.
            fcntl.flock(gate, fcntl.LOCK_EX)
            minimal = [{'name': 'id', 'type': 'id'}]
            for i in range(128):
                self.service.request('PUT', f'/api/v1/projects/cache-{i:03}', {'fields': minimal}, 201)
            self.put('prime-all-projects')
            metadata = self.path() / 'metadata.sqlite3'
            mode = metadata.stat().st_mode
            metadata.chmod(0)
            try:
                self.assertEqual(self.put('evicted-unknown', expected=503)['error']['code'], 'write_budget_unknown')
            finally:metadata.chmod(mode)
            self.put('all-healthy-again')

    def test_background_cleanup_releases_removed_project_snapshot_without_new_writes(self):
        self.put('prime')
        metadata = self.path() / 'metadata.sqlite3'
        with self.service.metadata(metadata) as db:db.execute('UPDATE queue_usage SET count=-1')
        removed = self.path().with_name('.removed-bad')
        self.path().rename(removed)
        try:
            # No new admissions run while the periodic maintenance purges the pin.
            time.sleep(2.2)
        finally:removed.rename(self.path())
        self.assertEqual(self.put('returned-invalid', expected=503)['error']['code'], 'write_budget_unknown')
        with self.service.metadata(metadata) as db:db.execute('UPDATE queue_usage SET count=0')
        self.put('repaired')

    def test_failed_transaction_reservation_is_conservative_then_reconciled(self):
        self.seed_count(9999)
        with self.service.metadata(self.path() / 'metadata.sqlite3') as db:
            db.execute("CREATE TRIGGER fail_admission BEFORE UPDATE OF accepted ON databases "
                       "BEGIN SELECT RAISE(ABORT,'test rollback'); END")
        self.put('rolled-back', project='bad', expected=500)
        with self.service.metadata(self.path() / 'metadata.sqlite3') as db:
            self.assertEqual(db.execute('SELECT count FROM queue_usage').fetchone()[0], 9999)
        metadata = self.path() / 'metadata.sqlite3'
        mode = metadata.stat().st_mode
        metadata.chmod(0)
        try:
            req = urllib.request.Request(f'http://127.0.0.1:{self.service.port}/api/v1/projects/good/documents/conservative-last',
                                         b'{"title":"last"}', {'Content-Type':'application/json'}, method='PUT')
            try:response = urllib.request.urlopen(req, timeout=5)
            except urllib.error.HTTPError as error:response = error
            with response:
                status, result = response.status, json.load(response)
            # A background metadata transaction may already have reconciled the
            # rollback. Either retain its extra reservation, or admit only one.
            self.assertIn(status, [202, 503])
            if status == 503:self.assertEqual(result['error']['code'], 'write_queue_full')
            else:self.assertEqual(self.put('full-after-reconciled', expected=503)['error']['code'], 'write_queue_full')
        finally:metadata.chmod(mode)
        with self.service.metadata(metadata) as db:db.execute('DROP TRIGGER fail_admission')
        self.put('reconciled-last', expected=202 if status == 503 else 503)

    def test_invalid_usage_cannot_reduce_reservation_and_removed_project_releases_it(self):
        self.seed_count(9998)
        self.put('prime')
        metadata = self.path() / 'metadata.sqlite3'
        with self.service.metadata(metadata) as db:db.execute('UPDATE queue_usage SET count=-1,bytes=-1')
        self.put('last')
        self.assertEqual(self.put('full', expected=503)['error']['code'], 'write_queue_full')
        removed = self.path().with_name('.removed-bad')
        self.path().rename(removed)
        try:
            self.put('released')
        finally:removed.rename(self.path())
        # The directory disappeared from discovery, so the old snapshot was purged.
        self.assertEqual(self.put('returned-invalid', expected=503)['error']['code'], 'write_budget_unknown')
        with self.service.metadata(metadata) as db:
            db.execute('UPDATE queue_usage SET count=(SELECT count(*) FROM queue),'
                       'bytes=(SELECT coalesce(sum(length(CAST(payload AS BLOB))+length(CAST(schema AS BLOB))),0) FROM queue)')
        self.assertEqual(self.put('repaired-still-full', expected=503)['error']['code'], 'write_queue_full')


class Capacity(unittest.TestCase):
    def test_bounded_control_queue_and_query_isolation(self):
        with tempfile.TemporaryDirectory(prefix="xs2-capacity-") as root:
            service = Service(root, "--control-threads", "1", "--query-threads", "1", "--queue-capacity", "1")
            try:
                service.request("PUT", "/api/v1/projects/demo", {"fields": FIELDS}, 201)
                until = time.monotonic() + 5
                while time.monotonic() < until:
                    state = service.request("GET", "/api/v1/projects/demo/status")
                    if state["applied"] == state["accepted"]:
                        break
                    time.sleep(0.03)
                barrier = threading.Barrier(12)
                rejected = threading.Event()

                def write(i):
                    barrier.wait(timeout=5)
                    req = urllib.request.Request(
                        f"http://127.0.0.1:{service.port}/api/v1/projects/demo/documents/{i}",
                        json.dumps({"title": "bounded"}).encode(), {"Content-Type": "application/json"}, method="PUT")
                    try:
                        response = urllib.request.urlopen(req, timeout=10)
                    except urllib.error.HTTPError as error:
                        response = error
                    with response:
                        response.read()
                        if response.status == 503:
                            self.assertEqual(response.headers["Retry-After"], "1")
                            rejected.set()
                        return response.status

                with service.metadata(Path(root) / "projects/demo/metadata.sqlite3") as db:
                    db.execute("BEGIN IMMEDIATE")
                    with concurrent.futures.ThreadPoolExecutor(max_workers=12) as pool:
                        futures = [pool.submit(write, i) for i in range(12)]
                        self.assertTrue(rejected.wait(timeout=3), "Queue did not apply backpressure")
                        self.assertEqual(service.request("GET", "/health/live")["status"], "live")
                        db.rollback()
                        statuses = [future.result() for future in futures]
                self.assertIn(202, statuses)
                self.assertIn(503, statuses)
                self.assertTrue(set(statuses) <= {202, 503}, statuses)
            finally:
                service.stop()


if __name__ == "__main__":
    unittest.main(verbosity=2)
