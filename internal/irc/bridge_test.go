// SPDX-License-Identifier: GPL-3.0-or-later
package irc

import "testing"

func TestParsePrivmsg(t *testing.T) {
	ch, nick, text, ok := ParsePrivmsg(":dravee!~dravee@host PRIVMSG #scarletnx :hello world: test")
	if !ok || ch != "#scarletnx" || nick != "dravee" || text != "hello world: test" {
		t.Fatalf("got ok=%v ch=%q nick=%q text=%q", ok, ch, nick, text)
	}
	if _, _, _, ok := ParsePrivmsg(":nick!u@h PRIVMSG wimsy :private dm"); ok {
		t.Fatal("expected DM (non-# channel) to be ignored")
	}
}
