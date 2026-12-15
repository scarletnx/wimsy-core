// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"strings"
	"testing"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

func TestDrawPRAndIssueCards(t *testing.T) {
	ctx := context.Background()
	b, st, fake := testBot(t, "scarletnx/xspe")
	repo, _ := st.ResolveRepo(ctx, "scarletnx/xspe")
	dr := githubDrawer{gh: b.gh, now: func() time.Time { return t0 }}

	fake.set("/repos/scarletnx/xspe/pulls/12", `{"number":12,"title":"Faster SPU","state":"open","draft":false,
		"html_url":"https://github.com/scarletnx/xspe/pull/12","user":{"login":"liz","html_url":"https://github.com/liz","avatar_url":"https://a/liz"},
		"head":{"sha":"aaaaaaaaaaaaaaaaaaaa","ref":"spu"},"base":{"sha":"bbbbbbbbbbbbbbbbbbbb","ref":"main"},
		"commits":8,"comments":2,"review_comments":0,"labels":[{"name":"spu","color":"1d76db"}]}`)
	fake.set("/repos/scarletnx/xspe/pulls/12/commits", `[`+strings.Repeat(`{"sha":"c","commit":{"message":"older\n\nbody"}},`, 7)+`{"sha":"d","commit":{"message":"newest *one*"}}]`)
	fake.set("/repos/scarletnx/xspe/issues/12/comments", `[{"body":"looks good <!-- hidden -->","user":{"login":"gidoly","type":"User"},"html_url":"https://c/1","created_at":"2026-12-14T10:00:00Z"},
		{"body":"bot noise","user":{"login":"ci","type":"Bot"},"html_url":"https://c/2","created_at":"2026-12-14T11:00:00Z"}]`)
	fake.set("/repos/scarletnx/xspe/pulls/12/reviews", `[]`)
	fake.set("/repos/scarletnx/xspe/compare/bbbbbbbbbbbbbbbbbbbb...aaaaaaaaaaaaaaaaaaaa", `{"merge_base_commit":{"sha":"cccccccccccccccc"}}`)

	card, err := dr.drawCard(ctx, *repo, store.BindPRs, github.Issue{Number: 12})
	if err != nil {
		t.Fatal(err)
	}
	e := card.embed
	for _, want := range []string{
		"**Open** at [`aaaaaaa`](https://github.com/scarletnx/xspe/pull/12/commits/aaaaaaaaaaaaaaaaaaaa), on main at [`ccccccc`](https://github.com/scarletnx/xspe/commit/cccccccccccccccc).",
		"\n🟦 `spu`",
		"**8 commits**, the newest first\n- newest \\*one\\*\n- older",
		"\n- and [2 more](https://github.com/scarletnx/xspe/pull/12/commits)",
		"**Latest comment**, by **gidoly** ([on GitHub](https://c/1))\n> looks good",
	} {
		if !strings.Contains(e.Description, want) {
			t.Errorf("PR card lacks %q:\n%s", want, e.Description)
		}
	}
	if e.Title != "PR #12: Faster SPU" || e.Color != colorOpen || e.Author == nil || e.Author.Name != "liz" {
		t.Errorf("PR card: title %q colour %#x author %+v", e.Title, e.Color, e.Author)
	}
	if strings.Contains(e.Description, "bot noise") || strings.Contains(e.Description, "hidden") {
		t.Errorf("PR card quotes a bot or a hidden comment:\n%s", e.Description)
	}

	issue := github.Issue{Number: 30, Title: "Crash on boot", State: "closed", StateReason: "completed", Comments: 0,
		HTMLURL: "https://github.com/scarletnx/xspe/issues/30", Body: "It crashes.\n\n\n\n![shot](https://x/y.png)",
		IssueType: &github.IssueType{Name: "Bug"}}
	card, err = dr.drawCard(ctx, *repo, store.BindIssues, issue)
	if err != nil {
		t.Fatal(err)
	}
	want := "**Closed** as done\n**Bug**\n\n> It crashes.\n>\n> [image]"
	if card.embed.Description != want || card.embed.Color != colorDone || card.embed.Footer.Text != "0 comments, edited at each change and comment" {
		t.Errorf("issue card: %q colour %#x footer %+v\nwant %q", card.embed.Description, card.embed.Color, card.embed.Footer, want)
	}
}

func TestSyncNightlyCards(t *testing.T) {
	ctx := context.Background()
	b, st, fake := testBot(t, "scarletnx/xspe")
	repo, _ := st.ResolveRepo(ctx, "scarletnx/xspe")
	fake.set("/repos/scarletnx/xspe/releases", xspeReleases)
	fake.set("/repos/scarletnx/xspe/commits/edge", `{"sha":"013b1eca9dbf0000"}`)
	fake.set("/repos/scarletnx/xspe/compare/aaaaaaa...dd7a751", `{"total_commits":2,"commits":[{"commit":{"message":"first"}},{"commit":{"message":"second"}}]}`)
	fake.set("/repos/scarletnx/xspe/compare/dd7a751...013b1eca9dbf0000", `{"total_commits":0}`)
	d := newFakeCardDiscord()
	d.add(&discordgo.Message{ID: "a00", Author: &discordgo.User{ID: "self"}}) // a card of before

	b.syncNightly(ctx, d, "chan", *repo)
	if d.ids() != "a00 m001 m002" {
		t.Fatalf("first round: channel %s", d.ids())
	}
	n, m := d.posted["m001"], d.posted["m002"]
	if n.Title != nightlyTitle || !strings.Contains(n.Description, "made on 2026-12-13 from [`dd7a751`]") ||
		!strings.Contains(n.Description, "**2 changes** since the nightly before") || !strings.Contains(n.Description, "- second\n- first") {
		t.Errorf("nightly card:\n%s", n.Description)
	}
	if m.Title != mainTitle || m.URL != "https://g/edge" || !strings.Contains(m.Description, "Nothing new since the nightly.") {
		t.Errorf("main card: %+v", m)
	}
	keep, _ := st.ChannelCardMessages(ctx, "chan")
	purgeChannel(d, "chan", keep)
	if d.ids() != "m001 m002" {
		t.Fatalf("after the cleanup: %s", d.ids())
	}

	// Nothing changed: nothing posted or edited.
	b.syncNightly(ctx, d, "chan", *repo)
	if d.ids() != "m001 m002" || d.edits != 0 {
		t.Fatalf("unchanged round: channel %s, %d edits", d.ids(), d.edits)
	}

	// A newer nightly: both posted at the end, the nightly first, the old two deleted.
	fake.set("/repos/scarletnx/xspe/releases", strings.Replace(xspeReleases, `{"tag_name":"edge"`,
		`{"tag_name":"nightly-2026-12-14-eeeeeee","name":"n14","html_url":"https://g/n14","prerelease":true,"published_at":"2026-12-14T18:00:00Z",
		  "assets":[{"name":"xspe-eeee-linux-x86_64.tar.gz","browser_download_url":"https://g/e14"}]},
		 {"tag_name":"edge"`, 1))
	fake.set("/repos/scarletnx/xspe/compare/dd7a751...eeeeeee", `{"total_commits":1,"commits":[{"commit":{"message":"third"}}]}`)
	fake.set("/repos/scarletnx/xspe/compare/eeeeeee...013b1eca9dbf0000", `{"total_commits":0}`)
	b.syncNightly(ctx, d, "chan", *repo)
	if d.ids() != "m003 m004" || d.posted["m003"].URL != "https://g/n14" || d.posted["m004"].Title != mainTitle {
		t.Fatalf("newer nightly: channel %s", d.ids())
	}
}
