#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""The Python reader's tests, over cases.json (test-fluxer-list.mjs checks that its list is what the bridge writes).

python3 dist/fluxcord/reader/test_fluxer_list.py
"""

import json
import pathlib
import unittest

import fluxer_list

CASES = json.loads((pathlib.Path(__file__).parent / 'cases.json').read_text())


class Reader(unittest.TestCase):
    def test_names_on_both_sides(self):
        bridge = CASES['bridge']
        for side in ('discord', 'fluxer'):
            listed = [{'author': {'id': bridge}, 'content': c} for c in CASES['list'][side]]
            listed.append({'author': {'id': '1'}, 'content': CASES['forged']})
            listed.append({'author': {'id': bridge}, 'content': CASES['later']})
            for name, discord in CASES['names']:
                message = {'webhook_id': '5', 'application_id': bridge, 'author': {'username': name}}
                self.assertEqual(fluxer_list.who(message, listed, bridge)[0], discord, name)
            good = {'webhook_id': '5', 'application_id': bridge, 'author': {'username': CASES['names'][0][0]}}
            for bad in ({'application_id': '1'}, {'application_id': None}, {'webhook_id': None}):
                self.assertIsNone(fluxer_list.who(good | bad, listed, bridge)[0])


if __name__ == '__main__':
    unittest.main()
