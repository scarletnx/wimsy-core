#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""The Discord server's structure, made the same on the Fluxer community: its roles (name, colour, order, hoist,
mentionable, permissions) and its categories and channels (name, type, order, category, topic, NSFW, slowmode, bitrate,
user limit, thread defaults, each role's permission overwrites). Discord is only read. Repeatable: a plan prints what it
would change; apply changes it and keeps which Discord id is which Fluxer id in a state file, so a later sync follows
a rename.

    mirror_guild.py plan|apply --env FILE --discord-guild ID --fluxer-guild ID --state FILE [--delete] [--fresh]
    mirror_guild.py snapshot --env FILE --fluxer-guild ID --out FILE

--fresh matches nothing already on Fluxer by its name, so that what was made there by hand is made again from Discord
(with --delete, the old goes). snapshot writes the Fluxer community's roles, channels (with their overwrites) and every
message it can read, as JSON, before an apply that deletes.

FILE is Fluxcord's env file (FLUXCORD_DISCORD_TOKEN, FLUXCORD_FLUXER_TOKEN) or chatbackup's (CHATBACKUP_DISCORD_TOKEN,
CHATBACKUP_FLUXER_TOKEN); '-' reads it from standard input. The tokens are never printed. --delete also deletes the Fluxer roles and channels that match nothing on Discord (never @everyone nor
the bot's own roles).

What it cannot carry is said, never dropped quietly: a permission bit Fluxer does not have, an overwrite for one
member (members differ between the platforms), a role a bot or an integration manages on Discord, a channel type
Fluxer lacks, a value past Fluxer's range.
"""

import argparse
import json
import sys
import time
import urllib.error
import urllib.request

DISCORD = 'https://discord.com/api/v10'
FLUXER = 'https://fluxer.com/api/v1'
UA = 'DiscordBot (https://github.com/scarletnx/wimsy-core, 1)'
# Fluxer's permission bits (fluxer_docs http-api/permissions.mdx); they match Discord's where both have them
FLUXER_BITS = {
    0: 'CREATE_INSTANT_INVITE',
    1: 'KICK_MEMBERS',
    2: 'BAN_MEMBERS',
    3: 'ADMINISTRATOR',
    4: 'MANAGE_CHANNELS',
    5: 'MANAGE_GUILD',
    6: 'ADD_REACTIONS',
    7: 'VIEW_AUDIT_LOG',
    8: 'PRIORITY_SPEAKER',
    9: 'STREAM',
    10: 'VIEW_CHANNEL',
    11: 'SEND_MESSAGES',
    12: 'SEND_TTS_MESSAGES',
    13: 'MANAGE_MESSAGES',
    14: 'EMBED_LINKS',
    15: 'ATTACH_FILES',
    16: 'READ_MESSAGE_HISTORY',
    17: 'MENTION_EVERYONE',
    18: 'USE_EXTERNAL_EMOJIS',
    20: 'CONNECT',
    21: 'SPEAK',
    22: 'MUTE_MEMBERS',
    23: 'DEAFEN_MEMBERS',
    24: 'MOVE_MEMBERS',
    25: 'USE_VAD',
    26: 'CHANGE_NICKNAME',
    27: 'MANAGE_NICKNAMES',
    28: 'MANAGE_ROLES',
    29: 'MANAGE_WEBHOOKS',
    30: 'MANAGE_EXPRESSIONS',
    32: 'REQUEST_TO_SPEAK',
    34: 'MANAGE_THREADS',
    35: 'CREATE_PUBLIC_THREADS',
    36: 'CREATE_PRIVATE_THREADS',
    37: 'USE_EXTERNAL_STICKERS',
    38: 'SEND_MESSAGES_IN_THREADS',
    40: 'MODERATE_MEMBERS',
    43: 'CREATE_EXPRESSIONS',
    51: 'PIN_MESSAGES',
    52: 'BYPASS_SLOWMODE',
    53: 'UPDATE_RTC_REGION',
    54: 'VIEW_CHANNEL_MEMBERS',
    55: 'MODERATE_STAGE',
}
FLUXER_MASK = sum(1 << b for b in FLUXER_BITS)
# Fluxer's own bits, which Discord has no counterpart for: kept as Fluxer has them (its everyone role has
# VIEW_CHANNEL_MEMBERS, which a bot cannot clear without declaring the feature)
FLUXER_ONLY = (1 << 53) | (1 << 54) | (1 << 55)
# Discord's names for the bits Fluxer lacks, to say which were left out
DISCORD_ONLY = {
    19: 'VIEW_GUILD_INSIGHTS',
    31: 'USE_APPLICATION_COMMANDS',
    33: 'MANAGE_EVENTS',
    39: 'USE_EMBEDDED_ACTIVITIES',
    41: 'VIEW_CREATOR_MONETIZATION_ANALYTICS',
    42: 'USE_SOUNDBOARD',
    44: 'CREATE_EVENTS',
    45: 'USE_EXTERNAL_SOUNDS',
    46: 'SEND_VOICE_MESSAGES',
    49: 'SEND_POLLS',
    50: 'USE_EXTERNAL_APPS',
}
# category, text, voice, announcement, stage, forum, media
FLUXER_TYPES = {4, 0, 2, 5, 13, 15, 16}
CHANNEL_FIELDS = (
    'name',
    'topic',
    'nsfw',
    'rate_limit_per_user',
    'bitrate',
    'user_limit',
    'default_auto_archive_duration',
    'default_thread_rate_limit_per_user',
)


class Api:
    def __init__(self, base, token, sleep=time.sleep):
        self.base, self.token, self.sleep = base, token, sleep

    def call(self, method, path, body=None):
        data = json.dumps(body).encode() if body is not None else None
        for _ in range(30):
            req = urllib.request.Request(
                self.base + path,
                data=data,
                method=method,
                headers={'Authorization': 'Bot ' + self.token, 'User-Agent': UA, 'Content-Type': 'application/json'},
            )
            try:
                with urllib.request.urlopen(req, timeout=30) as r:
                    if r.headers.get('X-RateLimit-Remaining') == '0':
                        self.sleep(float(r.headers.get('X-RateLimit-Reset-After') or 1))
                    raw = r.read()
                    return json.loads(raw) if raw else None
            except urllib.error.HTTPError as e:
                raw = e.read()
                try:
                    err = json.loads(raw) if raw else {}
                except ValueError:
                    err = {'message': raw[:200].decode(errors='replace')}
                if e.code == 429 or e.code == 423:
                    self.sleep(float(err.get('retry_after') or e.headers.get('Retry-After') or 1))
                    continue
                raise SystemExit(f'{method} {self.base}{path} answered {e.code}: {json.dumps(err)[:400]}') from None
        raise SystemExit(f'{method} {self.base}{path}: still limited after 30 waits')


def fluxer_mask(value, what, notes):
    """The bits of a Discord mask Fluxer has; the rest named in notes."""
    v = int(value)
    dropped = [DISCORD_ONLY.get(b, f'bit {b}') for b in range(64) if v >> b & 1 and b not in FLUXER_BITS]
    if dropped:
        notes.append(f'{what}: Fluxer has no {", ".join(dropped)}, left out')
    return str(v & FLUXER_MASK)


def read(dc, fx, dguild, fguild):
    me = fx.call('GET', '/users/@me')
    return {
        'd_roles': dc.call('GET', f'/guilds/{dguild}/roles'),
        'd_channels': dc.call('GET', f'/guilds/{dguild}/channels'),
        'f_roles': fx.call('GET', f'/guilds/{fguild}/roles'),
        'f_channels': fx.call('GET', f'/guilds/{fguild}/channels'),
        'f_bot_roles': set(fx.call('GET', f'/guilds/{fguild}/members/{me["id"]}').get('roles', [])),
    }


def channel_sequence(chans):
    """[(channel, its category, the sibling before it)] in the order Discord shows them: the channels outside a
    category, then the categories; in each, the voice and stage channels after the others, as Fluxer requires."""

    def key(c):
        return (c['type'] in (2, 13), c.get('position', 0), int(c['id']))

    cats = sorted((c for c in chans if c['type'] == 4), key=key)
    root = sorted((c for c in chans if c['type'] != 4 and not c.get('parent_id')), key=key)
    seq, prev = [], None
    for c in root + cats:
        seq.append((c['id'], None, prev))
        prev = c['id']
    for cat in cats:
        prev = None
        for c in sorted((c for c in chans if c.get('parent_id') == cat['id']), key=key):
            seq.append((c['id'], cat['id'], prev))
            prev = c['id']
    return seq


def plan(data, dguild, fguild, state, delete, fresh=False):
    """(actions, notes): each action a dict the apply step runs in order; notes what cannot be carried."""
    notes, actions = [], []
    rmap = dict(state.get('roles', {}))
    cmap = dict(state.get('channels', {}))
    f_roles = {r['id']: r for r in data['f_roles']}
    f_chans = {c['id']: c for c in data['f_channels']}
    bot_roles = data['f_bot_roles']
    rmap[dguild] = fguild

    # roles: the managed ones are a Discord bot's or integration's, which Fluxer has not
    d_roles = sorted((r for r in data['d_roles'] if r['id'] != dguild), key=lambda r: r['position'])
    mirrored = []
    for r in d_roles:
        if r.get('managed'):
            notes.append(
                f'role {r["name"]}: managed on Discord by {"a bot" if (r.get("tags") or {}).get("bot_id") else "an integration"}, not made'
            )
            continue
        mirrored.append(r)
        fid = rmap.get(r['id'])
        if fid not in f_roles and not fresh:
            fid = next(
                (
                    x['id']
                    for x in data['f_roles']
                    if x['name'] == r['name']
                    and x['id'] not in bot_roles
                    and x['id'] != fguild
                    and x['id'] not in rmap.values()
                ),
                None,
            )
        want = {
            'name': r['name'],
            'color': r['color'],
            'hoist': r['hoist'],
            'mentionable': r['mentionable'],
            'permissions': fluxer_mask(r['permissions'], f'role {r["name"]}', notes),
        }
        if fid is None:
            actions.append({'do': 'role_create', 'discord': r['id'], 'body': want, 'say': f'role create {r["name"]}'})
        else:
            rmap[r['id']] = fid
            have = f_roles[fid]
            want['permissions'] = str(int(want['permissions']) | int(have['permissions']) & FLUXER_ONLY)
            diff = {k: v for k, v in want.items() if str(have.get(k)) != str(v)}
            if diff:
                actions.append(
                    {
                        'do': 'role_update',
                        'discord': r['id'],
                        'fluxer': fid,
                        'body': diff,
                        'say': f'role update {r["name"]}: {", ".join(sorted(diff))}',
                    }
                )
    everyone = next(r for r in data['d_roles'] if r['id'] == dguild)
    want = fluxer_mask(everyone['permissions'], 'role @everyone', notes)
    want = str(int(want) | int(f_roles.get(fguild, {}).get('permissions', 0)) & FLUXER_ONLY)
    if str(f_roles.get(fguild, {}).get('permissions')) != want:
        actions.append(
            {
                'do': 'role_update',
                'discord': dguild,
                'fluxer': fguild,
                'body': {'permissions': want},
                'say': 'role update @everyone: permissions',
            }
        )
    actions.append(
        {
            'do': 'role_order',
            'order': [r['id'] for r in mirrored],
            'say': f'role order: {" < ".join(r["name"] for r in mirrored)} (under the bot\'s role)',
        }
    )

    # channels: categories first, so the others find their parent
    d_chans = sorted(data['d_channels'], key=lambda c: (c['type'] != 4, c.get('position', 0)))
    by_name = {}
    for c in data['f_channels']:
        by_name.setdefault((c['type'], c['name']), []).append(c['id'])
    for c in d_chans:
        if c['type'] not in FLUXER_TYPES:
            notes.append(f'channel {c["name"]}: type {c["type"]} has no Fluxer counterpart, not made')
            continue
        fid = cmap.get(c['id'])
        if fid not in f_chans and fresh:
            fid = None
        elif fid not in f_chans:
            free = [x for x in by_name.get((c['type'], c['name']), []) if x not in cmap.values()]
            fid = free[0] if free else None
        want = {k: c[k] for k in CHANNEL_FIELDS if c.get(k) is not None}
        if c['type'] == 2 and want.get('bitrate', 0) > 384000:
            notes.append(f'channel {c["name"]}: bitrate {want["bitrate"]} is past Fluxer\'s 384000, set to 384000')
            want['bitrate'] = 384000
        if c['type'] not in (2, 13):
            want.pop('bitrate', None)
            want.pop('user_limit', None)
        overwrites = []
        for o in c.get('permission_overwrites', []):
            if o['type'] == 1:
                notes.append(f'channel {c["name"]}: an overwrite for member {o["id"]}, not carried (members differ)')
                continue
            if o['id'] not in rmap and not any(r['id'] == o['id'] for r in mirrored):
                name = next((r['name'] for r in data['d_roles'] if r['id'] == o['id']), o['id'])
                notes.append(
                    f'channel {c["name"]}: the overwrite for role {name}, which is not made on Fluxer, left out'
                )
                continue
            overwrites.append(
                {
                    'discord_role': o['id'],
                    'type': 0,
                    'allow': fluxer_mask(o['allow'], f'channel {c["name"]} overwrite allow', notes),
                    'deny': fluxer_mask(o['deny'], f'channel {c["name"]} overwrite deny', notes),
                }
            )
        entry = {
            'discord': c['id'],
            'type': c['type'],
            'want': want,
            'parent': c.get('parent_id'),
            'position': c.get('position', 0),
            'overwrites': overwrites,
        }
        if fid is None:
            actions.append(dict(entry, do='channel_create', say=f'channel create {c["name"]} (type {c["type"]})'))
        else:
            cmap[c['id']] = fid
            have = f_chans[fid]
            diff = {k: v for k, v in want.items() if have.get(k) != v}
            hp = have.get('parent_id')
            parent_moved = (c.get('parent_id') and cmap.get(c['parent_id']) != hp) or (not c.get('parent_id') and hp)
            have_ow = sorted(
                (o['id'], str(o['allow']), str(o['deny']))
                for o in have.get('permission_overwrites', [])
                if o['type'] == 0
            )
            want_ow = sorted((rmap.get(o['discord_role'], '?'), o['allow'], o['deny']) for o in overwrites)
            if diff or parent_moved or have_ow != want_ow:
                parts = (
                    sorted(diff)
                    + (['category'] if parent_moved else [])
                    + (['overwrites'] if have_ow != want_ow else [])
                )
                actions.append(
                    dict(entry, do='channel_update', fluxer=fid, say=f'channel update {c["name"]}: {", ".join(parts)}')
                )
    actions.append(
        {
            'do': 'channel_order',
            'channels': channel_sequence([c for c in d_chans if c['type'] in FLUXER_TYPES]),
            'say': 'channel order and categories as Discord shows them',
        }
    )
    if delete:
        kept = set(cmap.values())
        for c in data['f_channels']:
            if c['id'] not in kept:
                actions.append(
                    {'do': 'channel_delete', 'fluxer': c['id'], 'say': f'channel delete {c["name"]} (only on Fluxer)'}
                )
        kept_roles = set(rmap.values()) | bot_roles | {fguild}
        for r in data['f_roles']:
            if r['id'] not in kept_roles:
                actions.append(
                    {'do': 'role_delete', 'fluxer': r['id'], 'say': f'role delete {r["name"]} (only on Fluxer)'}
                )
    return actions, notes, rmap, cmap


def apply(fx, fguild, actions, rmap, cmap, state_path, log):
    def save():
        with open(state_path, 'w') as f:
            json.dump({'roles': rmap, 'channels': cmap}, f, indent=1)

    def overwrites_of(a):
        return [
            {'id': rmap[o['discord_role']], 'type': 0, 'allow': o['allow'], 'deny': o['deny']}
            for o in a['overwrites']
            if o['discord_role'] in rmap
        ]

    for a in actions:
        log(a['say'])
        if a['do'] == 'role_create':
            r = fx.call('POST', f'/guilds/{fguild}/roles', a['body'])
            fx.call('PATCH', f'/guilds/{fguild}/roles/{r["id"]}', {k: a['body'][k] for k in ('hoist', 'mentionable')})
            rmap[a['discord']] = r['id']
        elif a['do'] == 'role_update':
            fx.call('PATCH', f'/guilds/{fguild}/roles/{a["fluxer"]}', a['body'])
        elif a['do'] == 'role_order':
            fx.call(
                'PATCH',
                f'/guilds/{fguild}/roles',
                [{'id': rmap[d], 'position': i + 1} for i, d in enumerate(a['order']) if d in rmap],
            )
        elif a['do'] in ('channel_create', 'channel_update'):
            body = dict(a['want'])
            body['permission_overwrites'] = overwrites_of(a)
            body['parent_id'] = cmap.get(a['parent']) if a['parent'] else None
            if a['do'] == 'channel_create':
                c = fx.call('POST', f'/guilds/{fguild}/channels', dict(body, type=a['type']))
                cmap[a['discord']] = c['id']
            else:
                fx.call('PATCH', f'/channels/{a["fluxer"]}', body)
        elif a['do'] == 'channel_order':
            fx.call(
                'PATCH',
                f'/guilds/{fguild}/channels',
                [
                    {
                        'id': cmap[d],
                        'parent_id': cmap.get(p) if p else None,
                        'preceding_sibling_id': cmap.get(prev) if prev else None,
                    }
                    for d, p, prev in a['channels']
                    if d in cmap
                ],
            )
        elif a['do'] == 'channel_delete':
            fx.call('DELETE', f'/channels/{a["fluxer"]}')
        elif a['do'] == 'role_delete':
            fx.call('DELETE', f'/guilds/{fguild}/roles/{a["fluxer"]}')
        save()
    save()


def snapshot(fx, fguild, out):
    """The community as it is: its roles, its channels with their overwrites, and each channel's messages."""
    snap = {
        'guild': fx.call('GET', f'/guilds/{fguild}'),
        'roles': fx.call('GET', f'/guilds/{fguild}/roles'),
        'channels': fx.call('GET', f'/guilds/{fguild}/channels'),
        'messages': {},
    }
    for c in snap['channels']:
        if c['type'] not in (0, 2, 5, 13):
            continue
        msgs, before = [], ''
        while True:
            page = fx.call('GET', f'/channels/{c["id"]}/messages?limit=100' + (f'&before={before}' if before else ''))
            msgs += page
            if len(page) < 100:
                break
            before = page[-1]['id']
        snap['messages'][c['id']] = msgs
    with open(out, 'w') as f:
        json.dump(snap, f, indent=1)
    print(
        f'snapshot {out}: {len(snap["roles"])} roles, {len(snap["channels"])} channels, '
        f'{sum(len(m) for m in snap["messages"].values())} messages'
    )


def tokens(path):
    if path == '-':
        text = sys.stdin.read()
    else:
        with open(path) as f:
            text = f.read()
    env = dict(line.split('=', 1) for line in text.splitlines() if '=' in line and not line.startswith('#'))
    for prefix in ('FLUXCORD', 'CHATBACKUP'):
        d, f = env.get(f'{prefix}_DISCORD_TOKEN', '').strip(), env.get(f'{prefix}_FLUXER_TOKEN', '').strip()
        if d and f:
            return d, f
    raise SystemExit(f'{path}: neither FLUXCORD_ nor CHATBACKUP_ DISCORD_TOKEN and FLUXER_TOKEN lines, both filled in')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('command', choices=('plan', 'apply', 'snapshot'))
    ap.add_argument('--env', required=True)
    ap.add_argument('--discord-guild')
    ap.add_argument('--fluxer-guild', required=True)
    ap.add_argument('--state')
    ap.add_argument('--out')
    ap.add_argument('--delete', action='store_true')
    ap.add_argument('--fresh', action='store_true')
    args = ap.parse_args()
    dtok, ftok = tokens(args.env)
    dc, fx = Api(DISCORD, dtok), Api(FLUXER, ftok)
    if args.command == 'snapshot':
        if not args.out:
            raise SystemExit('snapshot needs --out FILE')
        return snapshot(fx, args.fluxer_guild, args.out)
    if not args.discord_guild or not args.state:
        raise SystemExit(f'{args.command} needs --discord-guild and --state')
    try:
        with open(args.state) as f:
            state = json.load(f)
    except FileNotFoundError:
        state = {}
    data = read(dc, fx, args.discord_guild, args.fluxer_guild)
    actions, notes, rmap, cmap = plan(data, args.discord_guild, args.fluxer_guild, state, args.delete, args.fresh)
    for a in actions:
        print(('would: ' if args.command == 'plan' else '') + a['say'])
    for n in notes:
        print('not carried: ' + n)
    if args.command == 'apply':
        apply(fx, args.fluxer_guild, actions, rmap, cmap, args.state, lambda s: print('doing: ' + s, flush=True))
        print(f'applied {len(actions)} steps; state in {args.state}')


if __name__ == '__main__':
    main()
