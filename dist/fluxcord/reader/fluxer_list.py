# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright 2026 the ScarletNX contributors
"""Which Discord account wrote a message the bridge posted on Discord, by the public list (docs/FLUXER-LIST.md)."""

import re

HEADER = 'Fluxer account list v1'
TAG = r'[^\s()@#]+#\d{4}'
LINE = re.compile(rf'^({TAG}) (?:<@!?)?\d{{17,20}}>? (?:<@!?)?(\d{{17,20}})>?$', re.M)


def tag_of(name):
    """the account tag in a copy's name, or None"""
    if len(name) >= 80:  # Discord's limit: a name this long may be cut, and end in somebody else's text
        return None
    if name.endswith(')') and ' (@' in name:
        tag = name[name.rindex(' (@') + 3 : -1]
    else:
        tag = re.sub(r'^\[[^\]]*\] ', '', name)
    return tag if re.fullmatch(TAG, tag) else None


def who(message, listed, bridge):
    """message and listed (the list channel's messages) as Discord's API gives them; bridge: the bridge bot's id.
    (Discord id, None), or (None, why it is not verified)"""
    if not message.get('webhook_id') or message.get('application_id') != bridge:
        return None, "no webhook of the bridge's posted it"
    tag = tag_of(message['author']['username'])
    if tag is None:
        return None, 'its name carries no account tag'
    text = '\n'.join(
        m['content']
        for m in listed
        if m['author']['id'] == bridge and not m.get('webhook_id') and m['content'].startswith(f'{HEADER}:')
    )
    found = [discord for t, discord in LINE.findall(text) if t == tag]
    if len(found) != 1:
        return None, f'{tag} is on the list {len(found)} times'
    return found[0], None
