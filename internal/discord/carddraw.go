// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// What a card says of its pull request or issue, drawn from what GitHub says now: its state, its labels, who it is
// assigned to and its milestone, a pull request's commits, an issue's description, and the latest comment a person
// wrote. Its activity (a push, a person's comment, a change of state) moves it to the end of its channel.
const (
	cardMostCommits  = 6
	cardMostText     = 300
	cardCommentPages = 3 // the pages of comments looked back through for a person's, from the last
	embedTotal       = 6000
)

// drawnCard is a card as it would be posted now.
type drawnCard struct {
	embed    *discordgo.MessageEmbed
	activity string // the hash of its activity: its state, the newest comment a person wrote, a pull request's head
}

// cardDrawer draws an item's card.
type cardDrawer interface {
	drawCard(ctx context.Context, repo store.Repo, kind string, it github.Issue) (*drawnCard, error)
}

type githubDrawer struct {
	gh  *github.Client
	now func() time.Time
}

// personComment is a comment or a review a person wrote: not a bot, and with words.
type personComment struct {
	login, url, body string
	at               time.Time
}

func byPerson(u github.User, body string) bool {
	return u.Type != "Bot" && strings.TrimSpace(body) != ""
}

// newestByPerson is the newest comment a person wrote in a listing of total comments, 100 a page, looking back from
// its last page through cardCommentPages pages.
func newestByPerson(total int, page func(int) ([]github.Comment, error)) (*personComment, error) {
	last := (total + 99) / 100
	for p := last; p >= 1 && p > last-cardCommentPages; p-- {
		list, err := page(p)
		if err != nil {
			return nil, err
		}
		for i := len(list) - 1; i >= 0; i-- {
			c := list[i]
			if byPerson(c.User, c.Body) {
				return &personComment{login: c.User.Login, url: c.HTMLURL, body: c.Body, at: c.CreatedAt}, nil
			}
		}
	}
	return nil, nil
}

func newer(a, b *personComment) *personComment {
	if a == nil || (b != nil && b.at.After(a.at)) {
		return b
	}
	return a
}

// latestComment is the newest comment a person wrote on an issue or a pull request (its reviews and review comments
// too, for pr).
func (g githubDrawer) latestComment(ctx context.Context, repo store.Repo, number, comments int, pr *github.Pull) (*personComment, error) {
	best, err := newestByPerson(comments, func(p int) ([]github.Comment, error) {
		return g.gh.IssueComments(ctx, repo.Owner, repo.Name, number, p)
	})
	if err != nil || pr == nil {
		return best, err
	}
	reviews, err := g.gh.PullReviews(ctx, repo.Owner, repo.Name, number)
	if err != nil {
		return nil, err
	}
	for _, r := range reviews {
		if !r.SubmittedAt.IsZero() && byPerson(r.User, r.Body) {
			best = newer(best, &personComment{login: r.User.Login, url: r.HTMLURL, body: r.Body, at: r.SubmittedAt})
		}
	}
	rc, err := newestByPerson(pr.ReviewComments, func(p int) ([]github.Comment, error) {
		return g.gh.ReviewComments(ctx, repo.Owner, repo.Name, number, p)
	})
	if err != nil {
		return nil, err
	}
	return newer(best, rc), nil
}

func commentLines(c *personComment) string {
	if c == nil {
		return ""
	}
	return fmt.Sprintf("\n\n**Latest comment**, by **%s** ([on GitHub](%s))\n%s", c.login, c.url, excerpt(c.body, cardMostText))
}

func plural(n int, word string) string {
	if n == 1 {
		return fmt.Sprintf("%d %s", n, word)
	}
	return fmt.Sprintf("%d %ss", n, word)
}

// meta is what a card says of its item besides its state: its type, its labels, who it is assigned to, its milestone.
func meta(kind string, labels []github.Label, assignees []github.User, milestone *github.Milestone) string {
	var parts []string
	if kind != "" {
		parts = append(parts, "**"+kind+"**")
	}
	if chips := labelChips(labels); chips != "" {
		parts = append(parts, chips)
	}
	if len(assignees) > 0 {
		names := make([]string, len(assignees))
		for i, a := range assignees {
			names[i] = fmt.Sprintf("[%s](%s)", a.Login, a.HTMLURL)
		}
		parts = append(parts, "assigned to "+strings.Join(names, ", "))
	}
	if milestone != nil {
		parts = append(parts, fmt.Sprintf("milestone [%s](%s)", milestone.Title, milestone.HTMLURL))
	}
	return strings.Join(parts, " | ")
}

// cardEmbed puts a card together, its description cut by whole lines, the last first, to what Discord takes.
func cardEmbed(title, url, description string, color int, footer string, author github.User, now time.Time) *discordgo.MessageEmbed {
	title = cutLetters(title, 256)
	room := embedTotal - utf8.RuneCountInString(title) - utf8.RuneCountInString(footer) - utf8.RuneCountInString(author.Login)
	if room > embedDescription {
		room = embedDescription
	}
	if room < 0 {
		room = 0
	}
	e := &discordgo.MessageEmbed{
		Title:       title,
		URL:         url,
		Description: cutLines(description, room),
		Color:       color,
		Timestamp:   now.UTC().Format(time.RFC3339),
	}
	if footer != "" {
		e.Footer = &discordgo.MessageEmbedFooter{Text: footer}
	}
	if author.Login != "" {
		e.Author = &discordgo.MessageEmbedAuthor{Name: author.Login, URL: author.HTMLURL, IconURL: author.AvatarURL}
	}
	return e
}

func activityHash(parts ...string) string {
	h := sha256.Sum256([]byte(strings.Join(parts, "\x00")))
	return hex.EncodeToString(h[:])[:16]
}

func (g githubDrawer) drawCard(ctx context.Context, repo store.Repo, kind string, it github.Issue) (*drawnCard, error) {
	if kind == store.BindPRs {
		return g.drawPR(ctx, repo, it.Number)
	}
	return g.drawIssue(ctx, repo, it)
}

func (g githubDrawer) drawPR(ctx context.Context, repo store.Repo, number int) (*drawnCard, error) {
	pr, err := g.gh.GetPull(ctx, repo.Owner, repo.Name, number)
	if err != nil {
		return nil, err
	}
	// The newest commits: the last page, and the one before when the last holds fewer than a card lists.
	var commits []github.Commit
	for p := (pr.Commits + 99) / 100; p >= 1 && len(commits) < cardMostCommits; p-- {
		page, err := g.gh.PullCommits(ctx, repo.Owner, repo.Name, number, p)
		if err != nil {
			return nil, err
		}
		commits = append(page, commits...)
	}
	comment, err := g.latestComment(ctx, repo, number, pr.Comments, pr)
	if err != nil {
		return nil, err
	}
	web := "https://github.com/" + repo.Owner + "/" + repo.Name
	var b strings.Builder
	var state string
	switch {
	case pr.Merged:
		state = "merged"
		fmt.Fprintf(&b, "**Merged** into %s at [`%.7s`](%s/commit/%s): the next nightly has it.", pr.Base.Ref, pr.MergeCommitSHA, web, pr.MergeCommitSHA)
	case pr.State == "closed":
		state = "closed"
		b.WriteString("**Closed** without a merge.")
	default:
		state = "open"
		if pr.Draft {
			state = "draft"
		}
		cmp, err := g.gh.Compare(ctx, repo.Owner, repo.Name, pr.Base.SHA, pr.Head.SHA)
		if err != nil {
			return nil, err
		}
		base := cmp.MergeBaseCommit.SHA
		word := "Open"
		if pr.Draft {
			word = "Draft"
		}
		fmt.Fprintf(&b, "**%s** at [`%.7s`](%s/pull/%d/commits/%s), on %s at [`%.7s`](%s/commit/%s).",
			word, pr.Head.SHA, web, number, pr.Head.SHA, pr.Base.Ref, base, web, base)
	}
	if m := meta("", pr.Labels, pr.Assignees, pr.Milestone); m != "" {
		b.WriteString("\n" + m)
	}
	if pr.Commits > 0 {
		fmt.Fprintf(&b, "\n\n**%s**, the newest first", plural(pr.Commits, "commit"))
		shown := 0
		for i := len(commits) - 1; i >= 0 && shown < cardMostCommits; i-- {
			subject, _, _ := strings.Cut(commits[i].Commit.Message, "\n")
			fmt.Fprintf(&b, "\n- %s", escapeMarkdown(subject))
			shown++
		}
		if pr.Commits > shown {
			fmt.Fprintf(&b, "\n- and [%d more](%s/commits)", pr.Commits-shown, pr.HTMLURL)
		}
	}
	b.WriteString(commentLines(comment))
	commentKey := ""
	if comment != nil {
		commentKey = comment.url
	}
	e := cardEmbed(fmt.Sprintf("PR #%d: %s", number, pr.Title), pr.HTMLURL, b.String(), stateColor(state),
		"Edited at each push and comment", pr.User, g.now())
	return &drawnCard{embed: e, activity: activityHash(state, commentKey, pr.Head.SHA)}, nil
}

func (g githubDrawer) drawIssue(ctx context.Context, repo store.Repo, it github.Issue) (*drawnCard, error) {
	var b strings.Builder
	state := itemState(it)
	switch state {
	case "open":
		b.WriteString("**Open**")
	case "done":
		b.WriteString("**Closed** as done")
	default:
		reason := strings.ReplaceAll(it.StateReason, "_", " ")
		if reason == "" {
			reason = "closed"
		}
		b.WriteString("**Closed** as " + reason)
	}
	kind := ""
	if it.IssueType != nil {
		kind = it.IssueType.Name
	}
	if m := meta(kind, it.Labels, it.Assignees, it.Milestone); m != "" {
		b.WriteString("\n" + m)
	}
	if q := excerpt(it.Body, cardMostText); q != "" {
		b.WriteString("\n\n" + q)
	} else {
		b.WriteString("\n\n*No description.*")
	}
	comment, err := g.latestComment(ctx, repo, it.Number, it.Comments, nil)
	if err != nil {
		return nil, err
	}
	b.WriteString(commentLines(comment))
	commentKey := ""
	if comment != nil {
		commentKey = comment.url
	}
	e := cardEmbed(fmt.Sprintf("#%d: %s", it.Number, it.Title), it.HTMLURL, b.String(), stateColor(state),
		plural(it.Comments, "comment")+", edited at each change and comment", it.User, g.now())
	return &drawnCard{embed: e, activity: activityHash(state, commentKey)}, nil
}
