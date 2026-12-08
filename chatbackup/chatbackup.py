#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""chatbackup: a Discord server's and a Fluxer community's history, kept in a folder, a pass at a time (cron)

    chatbackup run [--full] [ENV FILE]    default /usr/local/etc/chatbackup/chatbackup.env
    chatbackup status [ENV FILE]          each platform's last pass and full pass, what it holds, what failed

A pass reads, through a bot token, the server's layout (the server, its roles, channels, threads, emojis and
stickers) and the messages each channel and thread got since the last pass; a full pass, once CHATBACKUP_FULL_HOURS
have gone by since the last one (or with --full), reads every message again, so that an edit is kept as last seen and
a message deleted is marked, never removed. Every attachment is downloaded and checked against the size the platform
gives. One pass at a time: a second one, while another goes, says so and does nothing.

Python 3.11 or later, its standard library alone.
"""

import calendar
import csv
import fcntl
import hashlib
import http.client
import io
import json
import os
import re
import socket
import sys
import time
import urllib.parse

ENV_FILE = '/usr/local/etc/chatbackup/chatbackup.env'
# Discord's snowflake epoch, which Fluxer shares (2015-01-01T00:00:00Z)
EPOCH_MS = 1420070400000
USER_AGENT = 'DiscordBot (https://github.com/scarletnx/wimsy-core, 1)'
PAGE = 100
# channel types that hold messages: text, voice, announcement, stage, and the three thread types
MESSAGE_TYPES = (0, 2, 5, 13, 10, 11, 12)
THREAD_TYPES = (10, 11, 12)
# channel types that hold threads: text, announcement, forum, media; private threads live in text channels only
THREAD_PARENTS = (0, 5, 15, 16)
RETRIES = 4  # a 5xx or a dropped connection, tried again after 2, 4 and 8 seconds
RATE_WAITS = 20  # 429s waited out for one request before it counts as failed
EXIT_LOCKED = 75  # EX_TEMPFAIL: another pass holds the lock


class SettingsError(Exception):
    pass


class ApiError(Exception):
    def __init__(self, status, message):
        super().__init__(f'{status} {message}'.strip())
        self.status = status


# ---- settings ----


class Settings:
    """The env file's values: a call with a key and its default gives the key's value, or the default; a CHATBACKUP_
    key the file sets that no call asked for is refused by unknown()."""

    def __init__(self, env):
        self.env, self.asked = env, set()

    def __call__(self, name, default=None):
        self.asked.add(name)
        return self.env.get(name) or default

    def unknown(self):
        return [k for k in self.env if k.startswith('CHATBACKUP_') and k not in self.asked]


def read_text(path):
    with open(path) as f:
        return f.read()


def read_env(path):
    try:
        text = read_text(path)
    except OSError as e:
        raise SettingsError(f'{path}: {e.strerror}') from None
    env = {}
    for number, line in enumerate(text.splitlines(), 1):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        if '=' not in line:
            raise SettingsError(f'{path}:{number}: no KEY=VALUE here')
        key, value = line.split('=', 1)
        env[key.strip()] = value.strip().strip('"\'')
    return env


def platforms(env, path):
    """(folder, hours between full passes, [(name, api, token, guild)] of the platforms the env file sets)."""
    setting = Settings(env)
    out = []
    root = setting("CHATBACKUP_DIR", "/var/db/chatbackup")
    full_hours = setting("CHATBACKUP_FULL_HOURS", "24")
    for name, api, token, guild in (
        (
            'discord',
            setting("CHATBACKUP_DISCORD_API", "https://discord.com/api/v10"),
            setting("CHATBACKUP_DISCORD_TOKEN"),
            setting("CHATBACKUP_DISCORD_GUILD"),
        ),
        (
            'fluxer',
            setting("CHATBACKUP_FLUXER_API", "https://fluxer.com/api/v1"),
            setting("CHATBACKUP_FLUXER_TOKEN"),
            setting("CHATBACKUP_FLUXER_GUILD"),
        ),
    ):
        if token and not guild:
            raise SettingsError(
                f'{path}: CHATBACKUP_{name.upper()}_TOKEN is set and CHATBACKUP_{name.upper()}_GUILD '
                f'is not: the pass needs the server it backs up'
            )
        if guild and not token:
            raise SettingsError(
                f'{path}: CHATBACKUP_{name.upper()}_GUILD is {guild} and CHATBACKUP_{name.upper()}_TOKEN is not set'
            )
        if guild and not guild.isdigit():
            raise SettingsError(f'{path}: CHATBACKUP_{name.upper()}_GUILD={guild} is no server id (digits)')
        if token:
            out.append((name, api.rstrip('/'), token, guild))
    for key in setting.unknown():
        raise SettingsError(f'{path}: {key} is no setting of chatbackup (its settings: docs/CHATBACKUP.md)')
    if not full_hours.isdigit() or int(full_hours) < 1:
        raise SettingsError(f'{path}: CHATBACKUP_FULL_HOURS={full_hours} is not a whole number of hours, 1 or more')
    if not out:
        raise SettingsError(
            f'{path}: neither CHATBACKUP_DISCORD_TOKEN nor CHATBACKUP_FLUXER_TOKEN is set: nothing to back up'
        )
    return root, int(full_hours), out


# ---- HTTP ----


class Http:
    """One kept-alive connection per host; a request that finds its connection closed opens it again."""

    def __init__(self, timeout=60):
        self.timeout = timeout
        self.connections = {}

    def close(self):
        for conn in self.connections.values():
            conn.close()
        self.connections.clear()

    def _connection(self, scheme, host):
        key = (scheme, host)
        if key not in self.connections:
            kind = http.client.HTTPSConnection if scheme == 'https' else http.client.HTTPConnection
            self.connections[key] = kind(host, timeout=self.timeout)
        return self.connections[key]

    def request(self, url, headers, sink=None):
        """(status, headers, body bytes); with sink, a 200's body is written to it and body is b''. A kept connection
        the server closed meanwhile is opened again once, before anything reached sink."""
        u = urllib.parse.urlsplit(url)
        path = u.path + ('?' + u.query if u.query else '')
        for attempt in (1, 2):
            conn = self._connection(u.scheme, u.netloc)
            wrote = False
            try:
                conn.request('GET', path, headers=dict(headers, **{'User-Agent': USER_AGENT}))
                r = conn.getresponse()
                if sink is not None and r.status == 200:
                    while block := r.read(1 << 16):
                        wrote = True
                        sink(block)
                    return r.status, r.headers, b''
                return r.status, r.headers, r.read()
            except (
                http.client.RemoteDisconnected,
                http.client.CannotSendRequest,
                BrokenPipeError,
                ConnectionResetError,
            ):
                conn.close()
                del self.connections[(u.scheme, u.netloc)]
                if attempt == 2 or wrote:
                    raise
        raise AssertionError('unreachable')


class Api:
    """A platform's REST API through a bot token: rate limits waited out, a 5xx or a dropped connection tried again."""

    def __init__(self, name, base, token, http_client=None, sleep=time.sleep):
        self.name, self.base, self.token = name, base, token
        self.http = http_client or Http()
        self.sleep = sleep
        self.calls = 0

    def get(self, path):
        url = self.base + path
        errors = limited = 0
        while True:
            self.calls += 1
            try:
                status, headers, body = self.http.request(url, {'Authorization': 'Bot ' + self.token})
            except (OSError, http.client.HTTPException) as e:
                errors += 1
                if errors == RETRIES:
                    raise ApiError(0, f'no answer from {self.name} after {RETRIES} tries ({e})') from None
                self.sleep(2**errors)
                continue
            if headers.get('X-RateLimit-Remaining') == '0':
                self.sleep(float(headers.get('X-RateLimit-Reset-After') or 1))
            if status == 200:
                return json.loads(body)
            data = {}
            try:
                data = json.loads(body) if body else {}
            except ValueError:
                pass
            message = data.get('message', '') if isinstance(data, dict) else ''
            if status == 429:
                limited += 1
                if limited > RATE_WAITS:
                    raise ApiError(429, f'still rate limited after {RATE_WAITS} waits')
                self.sleep(float(data.get('retry_after') or headers.get('Retry-After') or 1))
                continue
            if status >= 500:
                errors += 1
                if errors < RETRIES:
                    self.sleep(2**errors)
                    continue
            raise ApiError(status, message)


# ---- the store ----


def now_iso():
    return time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())


def month_of(snowflake):
    return time.strftime('%Y-%m', time.gmtime(((int(snowflake) >> 22) + EPOCH_MS) / 1000))


def write_atomic(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    tmp = path + '.new'
    with open(tmp, 'w') as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def write_json(path, value):
    """Written only when it changed, so that a snapshot keeps no copy of a file that did not."""
    text = json.dumps(value, indent=1, sort_keys=True) + '\n'
    try:
        if read_text(path) == text:
            return False
    except OSError:
        pass
    write_atomic(path, text)
    return True


SIGNED = re.compile(r'\?[^"\s]*\bhm=[0-9a-f]+[^"\s]*')


def fingerprint(message):
    """The message as JSON with the signatures of its media addresses left out: a URL signed again (each fetch signs
    it anew, for a day) is not an edit."""
    return SIGNED.sub('', json.dumps(message, sort_keys=True))


class Channel:
    """A channel's or a thread's messages, one JSON envelope a line, a file a month (by the message's id), in id
    order: {"message": as the platform gave it last, "seen": when, "missing_since": when a full pass first did not
    find it, "files": [...], "reactions": {emoji: [user ids]}}."""

    def __init__(self, root, channel_id):
        self.dir = os.path.join(root, 'channels', channel_id)

    def months(self):
        try:
            return sorted(n[:-6] for n in os.listdir(self.dir) if re.fullmatch(r'\d{4}-\d{2}\.jsonl', n))
        except FileNotFoundError:
            return []

    def path(self, month):
        return os.path.join(self.dir, month + '.jsonl')

    def read(self, month):
        try:
            with open(self.path(month)) as f:
                return {e['message']['id']: e for e in map(json.loads, f)}
        except FileNotFoundError:
            return {}

    def write(self, month, envelopes):
        lines = [json.dumps(envelopes[i], sort_keys=True) + '\n' for i in sorted(envelopes, key=int)]
        write_atomic(self.path(month), ''.join(lines))

    def append(self, envelopes):
        by_month = {}
        for e in envelopes:
            by_month.setdefault(month_of(e['message']['id']), []).append(e)
        for month, group in sorted(by_month.items()):
            os.makedirs(self.dir, exist_ok=True)
            with open(self.path(month), 'a') as f:
                for e in group:
                    f.write(json.dumps(e, sort_keys=True) + '\n')
                f.flush()
                os.fsync(f.fileno())

    def last_id(self):
        """The id of the newest message kept: the last line of the newest month, the file being the truth."""
        for month in reversed(self.months()):
            with open(self.path(month), 'rb') as f:
                f.seek(0, os.SEEK_END)
                end = f.tell()
                start = max(0, end - (1 << 20))
                f.seek(start)
                lines = [line for line in f.read().splitlines() if line.strip()]
            if lines:
                try:
                    return json.loads(lines[-1])['message']['id']
                except ValueError:
                    raise SystemExit(
                        f'{self.path(month)}: its last line is no JSON (a pass cut short?): '
                        f'move the file aside and run --full'
                    ) from None
        return None


# ---- a pass ----


class Pass:
    def __init__(self, name, api, root, full, out=print, err=None):
        self.name, self.api, self.root, self.full = name, api, root, full
        self.out = out
        self.err = err or (lambda line: print(line, file=sys.stderr))
        self.started = now_iso()
        self.t0 = time.time()
        self.rows = []
        self.failures = []
        self.state_path = os.path.join(root, 'state.json')
        try:
            self.state = json.loads(read_text(self.state_path))
        except FileNotFoundError:
            self.state = {}
        except ValueError:
            raise SystemExit(f'{self.state_path}: no JSON: move it aside to start again (the messages kept stay)')
        self.state.setdefault('threads', {})
        self.state.setdefault('pending', [])
        # the files to try again are those of passes before: one this pass could not keep it has just tried
        self.pending_before = [list(p) for p in self.state['pending']]
        self.tried = set()

    def fail(self, what):
        self.failures.append(what)
        self.err(f'{self.name}: {what}')

    # -- the layout --
    def layout(self, guild):
        g = self.api.get(f'/guilds/{guild}')
        info = {'guild': g}
        for part in ('roles', 'channels', 'emojis', 'stickers'):
            try:
                info[part] = self.api.get(f'/guilds/{guild}/{part}')
            except ApiError as e:
                info[part] = None
                self.fail(f"the server's {part}: {self.name} answers {e}")
        channels = info['channels'] or []
        threads = {}
        # a thread a full pass does not find is marked missing only when every listing was read
        listed = info['channels'] is not None
        try:
            for t in self.api.get(f'/guilds/{guild}/threads/active').get('threads', []):
                threads[t['id']] = t
            active = set(threads)
        except ApiError as e:
            active = set()
            listed = False
            self.fail(f'the active threads: {self.name} answers {e}')
        for c in channels:
            if c['type'] not in THREAD_PARENTS:
                continue
            for kind in ('public', 'private') if c['type'] == 0 else ('public',):
                try:
                    for t in self.archived(c['id'], kind):
                        threads[t['id']] = t
                except ApiError as e:
                    listed = False
                    self.fail(
                        f'#{c["name"]} ({c["id"]}): its archived {kind} threads are not backed up, '
                        f'{self.name} answers {e} to their listing'
                    )
        known = self.state['threads']
        for tid, t in threads.items():
            known[tid] = dict(t, missing_since=None)
        if self.full and listed:
            for tid, t in known.items():
                if tid not in threads and not t.get('missing_since'):
                    t['missing_since'] = self.started
        info['threads'] = sorted(known.values(), key=lambda t: int(t['id']))
        write_json(os.path.join(self.root, 'guild.json'), info)
        return channels, active

    def archived(self, channel_id, kind):
        """A channel's archived threads, newest archived first; a pass that is not full stops at a page it knows."""
        before = ''
        while True:
            page = self.api.get(
                f'/channels/{channel_id}/threads/archived/{kind}?limit={PAGE}'
                + (f'&before={urllib.parse.quote(before)}' if before else '')
            )
            threads = page.get('threads', [])
            yield from threads
            known = self.state['threads']
            if (
                not self.full
                and threads
                and all(
                    t['id'] in known
                    and known[t['id']].get('thread_metadata', {}).get('archive_timestamp')
                    == t.get('thread_metadata', {}).get('archive_timestamp')
                    for t in threads
                )
            ):
                return
            if not page.get('has_more') or not threads:
                return
            before = threads[-1]['thread_metadata']['archive_timestamp']

    # -- messages --
    def envelope(self, channel_id, message):
        e = {'message': message, 'seen': self.started, 'missing_since': None, 'files': [], 'reactions': {}}
        self.fetch_files(channel_id, e)
        self.fetch_reactions(channel_id, e)
        return e

    def fetch_files(self, channel_id, e):
        """Each attachment not yet kept whole: fetched, its size checked against the platform's, its SHA-256 kept."""
        m = e['message']
        self.tried.add((channel_id, m['id']))
        kept = {f['id']: f for f in e['files'] if 'sha256' in f}
        files = []
        for a in m.get('attachments', []):
            if a['id'] in kept and os.path.isfile(os.path.join(self.root, kept[a['id']]['path'])):
                files.append(kept[a['id']])
                continue
            safe = re.sub(r'[^A-Za-z0-9._-]', '_', a.get('filename', 'file'))[-100:]
            rel = os.path.join('files', channel_id, m['id'], f'{a["id"]}-{safe}')
            entry = {'id': a['id'], 'path': rel, 'size': a.get('size')}
            if not a.get('url'):
                why = 'expired' if a.get('expired') else 'given with no address'
                entry['error'] = f'{why} on {self.name} (expires_at {a.get("expires_at")})'
            else:
                entry.update(self.download(a, os.path.join(self.root, rel)))
            if 'error' in entry:
                self.fail(
                    f'message {m["id"]} in {channel_id}: attachment {a["id"]} {a.get("filename")}: {entry["error"]}'
                )
            else:
                self.counts['files'] += 1
                self.counts['bytes'] += entry['size']
            files.append(entry)
        # a file an edit took off the message stays, as the message's other past does
        now_ids = {a['id'] for a in m.get('attachments', [])}
        for f in kept.values():
            if f['id'] not in now_ids:
                files.append(dict(f, removed_since=f.get('removed_since') or self.started))
        e['files'] = files
        pending = [channel_id, m['id']]
        failed = any('error' in f for f in files)
        if failed and pending not in self.state['pending']:
            self.state['pending'].append(pending)
        elif not failed and pending in self.state['pending']:
            self.state['pending'].remove(pending)

    def download(self, a, path):
        """The file whole: every byte its address announces, and the size the platform gives but for an image's, which
        Discord gives for a copy of its own (a WebP or a JPEG, smaller or larger) while the address serves the file
        that came, saying so in original_content_type, in the type the address answers with, or not at all."""
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + '.part'
        h = hashlib.sha256()
        headers = {}
        with open(tmp, 'wb') as f:

            def sink(block):
                h.update(block)
                f.write(block)

            try:
                status, headers, _ = self.api.http.request(a['url'], {}, sink=sink)
            except (OSError, http.client.HTTPException) as e:
                status = f'nothing whole ({type(e).__name__}: {e})'
        got = os.path.getsize(tmp)
        size, announced = a.get('size'), headers.get('Content-Length') if headers else None
        served = (headers.get('Content-Type') or '').split(';')[0].strip() if headers else ''
        given = (a.get('content_type') or '').split(';')[0].strip()
        original = (a.get('original_content_type') or served).split(';')[0].strip()
        converted = bool(original) and bool(given) and original != given
        image = given.startswith('image/') or original.startswith('image/')
        why = None
        if status != 200:
            why = f"the file's address answers {status}"
        elif announced is not None and got != int(announced):
            why = f'{got} bytes came of the {announced} its address announced'
        elif size is not None and got != size and not image:
            why = f'{got} bytes came, {self.name} says {size}'
        if why:
            os.remove(tmp)
            return {'error': why}
        os.replace(tmp, path)
        out = {'size': got, 'sha256': h.hexdigest()}
        if size is not None and got != size:
            out['platform_size'] = size
            out['note'] = (
                f'{self.name} gives it as {given}, its address serves the {original} it came as'
                if converted
                else f'{self.name} gives {size} bytes for this image, its address served {got}'
            )
        return out

    def fetch_reactions(self, channel_id, e):
        """Who reacted, for each reaction; a super reaction's users under its key with ' (burst)'."""
        m = e['message']
        out = {}
        for r in m.get('reactions') or []:
            emoji = r.get('emoji', {})
            key = f'{emoji["name"]}:{emoji["id"]}' if emoji.get('id') else emoji.get('name', '')
            kinds = [('', 0)]
            if (r.get('count_details') or {}).get('burst'):
                kinds.append((' (burst)', 1))
            for suffix, kind in kinds:
                users, after = [], ''
                try:
                    while True:
                        page = self.api.get(
                            f'/channels/{channel_id}/messages/{m["id"]}/reactions/'
                            f'{urllib.parse.quote(key, safe=":")}?limit={PAGE}'
                            + (f'&type={kind}' if kind else '')
                            + (f'&after={after}' if after else '')
                        )
                        users += [u['id'] for u in page]
                        if len(page) < PAGE:
                            break
                        after = page[-1]['id']
                except ApiError as err:
                    self.fail(
                        f'message {m["id"]} in {channel_id}: who reacted {key}{suffix}: {self.name} answers {err}'
                    )
                    continue
                out[key + suffix] = users
        e['reactions'] = out

    def incremental(self, ch, channel_id):
        after = ch.last_id()
        if after is None:
            return self.read_all(ch, channel_id)
        while True:
            page = self.api.get(f'/channels/{channel_id}/messages?limit={PAGE}&after={after}')
            page.sort(key=lambda m: int(m['id']))
            ch.append([self.envelope(channel_id, m) for m in page])
            self.counts['new'] += len(page)
            if len(page) < PAGE:
                return
            after = page[-1]['id']

    def read_all(self, ch, channel_id):
        """Every message from the newest back, a month at a time: a month read whole is merged with the one kept, and
        a message kept that it no longer has is marked missing; a month the read stopped inside only gains."""
        stored = ch.months()
        current, bucket, before = None, {}, ''
        try:
            while True:
                page = self.api.get(
                    f'/channels/{channel_id}/messages?limit={PAGE}' + (f'&before={before}' if before else '')
                )
                for m in page:
                    month = month_of(m['id'])
                    if month != current:
                        if current is not None:
                            self.merge(ch, channel_id, current, bucket, whole=True)
                        for gone in [s for s in stored if month < s and (current is None or s < current)]:
                            self.merge(ch, channel_id, gone, {}, whole=True)
                        current, bucket = month, {}
                    bucket[m['id']] = m
                if len(page) < PAGE:
                    break
                before = page[-1]['id']
        except ApiError:
            if current is not None:
                self.merge(ch, channel_id, current, bucket, whole=False)
            raise
        if current is not None:
            self.merge(ch, channel_id, current, bucket, whole=True)
        for gone in [s for s in stored if current is None or s < current]:
            self.merge(ch, channel_id, gone, {}, whole=True)

    def merge(self, ch, channel_id, month, fetched, whole):
        kept = ch.read(month)
        changed = False
        for mid, m in fetched.items():
            e = kept.get(mid)
            if e is None:
                kept[mid] = self.envelope(channel_id, m)
                self.counts['new'] += 1
                changed = True
                continue
            if e.get('missing_since'):
                e['missing_since'] = None
                changed = True
            if fingerprint(e['message']) != fingerprint(m):
                if m.get('edited_timestamp') != e['message'].get('edited_timestamp'):
                    self.counts['edited'] += 1
                else:
                    self.counts['changed'] += 1
                reactions_moved = m.get('reactions') != e['message'].get('reactions')
                e['message'], e['seen'] = m, self.started
                self.fetch_files(channel_id, e)
                if reactions_moved:
                    self.fetch_reactions(channel_id, e)
                changed = True
            elif any('error' in f for f in e['files']):
                e['message'] = m
                self.fetch_files(channel_id, e)
                changed = True
        if whole:
            for mid, e in kept.items():
                if mid not in fetched and not e.get('missing_since'):
                    e['missing_since'] = self.started
                    self.counts['missing'] += 1
                    changed = True
        if changed:
            ch.write(month, kept)

    def retry_pending(self):
        """The files a pass before could not keep: their messages fetched again, for addresses signed anew."""
        for channel_id, mid in self.pending_before:
            if [channel_id, mid] not in self.state['pending'] or (channel_id, mid) in self.tried:
                continue
            ch = Channel(self.root, channel_id)
            month = month_of(mid)
            kept = ch.read(month)
            if mid not in kept:
                self.state['pending'].remove([channel_id, mid])
                continue
            try:
                m = self.api.get(f'/channels/{channel_id}/messages/{mid}')
            except ApiError as e:
                if e.status == 404:
                    self.state['pending'].remove([channel_id, mid])
                    self.fail(f'message {mid} in {channel_id}: deleted before its files could be kept')
                else:
                    self.fail(f'message {mid} in {channel_id}: fetched again for its files, {self.name} answers {e}')
                continue
            kept[mid]['message'] = m
            self.fetch_files(channel_id, kept[mid])
            ch.write(month, kept)

    def pins(self, channel_id):
        out, before = [], ''
        while True:
            page = self.api.get(
                f'/channels/{channel_id}/messages/pins?limit=50'
                + (f'&before={urllib.parse.quote(before)}' if before else '')
            )
            items = page.get('items', [])
            out += [{'message_id': i['message']['id'], 'pinned_at': i['pinned_at']} for i in items]
            if not page.get('has_more') or not items:
                break
            before = items[-1]['pinned_at']
        write_json(os.path.join(self.root, 'channels', channel_id, 'pins.json'), out)

    # -- the whole pass --
    def run(self, guild):
        try:
            channels, active = self.layout(guild)
        except ApiError as e:
            self.fail(f'the server {guild}: {self.name} answers {e}: nothing was read')
            return self.finish()
        targets = [c for c in channels if c['type'] in MESSAGE_TYPES]
        threads = self.state['threads']
        for tid, t in sorted(threads.items(), key=lambda kv: int(kv[0])):
            if t.get('missing_since'):
                continue
            # an archived thread takes no message until it is active again, so a pass that is not full reads only the
            # active ones and those it never read
            if self.full or tid in active or not Channel(self.root, tid).months():
                targets.append(t)
        byid = {c['id']: c for c in channels}
        for c in targets:
            self.counts = {'new': 0, 'edited': 0, 'changed': 0, 'missing': 0, 'files': 0, 'bytes': 0}
            ch = Channel(self.root, c['id'])
            answer = 'ok'
            try:
                write_json(os.path.join(ch.dir, 'channel.json'), c)
                if self.full:
                    self.read_all(ch, c['id'])
                else:
                    self.incremental(ch, c['id'])
            except ApiError as e:
                answer = str(e)
                self.fail(f'#{c["name"]} ({c["id"]}): not read whole, {self.name} answers {e}')
            else:
                try:
                    self.pins(c['id'])
                except ApiError as e:
                    answer = f'pins: {e}'
                    self.fail(f'#{c["name"]} ({c["id"]}): its pins, {self.name} answers {e}')
            self.rows.append(
                {
                    'id': c['id'],
                    'name': c['name'],
                    'type': c['type'],
                    'parent': byid.get(c.get('parent_id') or '', {}).get('name', ''),
                    'answer': answer,
                    **self.counts,
                }
            )
        self.counts = {'new': 0, 'edited': 0, 'changed': 0, 'missing': 0, 'files': 0, 'bytes': 0}
        self.retry_pending()
        retried = self.counts
        self.state['last_pass'] = self.started
        if self.full:
            self.state['last_full'] = self.started
        return self.finish(retried)

    def finish(self, retried=None):
        self.state['last_result'] = 'ok' if not self.failures else f'{len(self.failures)} failures'
        write_json(self.state_path, self.state)
        kind = 'full' if self.full else 'incremental'
        total = {k: sum(r[k] for r in self.rows) for k in ('new', 'edited', 'changed', 'missing', 'files', 'bytes')}
        if retried:
            total['files'] += retried['files']
            total['bytes'] += retried['bytes']
        report = {
            'platform': self.name,
            'kind': kind,
            'started': self.started,
            'seconds': round(time.time() - self.t0, 1),
            'api_calls': self.api.calls,
            'totals': total,
            'channels': self.rows,
            'failures': self.failures,
        }
        stamp = self.started.replace(':', '')
        reports = os.path.join(self.root, 'reports')
        n = 1
        while os.path.exists(os.path.join(reports, f'{stamp}-{kind}.json')):  # two passes in one second
            n += 1
            stamp = f'{self.started.replace(":", "")}-{n}'
        write_json(os.path.join(reports, f'{stamp}-{kind}.json'), report)
        table = io.StringIO()
        w = csv.DictWriter(
            table,
            ['id', 'name', 'type', 'parent', 'answer', 'new', 'edited', 'changed', 'missing', 'files', 'bytes'],
            lineterminator='\n',
        )
        w.writeheader()
        w.writerows(self.rows)
        write_atomic(os.path.join(reports, f'{stamp}-{kind}.csv'), table.getvalue())
        read = sum(1 for r in self.rows if r['answer'] == 'ok')
        self.out(
            f'{self.name}: {kind} pass, {read} of {len(self.rows)} channels and threads read whole, '
            f'{total["new"]} new messages, {total["edited"]} edited, {total["changed"]} changed otherwise, '
            f'{total["missing"]} found deleted, {total["files"]} files kept ({total["bytes"] / 1e6:.1f} MB), '
            f'{len(self.failures)} failures; {self.api.calls} requests in {report["seconds"]:.0f} s; report '
            f'{os.path.join(reports, stamp + "-" + kind + ".json")}'
        )
        return 0 if not self.failures else 1


# ---- the commands ----


def lock(root):
    os.makedirs(root, exist_ok=True)
    fd = os.open(os.path.join(root, '.lock'), os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        holder = os.pread(fd, 64, 0).decode(errors='replace').strip()
        print(
            f'chatbackup: another pass holds {os.path.join(root, ".lock")} ({holder or "no pid written"}): this '
            f'one does nothing',
            file=sys.stderr,
        )
        sys.exit(EXIT_LOCKED)
    os.ftruncate(fd, 0)
    os.pwrite(fd, f'pid {os.getpid()} since {now_iso()}\n'.encode(), 0)
    return fd


def due(root, hours):
    try:
        last = json.loads(read_text(os.path.join(root, 'state.json'))).get('last_full')
    except (OSError, ValueError):
        return True
    if not last:
        return True
    return time.time() - calendar.timegm(time.strptime(last, '%Y-%m-%dT%H:%M:%SZ')) >= hours * 3600


def run(path, full=False, http_client=None, sleep=time.sleep):
    root, full_hours, targets = platforms(read_env(path), path)
    fd = lock(root)
    status = 0
    for name, api, token, guild in targets:
        proot = os.path.join(root, name)
        is_full = full or due(proot, full_hours)
        client = http_client or Http()
        p = Pass(name, Api(name, api, token, client, sleep), proot, is_full)
        status = max(status, p.run(guild))
        client.close()
    os.close(fd)
    return status


def status(path):
    root, full_hours, targets = platforms(read_env(path), path)
    for name, _, _, guild in targets:
        proot = os.path.join(root, name)
        try:
            state = json.loads(read_text(os.path.join(proot, 'state.json')))
        except (OSError, ValueError):
            print(f'{name} ({guild}): no pass yet ({proot})')
            continue
        chans = os.path.join(proot, 'channels')
        n = sum(1 for _ in os.listdir(chans)) if os.path.isdir(chans) else 0
        print(
            f'{name} ({guild}): last pass {state.get("last_pass")} ({state.get("last_result")}), last full pass '
            f'{state.get("last_full")} (one every {full_hours} h), {n} channels and threads kept, '
            f'{len(state.get("pending", []))} messages whose files wait for the next pass'
        )
    return 0


def main(argv):
    args = [a for a in argv[1:] if a != '--full']
    full = '--full' in argv[1:]
    if not args or args[0] not in ('run', 'status') or len(args) > 2 or (full and args[0] != 'run'):
        print('usage: chatbackup run [--full] [ENV FILE] | chatbackup status [ENV FILE]', file=sys.stderr)
        return 2
    path = args[1] if len(args) > 1 else ENV_FILE
    try:
        return run(path, full) if args[0] == 'run' else status(path)
    except SettingsError as e:
        print(f'chatbackup: {e}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    socket.setdefaulttimeout(60)
    sys.exit(main(sys.argv))
