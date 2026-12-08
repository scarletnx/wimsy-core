#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""chatbackup's tests: no network, a fake Discord and a fake Fluxer served on 127.0.0.1, each with a server's
channels, threads, messages, pins, reactions and attachment files, and their failures on call.

    python3 chatbackup/tests/test_chatbackup.py
"""

import calendar
import contextlib
import importlib.util
import io
import json
import os
import pathlib
import tempfile
import threading
import unittest
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('chatbackup', HERE.parent / 'chatbackup.py')
cb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cb)

TOKEN = 'MTU1.fake-bot-token'
GUILD = '1558904171292266506'


def sf(year, month, day, n=0):
    ms = calendar.timegm((year, month, day, 12, 0, 0)) * 1000 + n
    return str((ms - cb.EPOCH_MS) << 22)


class Fake:
    """A platform's state and the answers it gives; failures[path prefix] = [status, ...] answered in turn."""

    def __init__(self, base):
        self.base = base
        self.port = None
        self.guild = {'id': GUILD, 'name': 'ScarletNX'}
        self.roles = [{'id': GUILD, 'name': '@everyone'}, {'id': '7', 'name': 'mod'}]
        self.channels = [
            {'id': '10', 'name': 'general', 'type': 0},
            {'id': '11', 'name': 'staff', 'type': 0},
            {'id': '12', 'name': 'talk', 'type': 4},
            {'id': '13', 'name': 'forum', 'type': 15},
        ]
        self.active = []
        self.archived = {'public': {}, 'private': {}}
        self.messages = {}
        self.pins = {}
        self.reactions = {}
        self.files = {}
        self.failures = {}
        self.forbidden = {'/channels/11/'}
        self.requests = []
        self.signature = 0
        self.drop = 0
        self.cut = None
        self.types = {}

    def url(self, name):
        self.signature += 1
        return f'http://127.0.0.1:{self.port}/files/{name}?ex=1&is=2&hm={self.signature:064x}'

    def add(self, channel, mid, content, files=(), reactions=None, edited=None):
        m = {
            'id': mid,
            'channel_id': channel,
            'content': content,
            'edited_timestamp': edited,
            'pinned': False,
            'author': {'id': '99', 'username': 'someone'},
            'attachments': [
                {'id': mid + str(i), 'filename': n, 'size': len(self.files[n]), '_file': n} for i, n in enumerate(files)
            ],
        }
        if reactions:
            m['reactions'] = [{'emoji': {'id': None, 'name': k}, 'count': len(v)} for k, v in reactions.items()]
            for k, v in reactions.items():
                self.reactions[(channel, mid, k)] = v
        self.messages.setdefault(channel, {})[mid] = m
        return m

    def render(self, m):
        out = json.loads(json.dumps(m))
        for a in out['attachments']:
            a['url'] = a['proxy_url'] = self.url(a.pop('_file'))
        return out

    def answer(self, path, query):
        p = path[len(self.base) :]
        q = {k: v[0] for k, v in query.items()}
        if p == f'/guilds/{GUILD}':
            return 200, self.guild
        for part in ('roles', 'channels', 'emojis', 'stickers'):
            if p == f'/guilds/{GUILD}/{part}':
                return 200, getattr(self, part, [])
        if p == f'/guilds/{GUILD}/threads/active':
            return 200, {'threads': self.active}
        parts = p.split('/')
        if len(parts) >= 3 and parts[1] == 'channels':
            cid = parts[2]
            if any(p.startswith(f) for f in self.forbidden):
                return 403, {'message': 'Missing Access', 'code': 50001}
            rest = parts[3:]
            if rest[:2] == ['threads', 'archived']:
                ts = sorted(
                    self.archived[rest[2]].get(cid, []),
                    key=lambda t: t['thread_metadata']['archive_timestamp'],
                    reverse=True,
                )
                if 'before' in q:
                    ts = [t for t in ts if t['thread_metadata']['archive_timestamp'] < q['before']]
                limit = int(q.get('limit', 50))
                if limit < 2:
                    return 400, {'message': 'Invalid Form Body'}
                return 200, {'threads': ts[:limit], 'has_more': len(ts) > limit}
            if rest == ['messages']:
                msgs = sorted(self.messages.get(cid, {}).values(), key=lambda m: int(m['id']))
                limit = int(q.get('limit', 50))
                if 'after' in q:
                    page = [m for m in msgs if int(m['id']) > int(q['after'])][:limit]
                elif 'before' in q:
                    page = [m for m in msgs if int(m['id']) < int(q['before'])][-limit:]
                else:
                    page = msgs[-limit:]
                return 200, [self.render(m) for m in reversed(page)]
            if rest == ['messages', 'pins']:
                items = self.pins.get(cid, [])
                return 200, {
                    'items': [{'pinned_at': at, 'message': self.render(self.messages[cid][mid])} for mid, at in items],
                    'has_more': False,
                }
            if len(rest) == 2 and rest[0] == 'messages':
                m = self.messages.get(cid, {}).get(rest[1])
                return (200, self.render(m)) if m else (404, {'message': 'Unknown Message'})
            if len(rest) == 4 and rest[2] == 'reactions':
                users = self.reactions.get((cid, rest[1], urllib.parse.unquote(rest[3])), [])
                users = [u for u in users if 'after' not in q or int(u) > int(q['after'])]
                return 200, [{'id': u} for u in users[: int(q.get('limit', 25))]]
        return 404, {'message': f'no route {p}'}


def serve(fake):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'
        disable_nagle_algorithm = True  # or each kept-alive answer waits on a delayed ACK

        def log_message(self, *args):
            pass

        def end_headers(self):
            super().end_headers()
            # a kept connection the server closes after its answer, as an idle timeout does, with no word in it
            if fake.drop:
                fake.drop -= 1
                self.close_connection = True

        def do_GET(self):
            u = urllib.parse.urlsplit(self.path)
            fake.requests.append((u.path, self.headers.get('Authorization'), self.headers.get('User-Agent')))
            for prefix, statuses in fake.failures.items():
                if u.path.startswith(fake.base + prefix) and statuses:
                    status = statuses.pop(0)
                    body = json.dumps(
                        {'message': 'You are being rate limited.', 'retry_after': 0.25, 'global': False}
                        if status == 429
                        else {'message': 'boom'}
                    ).encode()
                    self.send_response(status)
                    self.send_header('Content-Length', str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
            if u.path.startswith('/files/'):
                data = fake.files.get(u.path[len('/files/') :])
                if data is None:
                    self.send_response(404)
                    self.send_header('Content-Length', '0')
                    self.end_headers()
                    return
                self.send_response(200)
                self.send_header('Content-Length', str(len(data)))
                name = u.path[len('/files/') :]
                if name in fake.types:
                    self.send_header('Content-Type', fake.types[name])
                self.end_headers()
                if u.path.endswith('/' + str(fake.cut)):
                    self.wfile.write(data[: len(data) // 2])
                    self.close_connection = True
                    return
                self.wfile.write(data)
                return
            status, body = fake.answer(u.path, urllib.parse.parse_qs(u.query))
            data = json.dumps(body).encode()
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            if u.path.endswith('/messages'):
                self.send_header('X-RateLimit-Remaining', '0')
                self.send_header('X-RateLimit-Reset-After', '0.5')
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    fake.port = server.server_address[1]
    threading.Thread(target=server.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()
    return server


class Base(unittest.TestCase):
    platform = 'discord'
    base = '/api/v10'

    def setUp(self):
        self.dir = pathlib.Path(tempfile.mkdtemp())
        self.fake = Fake(self.base)
        self.server = serve(self.fake)
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.sleeps = []
        self.env = self.dir / 'chatbackup.env'
        P = self.platform.upper()
        self.env.write_text(
            f'CHATBACKUP_DIR={self.dir / "backup"}\nCHATBACKUP_{P}_API=http://127.0.0.1:'
            f'{self.fake.port}{self.base}\nCHATBACKUP_{P}_TOKEN={TOKEN}\n'
            f'CHATBACKUP_{P}_GUILD={GUILD}\n'
        )
        self.env.chmod(0o600)
        self.root = self.dir / 'backup' / self.platform

    def run_pass(self, full=False):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = cb.run(str(self.env), full, sleep=self.sleeps.append)
        self.out, self.err = out.getvalue(), err.getvalue()
        self.assertNotIn(TOKEN, self.out + self.err)
        return status

    def kept(self, channel):
        out = {}
        d = self.root / 'channels' / channel
        for f in sorted(d.glob('*.jsonl')):
            for line in f.read_text().splitlines():
                e = json.loads(line)
                out[e['message']['id']] = e
        return out

    def report(self):
        return json.loads(max((self.root / 'reports').glob('*.json'), key=lambda p: p.stat().st_mtime_ns).read_text())


class FirstPass(Base):
    def test_everything_of_a_first_pass(self):
        f = self.fake
        f.files = {'a.png': b'a' * 300, 'b.log': b'log line\n' * 50}
        m1 = sf(2026, 10, 14)
        m2 = sf(2026, 11, 2)
        f.add('10', m1, 'first', files=['a.png'], reactions={'\U0001f44d': ['5', '6']})
        f.add('10', m2, 'second', files=['b.log'])
        f.pins['10'] = [(m1, '2026-11-03T00:00:00+00:00')]
        thread = {
            'id': '20',
            'name': 'a thread',
            'type': 11,
            'parent_id': '10',
            'thread_metadata': {'archive_timestamp': '2026-11-20T00:00:00+00:00'},
        }
        f.archived['public']['10'] = [thread]
        f.add('20', sf(2026, 11, 19), 'in the thread')
        self.assertEqual(self.run_pass(), 1)  # #staff is forbidden
        kept = self.kept('10')
        self.assertEqual(list(kept), [m1, m2])
        self.assertTrue((self.root / 'channels' / '10' / '2026-10.jsonl').is_file())
        self.assertTrue((self.root / 'channels' / '10' / '2026-11.jsonl').is_file())
        a = kept[m1]['files'][0]
        self.assertEqual((self.root / a['path']).read_bytes(), b'a' * 300)
        self.assertEqual(a['sha256'], __import__('hashlib').sha256(b'a' * 300).hexdigest())
        self.assertEqual(kept[m1]['reactions'], {'\U0001f44d': ['5', '6']})
        self.assertIsNone(kept[m1]['missing_since'])
        self.assertEqual(list(self.kept('20')), [sf(2026, 11, 19)])
        guild = json.loads((self.root / 'guild.json').read_text())
        self.assertEqual([r['name'] for r in guild['roles']], ['@everyone', 'mod'])
        self.assertEqual([t['id'] for t in guild['threads']], ['20'])
        self.assertEqual([c['name'] for c in guild['channels']], ['general', 'staff', 'talk', 'forum'])
        pins = json.loads((self.root / 'channels' / '10' / 'pins.json').read_text())
        self.assertEqual(pins, [{'message_id': m1, 'pinned_at': '2026-11-03T00:00:00+00:00'}])
        self.assertIn('#staff (11): not read whole, discord answers 403 Missing Access', self.err)
        self.assertIn('#staff (11): its archived private threads are not backed up, discord answers 403', self.err)
        self.assertIn('discord: full pass, 2 of 3 channels and threads read whole, 3 new messages', self.out)
        r = self.report()
        self.assertEqual(r['totals']['files'], 2)
        self.assertEqual(
            {c['name']: c['answer'] for c in r['channels']},
            {'general': 'ok', 'staff': '403 Missing Access', 'a thread': 'ok'},
        )
        self.assertTrue(all(req[1] == 'Bot ' + TOKEN for req in f.requests if not req[0].startswith('/files/')))
        self.assertTrue(all(req[1] is None for req in f.requests if req[0].startswith('/files/')))
        self.assertIn(0.5, self.sleeps)  # X-RateLimit-Remaining 0 waits X-RateLimit-Reset-After


class Passes(Base):
    def setUp(self):
        super().setUp()
        self.fake.forbidden = set()
        self.fake.files = {'a.png': b'A' * 64}
        self.m = [sf(2026, 10, 1 + i) for i in range(5)] + [sf(2026, 11, 1 + i) for i in range(5)]
        for i, mid in enumerate(self.m):
            self.fake.add('10', mid, f'message {i}', files=['a.png'] if i == 2 else ())
        self.assertEqual(self.run_pass(), 0, self.err)

    def mtimes(self):
        d = self.root / 'channels' / '10'
        return {p.name: (p.stat().st_ino, p.stat().st_mtime_ns) for p in d.glob('*.jsonl')}

    def test_an_incremental_pass_appends_only_what_came(self):
        before = self.mtimes()
        new = sf(2026, 11, 20)
        self.fake.add('10', new, 'new one')
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertIn('incremental pass', self.out)
        self.assertEqual(list(self.kept('10'))[-1], new)
        self.assertEqual(len(self.kept('10')), 11)
        self.assertEqual(self.mtimes()['2026-10.jsonl'], before['2026-10.jsonl'])
        self.assertEqual(self.report()['totals']['new'], 1)
        msg_calls = [r for r in self.fake.requests if r[0].endswith('/channels/10/messages')]
        self.assertTrue(msg_calls)

    def test_many_pages_forward(self):
        for i in range(250):
            self.fake.add('10', sf(2026, 12, 1, i), f'burst {i}')
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertEqual(len(self.kept('10')), 260)
        self.assertEqual(self.report()['totals']['new'], 250)

    def test_a_full_pass_keeps_edits_and_marks_deletes(self):
        before = self.mtimes()
        self.fake.messages['10'][self.m[7]]['content'] = 'edited'
        self.fake.messages['10'][self.m[7]]['edited_timestamp'] = '2026-12-01T00:00:00+00:00'
        del self.fake.messages['10'][self.m[8]]
        self.assertEqual(self.run_pass(full=True), 0, self.err)
        kept = self.kept('10')
        self.assertEqual(kept[self.m[7]]['message']['content'], 'edited')
        self.assertTrue(kept[self.m[8]]['missing_since'])
        self.assertEqual(kept[self.m[8]]['message']['content'], 'message 8')
        self.assertIsNone(kept[self.m[9]]['missing_since'])
        t = self.report()['totals']
        self.assertEqual((t['edited'], t['missing'], t['new']), (1, 1, 0))
        # October changed in nothing but its attachment's signature: not written again
        self.assertEqual(self.mtimes()['2026-10.jsonl'], before['2026-10.jsonl'])
        self.assertNotEqual(self.mtimes()['2026-11.jsonl'], before['2026-11.jsonl'])

    def test_a_month_wholly_deleted_and_an_empty_channel(self):
        for mid in self.m[:5]:
            del self.fake.messages['10'][mid]
        self.assertEqual(self.run_pass(full=True), 0, self.err)
        kept = self.kept('10')
        self.assertTrue(all(kept[mid]['missing_since'] for mid in self.m[:5]))
        self.assertTrue(all(not kept[mid]['missing_since'] for mid in self.m[5:]))
        self.fake.messages['10'] = {}
        self.assertEqual(self.run_pass(full=True), 0, self.err)
        self.assertTrue(all(e['missing_since'] for e in self.kept('10').values()))
        self.assertEqual(len(self.kept('10')), 10)

    def test_a_full_pass_cut_short_marks_nothing_missing(self):
        # page 1 (November, the newest 100) answers, then the next fails every try
        for i in range(120):
            self.fake.add('10', sf(2026, 11, 10, i), f'more {i}')
        self.assertEqual(self.run_pass(), 0, self.err)
        del self.fake.messages['10'][self.m[0]]
        calls = {'n': 0}
        answer = self.fake.answer

        def flaky(path, query):
            if path.endswith('/channels/10/messages') and 'before' in {k: v for k, v in query.items()}:
                calls['n'] += 1
                return 403, {'message': 'Missing Access'}
            return answer(path, query)

        self.fake.answer = flaky
        self.assertEqual(self.run_pass(full=True), 1)
        self.assertIn('#general (10): not read whole, discord answers 403 Missing Access', self.err)
        self.assertFalse(any(e['missing_since'] for e in self.kept('10').values()))

    def test_429_and_500_are_waited_out(self):
        self.fake.add('10', sf(2026, 11, 21), 'later')
        self.fake.failures['/channels/10/messages'] = [429, 500]
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertIn(0.25, self.sleeps)  # the 429's retry_after
        self.assertIn(2, self.sleeps)  # the 500's first wait
        self.assertEqual(len(self.kept('10')), 11)

    def test_connections_the_server_closed_are_opened_again(self):
        self.fake.files['c.bin'] = b'c' * 10
        for i in range(3):
            self.fake.add('10', sf(2026, 11, 21, i), 'later', files=['c.bin'])
        self.fake.drop = 1000
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertEqual(len(self.kept('10')), 13)
        self.assertEqual(self.report()['totals']['files'], 3)

    def test_a_server_that_keeps_failing_is_named(self):
        self.fake.failures['/channels/10/messages'] = [500] * 10
        self.fake.add('10', sf(2026, 11, 21), 'later')
        self.assertEqual(self.run_pass(), 1)
        self.assertIn('#general (10): not read whole, discord answers 500 boom', self.err)

    def test_a_file_that_comes_short_is_retried_next_pass(self):
        self.fake.files['c.bin'] = b'c' * 100
        mid = sf(2026, 11, 22)
        m = self.fake.add('10', mid, 'with a file', files=['c.bin'])
        m['attachments'][0]['size'] = 120  # the platform says 120, 100 come
        self.assertEqual(self.run_pass(), 1)
        self.assertIn(f'message {mid} in 10: attachment {mid}0 c.bin: 100 bytes came, discord says 120', self.err)
        e = self.kept('10')[mid]
        self.assertIn('error', e['files'][0])
        self.assertFalse(list((self.root / 'files' / '10' / mid).glob('*')))
        state = json.loads((self.root / 'state.json').read_text())
        self.assertEqual(state['pending'], [['10', mid]])
        self.assertEqual(self.run_pass(full=True), 1)
        self.assertEqual(self.err.count(f'attachment {mid}0 c.bin'), 1)  # a full pass tries it once
        m['attachments'][0]['size'] = 100
        self.assertEqual(self.run_pass(), 0, self.err)
        e = self.kept('10')[mid]
        self.assertEqual(e['files'][0]['size'], 100)
        self.assertEqual(json.loads((self.root / 'state.json').read_text())['pending'], [])

    def test_a_converted_image_keeps_the_file_its_address_serves(self):
        self.fake.files['shot.png'] = b'p' * 300
        mid = sf(2026, 11, 23)
        m = self.fake.add('10', mid, 'a screenshot', files=['shot.png'])
        m['attachments'][0].update({'size': 120, 'content_type': 'image/webp', 'original_content_type': 'image/png'})
        self.assertEqual(self.run_pass(), 0, self.err)
        f = self.kept('10')[mid]['files'][0]
        self.assertEqual((f['size'], f['platform_size']), (300, 120))
        self.assertIn('gives it as image/webp, its address serves the image/png', f['note'])

    def test_an_image_whose_address_serves_another_type_is_kept(self):
        self.fake.files['shot2.png'] = b'q' * 400
        self.fake.types['shot2.png'] = 'image/png'
        mid = sf(2026, 11, 24)
        m = self.fake.add('10', mid, 'a screenshot', files=['shot2.png'])
        m['attachments'][0].update({'size': 150, 'content_type': 'image/jpeg'})
        self.assertEqual(self.run_pass(), 0, self.err)
        f = self.kept('10')[mid]['files'][0]
        self.assertEqual((f['size'], f['platform_size']), (400, 150))
        self.assertIn('gives it as image/jpeg, its address serves the image/png', f['note'])

    def test_an_image_of_another_size_and_the_same_type_is_kept(self):
        self.fake.files['same.jpg'] = b's' * 400
        self.fake.types['same.jpg'] = 'image/jpeg'
        mid = sf(2026, 11, 24, 1)
        m = self.fake.add('10', mid, 'same type', files=['same.jpg'])
        m['attachments'][0].update({'size': 1500, 'content_type': 'image/jpeg'})
        self.assertEqual(self.run_pass(), 0, self.err)
        f = self.kept('10')[mid]['files'][0]
        self.assertEqual((f['size'], f['platform_size']), (400, 1500))
        self.assertEqual(f['note'], 'discord gives 1500 bytes for this image, its address served 400')

    def test_a_file_that_is_no_image_keeps_the_size_check(self):
        self.fake.files['log.txt'] = b'l' * 400
        self.fake.types['log.txt'] = 'text/plain; charset=utf-8'
        mid = sf(2026, 11, 24, 2)
        m = self.fake.add('10', mid, 'a log', files=['log.txt'])
        m['attachments'][0].update({'size': 150, 'content_type': 'text/plain; charset=utf-8'})
        self.assertEqual(self.run_pass(), 1)
        self.assertIn('log.txt: 400 bytes came, discord says 150', self.err)

    def test_a_file_cut_short_is_not_kept(self):
        self.fake.files['big.bin'] = b'b' * 5000
        self.fake.cut = 'big.bin'
        mid = sf(2026, 11, 23)
        self.fake.add('10', mid, 'big', files=['big.bin'])
        self.assertEqual(self.run_pass(), 1)
        self.assertIn(f'attachment {mid}0 big.bin: 2500 bytes came of the 5000 its address announced', self.err)
        self.assertEqual(self.err.count('big.bin'), 1)
        self.assertFalse(list((self.root / 'files' / '10' / mid).glob('*')))

    def test_a_missing_file_is_named(self):
        mid = sf(2026, 11, 23)
        self.fake.files['gone.bin'] = b'x'
        self.fake.add('10', mid, 'file gone', files=['gone.bin'])
        del self.fake.files['gone.bin']
        self.assertEqual(self.run_pass(), 1)
        self.assertIn("the file's address answers 404", self.err)

    def test_a_deleted_message_leaves_the_pending_list(self):
        self.fake.files['c.bin'] = b'c' * 10
        mid = sf(2026, 11, 22)
        m = self.fake.add('10', mid, 'with a file', files=['c.bin'])
        m['attachments'][0]['size'] = 11
        self.run_pass()
        del self.fake.messages['10'][mid]
        self.assertEqual(self.run_pass(), 1)
        self.assertIn(f'message {mid} in 10: deleted before its files could be kept', self.err)
        self.assertEqual(json.loads((self.root / 'state.json').read_text())['pending'], [])

    def test_a_file_taken_off_by_an_edit_stays(self):
        mid = self.m[2]
        kept = self.kept('10')[mid]['files'][0]
        self.fake.messages['10'][mid]['attachments'] = []
        self.fake.messages['10'][mid]['edited_timestamp'] = '2026-12-02T00:00:00+00:00'
        self.assertEqual(self.run_pass(full=True), 0, self.err)
        f = self.kept('10')[mid]['files'][0]
        self.assertEqual((f['id'], f['sha256']), (kept['id'], kept['sha256']))
        self.assertTrue(f['removed_since'])
        self.assertTrue((self.root / f['path']).is_file())

    def test_a_reaction_added_later_is_seen_by_a_full_pass(self):
        m = self.fake.messages['10'][self.m[1]]
        m['reactions'] = [{'emoji': {'id': '55', 'name': 'wimsy'}, 'count': 3}]
        self.fake.reactions[('10', self.m[1], 'wimsy:55')] = ['1', '2', '3']
        self.assertEqual(self.run_pass(full=True), 0, self.err)
        self.assertEqual(self.kept('10')[self.m[1]]['reactions'], {'wimsy:55': ['1', '2', '3']})
        self.assertEqual(self.report()['totals']['changed'], 1)

    def test_a_full_pass_comes_when_due(self):
        state_path = self.root / 'state.json'
        state = json.loads(state_path.read_text())
        state['last_full'] = '2000-01-01T00:00:00Z'
        state_path.write_text(json.dumps(state))
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertIn('full pass', self.out)
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertIn('incremental pass', self.out)

    def test_threads_archived_and_lost(self):
        t = {
            'id': '30',
            'name': 'old',
            'type': 11,
            'parent_id': '10',
            'thread_metadata': {'archive_timestamp': '2026-11-25T00:00:00+00:00'},
        }
        self.fake.archived['public']['10'] = [t]
        self.fake.add('30', sf(2026, 11, 24), 'thread message')
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertEqual(len(self.kept('30')), 1)
        # an archived thread already read is not read again by a pass that is not full
        self.fake.requests.clear()
        self.assertEqual(self.run_pass(), 0, self.err)
        self.assertFalse([r for r in self.fake.requests if r[0].endswith('/channels/30/messages')])
        # gone from every listing: a full pass marks it missing in guild.json and keeps its messages
        self.fake.archived['public']['10'] = []
        self.assertEqual(self.run_pass(full=True), 0, self.err)
        guild = json.loads((self.root / 'guild.json').read_text())
        self.assertTrue(guild['threads'][0]['missing_since'])
        self.assertEqual(len(self.kept('30')), 1)

    def test_a_failed_thread_listing_marks_no_thread_missing(self):
        t = {
            'id': '30',
            'name': 'old',
            'type': 11,
            'parent_id': '10',
            'thread_metadata': {'archive_timestamp': '2026-11-25T00:00:00+00:00'},
        }
        self.fake.archived['private']['10'] = [t]
        self.assertEqual(self.run_pass(), 0, self.err)
        self.fake.forbidden = {'/channels/10/threads/archived/private'}
        self.assertEqual(self.run_pass(full=True), 1)
        guild = json.loads((self.root / 'guild.json').read_text())
        self.assertIsNone(guild['threads'][0]['missing_since'])

    def test_a_second_pass_while_one_runs_does_nothing(self):
        fd = cb.lock(str(self.dir / 'backup'))
        err = io.StringIO()
        with contextlib.redirect_stderr(err), self.assertRaises(SystemExit) as cm:
            cb.run(str(self.env), sleep=self.sleeps.append)
        self.assertEqual(cm.exception.code, cb.EXIT_LOCKED)
        self.assertIn(f'pid {os.getpid()}', err.getvalue())
        os.close(fd)

    def test_status(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            cb.status(str(self.env))
        self.assertIn(f'discord ({GUILD}): last pass', out.getvalue())
        self.assertIn('2 channels and threads kept', out.getvalue())


class FluxerPass(Base):
    platform = 'fluxer'
    base = '/api/v1'

    def test_fluxer_and_an_expired_attachment(self):
        self.fake.forbidden = set()
        self.fake.files = {'a.png': b'z' * 10}
        mid = sf(2026, 12, 5)
        m = self.fake.add('10', mid, 'from fluxer', files=['a.png'])
        m['attachments'][0].update({'_expired': True})
        render = self.fake.render

        def expired(msg):
            out = render(msg)
            for a in out['attachments']:
                if a.pop('_expired', False):
                    a['url'] = a['proxy_url'] = None
                    a['expired'] = True
                    a['expires_at'] = '2026-12-06T00:00:00Z'
            return out

        self.fake.render = expired
        self.assertEqual(self.run_pass(), 1)
        self.assertIn('fluxer: full pass', self.out)
        self.assertIn(f'attachment {mid}0 a.png: expired on fluxer (expires_at 2026-12-06T00:00:00Z)', self.err)
        self.assertEqual(list(self.kept('10')), [mid])
        self.assertTrue(all(r[0].startswith('/api/v1/') for r in self.fake.requests))


class Settings(unittest.TestCase):
    def env(self, text):
        p = pathlib.Path(tempfile.mkdtemp()) / 'e.env'
        p.write_text(text)
        return str(p)

    def check(self, text, words):
        with self.assertRaises(cb.SettingsError) as cm:
            cb.platforms(cb.read_env(self.env(text)), 'e.env')
        self.assertIn(words, str(cm.exception))
        self.assertNotIn('secret.value', str(cm.exception))

    def test_unknown_key(self):
        self.check(
            'CHATBACKUP_DISCORD_TOKEN=secret.value\nCHATBACKUP_DISCORD_GUILD=1\nCHATBACKUP_DIRR=/x\n',
            'CHATBACKUP_DIRR is no setting of chatbackup',
        )

    def test_token_without_guild(self):
        self.check('CHATBACKUP_FLUXER_TOKEN=secret.value\n', 'CHATBACKUP_FLUXER_GUILD is not')

    def test_guild_without_token(self):
        self.check('CHATBACKUP_DISCORD_GUILD=5\n', 'CHATBACKUP_DISCORD_GUILD is 5 and CHATBACKUP_DISCORD_TOKEN is not')

    def test_bad_guild_and_hours(self):
        self.check(
            'CHATBACKUP_DISCORD_TOKEN=secret.value\nCHATBACKUP_DISCORD_GUILD=abc\n',
            'CHATBACKUP_DISCORD_GUILD=abc is no server id',
        )
        self.check(
            'CHATBACKUP_DISCORD_TOKEN=secret.value\nCHATBACKUP_DISCORD_GUILD=1\nCHATBACKUP_FULL_HOURS=0\n',
            'CHATBACKUP_FULL_HOURS=0 is not a whole number of hours, 1 or more',
        )

    def test_nothing_to_back_up(self):
        self.check('CHATBACKUP_DIR=/x\n', 'nothing to back up')

    def test_defaults(self):
        root, hours, targets = cb.platforms(
            cb.read_env(self.env('CHATBACKUP_DISCORD_TOKEN="secret.value"\nCHATBACKUP_DISCORD_GUILD=1\n')), 'e.env'
        )
        self.assertEqual((root, hours), ('/var/db/chatbackup', 24))
        self.assertEqual(targets, [('discord', 'https://discord.com/api/v10', 'secret.value', '1')])

    def test_main_usage_and_errors(self):
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertEqual(cb.main(['chatbackup', 'status', '--full']), 2)
            self.assertEqual(cb.main(['chatbackup', 'run', self.env('CHATBACKUP_X=1\n')]), 2)
        self.assertIn('usage:', err.getvalue())
        self.assertIn('CHATBACKUP_X is no setting', err.getvalue())


class Pieces(unittest.TestCase):
    def test_month_and_fingerprint(self):
        self.assertEqual(cb.month_of(sf(2026, 2, 28)), '2026-02')
        a = {'attachments': [{'url': 'https://cdn/x.png?ex=1&is=2&hm=' + 'a' * 64}]}
        b = {'attachments': [{'url': 'https://cdn/x.png?ex=3&is=4&hm=' + 'b' * 64}]}
        self.assertEqual(cb.fingerprint(a), cb.fingerprint(b))
        self.assertNotEqual(cb.fingerprint(a), cb.fingerprint({'attachments': [{'url': 'https://cdn/y.png'}]}))

    def test_last_id_reads_the_newest_month(self):
        d = tempfile.mkdtemp()
        ch = cb.Channel(d, '1')
        self.assertIsNone(ch.last_id())
        ch.append([{'message': {'id': sf(2026, 1, 1)}}, {'message': {'id': sf(2026, 3, 1)}}])
        self.assertEqual(ch.last_id(), sf(2026, 3, 1))
        with open(ch.path('2026-03'), 'a') as f:
            f.write('{"cut')
        with self.assertRaises(SystemExit) as cm:
            ch.last_id()
        self.assertIn('its last line is no JSON', str(cm.exception))


if __name__ == '__main__':
    unittest.main()
