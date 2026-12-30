// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"fmt"
	"log"
	"regexp"
	"sort"
	"strings"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// The nightly channel's two cards, for anyone who wants a build, in this order:
//  1. the newest nightly published with its downloads, the one to take when unsure: its day, its commit, its changes
//     since the nightly before, its downloads;
//  2. main's newest build (its release edge, or main-<commit>): its commit, its changes since the nightly, its
//     downloads; while main has none, its newest push's run, being built or failed.
//
// A newer nightly is posted at the end and main's card posted again under it, and the old two are deleted once the
// new ones are up, so the channel shows a nightly came out and the order holds. Anything else edits a card where it
// is. A card deleted by hand is posted again (main's under the nightly's).

const (
	colorScarlet  = 0xB0102A
	colorMainBlue = 0x1F6FEB
	colorAmber    = 0xD29922

	nightlyTitle     = "Nightly (recommended)"
	mainTitle        = "Latest development build (main): newer, may be less stable"
	nightlyMostLines = 10
	nightlyCard      = 1 // the nightly card's number among the nightly channel's tracked cards
	mainCard         = 2 // main's
)

var (
	tagCommit = regexp.MustCompile(`-([0-9a-f]{7,40})$`)
	tagDay    = regexp.MustCompile(`^nightly-(\d{4}-\d{2}-\d{2})-`)
)

// nightlyBuilds sorts a repo's releases: the dated nightlies (nightly-<day>-<commit>) with downloads, the newest first;
// the rolling one (nightly); main's newest build (edge, or main-<commit>), each with downloads.
func (b *Bot) nightlyBuilds(rels []github.Release) (dated []*github.Release, rolling, mainBuild *github.Release) {
	for i := range rels {
		r := &rels[i]
		if r.Draft || len(b.downloadLines(r)) == 0 {
			continue
		}
		switch {
		case strings.HasPrefix(r.TagName, "nightly-"):
			dated = append(dated, r)
		case r.TagName == "nightly":
			rolling = r
		case r.TagName == "edge" || strings.HasPrefix(r.TagName, "main-"):
			if mainBuild == nil || r.PublishedAt.After(mainBuild.PublishedAt) {
				mainBuild = r
			}
		}
	}
	sort.SliceStable(dated, func(i, j int) bool { return dated[i].PublishedAt.After(dated[j].PublishedAt) })
	return dated, rolling, mainBuild
}

// commitOfRelease is the commit a release was made from: the one its tag names (nightly-<day>-<commit>,
// main-<commit>), else the one its tag points at in nrepo.
func (b *Bot) commitOfRelease(ctx context.Context, nrepo store.Repo, r *github.Release) (string, error) {
	if m := tagCommit.FindStringSubmatch(r.TagName); m != nil {
		return m[1], nil
	}
	c, err := b.gh.CommitOf(ctx, nrepo.Owner, nrepo.Name, r.TagName)
	if err != nil {
		return "", err
	}
	return c.SHA, nil
}

// changesLines are code's commits from base to head, the newest first, nightlyMostLines of them and the rest counted.
func (b *Bot) changesLines(ctx context.Context, code store.Repo, base, head, since string) (string, error) {
	web := "https://github.com/" + code.Owner + "/" + code.Name
	cmp, err := b.gh.Compare(ctx, code.Owner, code.Name, base, head)
	if err != nil {
		return "", err
	}
	if cmp.TotalCommits == 0 {
		return "Nothing new since " + since + ".", nil
	}
	var sb strings.Builder
	fmt.Fprintf(&sb, "**%s** since %s ([compare](%s/compare/%s...%s))", plural(cmp.TotalCommits, "change"), since, web, base, head)
	shown := 0
	for i := len(cmp.Commits) - 1; i >= 0 && shown < nightlyMostLines; i-- {
		subject, _, _ := strings.Cut(cmp.Commits[i].Commit.Message, "\n")
		fmt.Fprintf(&sb, "\n- %s", escapeMarkdown(subject))
		shown++
	}
	if cmp.TotalCommits > shown {
		fmt.Fprintf(&sb, "\n- and %d more", cmp.TotalCommits-shown)
	}
	return sb.String(), nil
}

// nightlyEmbeds draws the two cards of repo's nightly channel; shown is the nightly the first shows (its tag and
// publishing time), "" for none.
func (b *Bot) nightlyEmbeds(ctx context.Context, repo store.Repo) (nightly, main *discordgo.MessageEmbed, shown string, err error) {
	nrepo := b.nightlyRepo(ctx, repo)
	rels, err := b.gh.ListReleases(ctx, nrepo.Owner, nrepo.Name, 30)
	if err != nil {
		return nil, nil, "", err
	}
	web := "https://github.com/" + repo.Owner + "/" + repo.Name
	dated, rolling, mainBuild := b.nightlyBuilds(rels)
	var n *github.Release
	switch {
	case len(dated) > 0:
		n = dated[0]
	case rolling != nil:
		n = rolling
	}
	nightlySHA := ""
	if n == nil {
		nightly = &discordgo.MessageEmbed{Title: nightlyTitle, Description: "No nightly is published yet.", Color: colorScarlet}
	} else {
		shown = n.TagName + "@" + n.PublishedAt.UTC().Format("2006-01-02T15:04:05Z")
		if nightlySHA, err = b.commitOfRelease(ctx, nrepo, n); err != nil {
			return nil, nil, "", err
		}
		day := n.PublishedAt.UTC().Format("2006-01-02")
		if m := tagDay.FindStringSubmatch(n.TagName); m != nil {
			day = m[1]
		}
		var sb strings.Builder
		fmt.Fprintf(&sb, "**%s**, made on %s from [`%.7s`](%s/commit/%s).", escapeMarkdown(n.Name), day, nightlySHA, web, nightlySHA)
		if len(dated) > 1 && n == dated[0] {
			prev, err := b.commitOfRelease(ctx, nrepo, dated[1])
			if err != nil {
				return nil, nil, "", err
			}
			changes, err := b.changesLines(ctx, repo, prev, nightlySHA, "the nightly before")
			if err != nil {
				return nil, nil, "", err
			}
			sb.WriteString("\n\n" + changes)
		}
		sb.WriteString("\n\n**Downloads**\n" + strings.Join(b.downloadLines(n), "\n"))
		nightly = &discordgo.MessageEmbed{Title: nightlyTitle, URL: n.HTMLURL, Description: cutLines(sb.String(), embedDescription), Color: colorScarlet}
	}

	if mainBuild != nil {
		sha, err := b.commitOfRelease(ctx, nrepo, mainBuild)
		if err != nil {
			return nil, nil, "", err
		}
		var sb strings.Builder
		fmt.Fprintf(&sb, "**%s**, made from [`%.7s`](%s/commit/%s).", escapeMarkdown(mainBuild.Name), sha, web, sha)
		if nightlySHA != "" {
			changes, err := b.changesLines(ctx, repo, nightlySHA, sha, "the nightly")
			if err != nil {
				return nil, nil, "", err
			}
			sb.WriteString("\n\n" + changes)
		}
		sb.WriteString("\n\n**Downloads**\n" + strings.Join(b.downloadLines(mainBuild, sha), "\n"))
		main = &discordgo.MessageEmbed{Title: mainTitle, URL: mainBuild.HTMLURL, Description: cutLines(sb.String(), embedDescription), Color: colorMainBlue}
		return nightly, main, shown, nil
	}
	run, err := b.gh.NewestRun(ctx, repo.Owner, repo.Name, "push", repo.DefaultBranch)
	if err != nil {
		return nil, nil, "", err
	}
	main = &discordgo.MessageEmbed{Title: mainTitle, Color: colorMainBlue}
	switch {
	case run == nil:
		main.Description = "No development build is published yet: the nightly above is the one to take."
	case run.Status != "completed":
		main.URL = run.HTMLURL
		main.Description = fmt.Sprintf("Being built: [run %d](%s), of [`%.7s`](%s/commit/%s). It has no downloads yet: the nightly above is the one to take.",
			run.ID, run.HTMLURL, run.HeadSHA, web, run.HeadSHA)
	case run.Conclusion == "success":
		main.URL = run.HTMLURL
		main.Description = fmt.Sprintf("Built by [run %d](%s), of [`%.7s`](%s/commit/%s), and not published: the nightly above is the one to take.",
			run.ID, run.HTMLURL, run.HeadSHA, web, run.HeadSHA)
	default:
		main.URL = run.HTMLURL
		main.Color = colorAmber
		main.Description = fmt.Sprintf("Its newest build failed: [run %d](%s), of [`%.7s`](%s/commit/%s), so it has no downloads: the nightly above is the one to take.",
			run.ID, run.HTMLURL, run.HeadSHA, web, run.HeadSHA)
	}
	return nightly, main, shown, nil
}

// syncNightly brings channelID's two cards of repo to what GitHub says now.
func (b *Bot) syncNightly(ctx context.Context, d cardDiscord, channelID string, repo store.Repo) {
	nightly, main, shown, err := b.nightlyEmbeds(ctx, repo)
	if err != nil {
		log.Printf("cards: %s's nightly channel %s: GitHub did not answer all the cards need, drawn next round: %v", repo.Key, channelID, err)
		return
	}
	nc, err1 := b.store.GetCard(ctx, channelID, repo.Key, store.BindNightly, nightlyCard)
	mc, err2 := b.store.GetCard(ctx, channelID, repo.Key, store.BindNightly, mainCard)
	if err1 != nil || err2 != nil {
		log.Printf("cards: %s's nightly channel %s: reading its cards failed: %v %v", repo.Key, channelID, err1, err2)
		return
	}
	keep := func(number int, id, seen string, e *discordgo.MessageEmbed) {
		st := cardState{seen: seen, drawn: embedHash(e)}
		if err := b.store.UpsertCard(ctx, store.TrackedCard{ChannelID: channelID, RepoKey: repo.Key, Kind: store.BindNightly, Number: number, MessageID: id, StateHash: st.String()}); err != nil {
			log.Printf("cards: keeping nightly channel %s's card %s failed: %v", channelID, id, err)
		}
	}
	remove := func(c *store.TrackedCard) {
		if c == nil {
			return
		}
		if err := d.Remove(channelID, c.MessageID); err != nil && !isUnknownMessage(err) {
			log.Printf("cards: deleting nightly channel %s's old card %s failed: %v", channelID, c.MessageID, err)
		}
	}
	// postBoth posts both at the end, the nightly's first, then deletes the old ones.
	postBoth := func() {
		nid, err := d.Post(channelID, nightly)
		if err != nil {
			log.Printf("cards: posting nightly channel %s's nightly card failed, tried again next round: %v", channelID, err)
			return
		}
		keep(nightlyCard, nid, shown, nightly)
		remove(nc)
		remove(mc)
		if mc != nil {
			_ = b.store.DeleteCard(ctx, channelID, repo.Key, store.BindNightly, mainCard)
		}
		mid, err := d.Post(channelID, main)
		if err != nil {
			log.Printf("cards: posting nightly channel %s's main card failed, posted next round: %v", channelID, err)
			return
		}
		keep(mainCard, mid, "", main)
	}
	if nc == nil || parseCardState(nc.StateHash).seen != shown {
		postBoth()
		return
	}
	if mc == nil {
		if id, err := d.Post(channelID, main); err == nil {
			keep(mainCard, id, "", main)
		} else {
			log.Printf("cards: posting nightly channel %s's main card failed, tried again next round: %v", channelID, err)
		}
		mc = &store.TrackedCard{StateHash: cardState{drawn: embedHash(main)}.String()}
	}
	if parseCardState(nc.StateHash).drawn != embedHash(nightly) {
		if err := d.Edit(channelID, nc.MessageID, nightly); err != nil {
			if isUnknownMessage(err) {
				postBoth()
				return
			}
			log.Printf("cards: editing nightly channel %s's nightly card failed, tried again next round: %v", channelID, err)
		} else {
			keep(nightlyCard, nc.MessageID, shown, nightly)
		}
	}
	if parseCardState(mc.StateHash).drawn != embedHash(main) {
		err := d.Edit(channelID, mc.MessageID, main)
		switch {
		case err == nil:
			keep(mainCard, mc.MessageID, "", main)
		case isUnknownMessage(err):
			if id, err := d.Post(channelID, main); err == nil {
				keep(mainCard, id, "", main)
			}
		default:
			log.Printf("cards: editing nightly channel %s's main card failed, tried again next round: %v", channelID, err)
		}
	}
}
