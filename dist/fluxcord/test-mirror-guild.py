#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""mirror-guild.py's tests, offline: a Discord server and a Fluxer community as plain data, and a fake Fluxer API that
records each call apply makes.

    python3 dist/fluxcord/test-mirror-guild.py
"""

import importlib.util
import json
import pathlib
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('mirror', HERE / 'mirror-guild.py')
mg = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mg)

DG, FG = '100', '900'
VIEW = 1 << 10


def data(**over):
    d = {
        'd_roles': [
            {
                'id': DG,
                'name': '@everyone',
                'position': 0,
                'permissions': str(VIEW | (1 << 31)),
                'color': 0,
                'hoist': False,
                'mentionable': False,
            },
            {
                'id': '101',
                'name': 'mods',
                'position': 2,
                'permissions': str(1 << 13),
                'color': 255,
                'hoist': True,
                'mentionable': False,
            },
            {
                'id': '102',
                'name': 'helpers',
                'position': 1,
                'permissions': '0',
                'color': 1,
                'hoist': False,
                'mentionable': True,
            },
            {
                'id': '103',
                'name': 'SomeBot',
                'position': 3,
                'permissions': '8',
                'color': 0,
                'hoist': False,
                'mentionable': False,
                'managed': True,
                'tags': {'bot_id': '5'},
            },
        ],
        'd_channels': [
            {'id': '200', 'name': 'talk', 'type': 4, 'position': 0, 'permission_overwrites': []},
            {
                'id': '201',
                'name': 'voice',
                'type': 2,
                'position': 0,
                'parent_id': '200',
                'bitrate': 512000,
                'user_limit': 5,
                'permission_overwrites': [],
            },
            {
                'id': '202',
                'name': 'general',
                'type': 0,
                'position': 1,
                'parent_id': '200',
                'topic': 'hi',
                'rate_limit_per_user': 5,
                'nsfw': False,
                'permission_overwrites': [],
            },
            {
                'id': '203',
                'name': 'staff',
                'type': 0,
                'position': 2,
                'parent_id': '200',
                'permission_overwrites': [
                    {'id': DG, 'type': 0, 'allow': '0', 'deny': str(VIEW)},
                    {'id': '101', 'type': 0, 'allow': str(VIEW), 'deny': '0'},
                    {'id': '103', 'type': 0, 'allow': str(VIEW), 'deny': '0'},
                    {'id': '77', 'type': 1, 'allow': str(VIEW), 'deny': '0'},
                ],
            },
            {'id': '204', 'name': 'rules', 'type': 0, 'position': 0, 'permission_overwrites': []},
            {'id': '205', 'name': 'events', 'type': 14, 'position': 3, 'permission_overwrites': []},
        ],
        'f_roles': [
            {'id': FG, 'name': '@everyone', 'position': 0, 'permissions': str(VIEW | (1 << 54))},
            {
                'id': '901',
                'name': 'mods',
                'position': 1,
                'permissions': '0',
                'color': 0,
                'hoist': False,
                'mentionable': False,
            },
            {'id': '902', 'name': 'Bridge', 'position': 9, 'permissions': '8'},
            {'id': '903', 'name': 'leftover', 'position': 2, 'permissions': '0'},
        ],
        'f_channels': [
            {'id': '950', 'name': 'general', 'type': 0, 'topic': None, 'permission_overwrites': []},
            {'id': '951', 'name': 'old', 'type': 0, 'permission_overwrites': []},
        ],
        'f_bot_roles': {'902'},
    }
    d.update(over)
    return d


class FakeFluxer:
    def __init__(self):
        self.calls, self.n = [], 0

    def call(self, method, path, body=None):
        self.calls.append((method, path, json.loads(json.dumps(body))))
        if method == 'POST':
            self.n += 1
            return {'id': f'new{self.n}'}
        return None


def says(actions):
    return [a['say'] for a in actions]


class Plan(unittest.TestCase):
    def test_roles(self):
        actions, notes, rmap, _ = mg.plan(data(), DG, FG, {}, delete=False)
        s = says(actions)
        self.assertIn('role create helpers', s)
        self.assertTrue(any(x.startswith('role update mods: ') for x in s))
        self.assertNotIn('role create SomeBot', s)
        self.assertIn('role SomeBot: managed on Discord by a bot, not made', notes)
        self.assertIn('role @everyone: Fluxer has no USE_APPLICATION_COMMANDS, left out', notes)
        self.assertEqual(rmap['101'], '901')
        order = next(a for a in actions if a['do'] == 'role_order')
        self.assertEqual(order['order'], ['102', '101'])

    def test_everyone_keeps_fluxers_own_bits(self):
        actions, _, _, _ = mg.plan(data(), DG, FG, {}, delete=False)
        self.assertNotIn('role update @everyone: permissions', says(actions))
        d = data()
        d['d_roles'][0]['permissions'] = str(VIEW | (1 << 11))
        actions, _, _, _ = mg.plan(d, DG, FG, {}, delete=False)
        a = next(a for a in actions if a['say'] == 'role update @everyone: permissions')
        self.assertEqual(int(a['body']['permissions']), VIEW | (1 << 11) | (1 << 54))

    def test_channels_and_a_private_one_stays_closed(self):
        actions, notes, _, cmap = mg.plan(data(), DG, FG, {}, delete=False)
        s = says(actions)
        self.assertIn('channel create talk (type 4)', s)
        self.assertTrue(any(x.startswith('channel update general: ') for x in s))
        self.assertEqual(cmap['202'], '950')
        staff = next(a for a in actions if a.get('discord') == '203')
        self.assertEqual(
            [(o['discord_role'], o['deny']) for o in staff['overwrites'] if o['deny'] != '0'], [(DG, str(VIEW))]
        )
        self.assertEqual([o['discord_role'] for o in staff['overwrites']], [DG, '101'])
        self.assertIn('channel staff: the overwrite for role SomeBot, which is not made on Fluxer, left out', notes)
        self.assertIn('channel staff: an overwrite for member 77, not carried (members differ)', notes)
        self.assertIn('channel events: type 14 has no Fluxer counterpart, not made', notes)
        voice = next(a for a in actions if a.get('discord') == '201')
        self.assertEqual(voice['want']['bitrate'], 384000)
        self.assertIn("channel voice: bitrate 512000 is past Fluxer's 384000, set to 384000", notes)
        general = next(a for a in actions if a.get('discord') == '202')
        self.assertNotIn('bitrate', general['want'])

    def test_fresh_matches_nothing_by_name_and_delete_spares_the_bot(self):
        actions, _, _, _ = mg.plan(data(), DG, FG, {}, delete=True, fresh=True)
        s = says(actions)
        self.assertIn('role create mods', s)
        self.assertIn('channel create general (type 0)', s)
        self.assertIn('channel delete general (only on Fluxer)', s)
        self.assertIn('channel delete old (only on Fluxer)', s)
        self.assertIn('role delete mods (only on Fluxer)', s)
        self.assertIn('role delete leftover (only on Fluxer)', s)
        self.assertFalse(any('Bridge' in x or '@everyone (only' in x for x in s))
        actions, _, _, _ = mg.plan(data(), DG, FG, {}, delete=False, fresh=True)
        self.assertFalse(any('delete' in x for x in says(actions)))

    def test_state_follows_a_rename(self):
        d = data()
        d['d_channels'][2]['name'] = 'lobby'
        actions, _, _, cmap = mg.plan(d, DG, FG, {'channels': {'202': '950'}}, delete=True)
        self.assertEqual(cmap['202'], '950')
        self.assertTrue(any(x.startswith('channel update lobby: ') and 'name' in x for x in says(actions)))
        self.assertNotIn('channel delete general (only on Fluxer)', says(actions))

    def test_sequence_puts_voice_after_text(self):
        seq = mg.channel_sequence(data()['d_channels'][:5])
        self.assertEqual(
            seq,
            [
                ('204', None, None),
                ('200', None, '204'),
                ('202', '200', None),
                ('203', '200', '202'),
                ('201', '200', '203'),
            ],
        )


class Apply(unittest.TestCase):
    def test_the_calls_in_order(self):
        actions, _, rmap, cmap = mg.plan(data(), DG, FG, {}, delete=True, fresh=True)
        fx = FakeFluxer()
        state = pathlib.Path(tempfile.mkdtemp()) / 'state.json'
        mg.apply(fx, FG, actions, rmap, cmap, str(state), lambda s: None)
        calls = [(m, p) for m, p, _ in fx.calls]
        first_delete = min(i for i, c in enumerate(calls) if c[0] == 'DELETE')
        self.assertTrue(all(c[0] != 'POST' for c in calls[first_delete:]))
        create_staff = next(b for m, p, b in fx.calls if m == 'POST' and b and b.get('name') == 'staff')
        mods = rmap['101']
        self.assertEqual(
            sorted((o['id'], o['deny']) for o in create_staff['permission_overwrites']),
            sorted([(FG, str(VIEW)), (mods, '0')]),
        )
        self.assertEqual(create_staff['parent_id'], cmap['200'])
        order = next(b for m, p, b in fx.calls if m == 'PATCH' and p == f'/guilds/{FG}/channels')
        self.assertEqual(order[-1], {'id': cmap['201'], 'parent_id': cmap['200'], 'preceding_sibling_id': cmap['203']})
        roles = next(b for m, p, b in fx.calls if m == 'PATCH' and p == f'/guilds/{FG}/roles')
        self.assertEqual(roles, [{'id': rmap['102'], 'position': 1}, {'id': rmap['101'], 'position': 2}])
        self.assertIn(('DELETE', '/guilds/900/roles/903'), calls)
        self.assertNotIn(('DELETE', '/guilds/900/roles/902'), calls)
        saved = json.loads(state.read_text())
        self.assertEqual(saved['channels']['203'], cmap['203'])

    def test_tokens_from_either_env_file(self):
        d = pathlib.Path(tempfile.mkdtemp())
        (d / 'a').write_text('FLUXCORD_DISCORD_TOKEN=d1\nFLUXCORD_FLUXER_TOKEN=f1\n')
        (d / 'b').write_text('CHATBACKUP_DISCORD_TOKEN=d2\nCHATBACKUP_FLUXER_TOKEN=f2\n')
        (d / 'c').write_text('FLUXCORD_DISCORD_TOKEN=d3\n')
        self.assertEqual(mg.tokens(str(d / 'a')), ('d1', 'f1'))
        self.assertEqual(mg.tokens(str(d / 'b')), ('d2', 'f2'))
        with self.assertRaises(SystemExit) as cm:
            mg.tokens(str(d / 'c'))
        self.assertIn('neither FLUXCORD_ nor CHATBACKUP_', str(cm.exception))
        self.assertNotIn('d3', str(cm.exception))


if __name__ == '__main__':
    unittest.main()
