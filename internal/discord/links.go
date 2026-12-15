// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"log"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// The replies to messages that name issues and pull requests: each linked with its title, its state and its labels,
// in GitHub's colours. GitHub's answers are remembered a while (an open item's linkCacheOpen, a settled one's
// linkCacheSettled), and the replies of the last linkKeep (linkTrack of them at most) are edited when what they link
// changes, looked at every linkRefresh.
const (
	linkCacheOpen    = 10 * time.Minute
	linkCacheSettled = 24 * time.Hour
	linkKeep         = 7 * 24 * time.Hour
	linkTrack        = 200
	linkRefresh      = 10 * time.Minute
	linkMost         = 5
	embedDescription = 4096
)

// linked is an item a reply links: its repository, the name the reply gives it ("" for the default repository,
// whose items are #N), and the item as GitHub has it.
type linked struct {
	repo  store.Repo
	shown string
	item  github.Issue
}

func (l linked) key() string { return l.repo.Key + "#" + strconv.Itoa(l.item.Number) }

type cachedItem struct {
	item github.Issue
	when time.Time
}

// itemCache keeps GitHub's answers about issues and pull requests, by owner/name#N.
type itemCache struct {
	mu    sync.Mutex
	items map[string]cachedItem
}

// item is repo's issue or pull request number, from the cache while it is fresh, else asked of GitHub.
func (b *Bot) item(ctx context.Context, repo store.Repo, number int, now time.Time) (*github.Issue, error) {
	key := repo.Key + "#" + strconv.Itoa(number)
	b.items.mu.Lock()
	if c, ok := b.items.items[key]; ok {
		ttl := linkCacheOpen
		if settled(itemState(c.item)) {
			ttl = linkCacheSettled
		}
		if now.Sub(c.when) < ttl {
			b.items.mu.Unlock()
			it := c.item
			return &it, nil
		}
	}
	b.items.mu.Unlock()
	it, err := b.gh.GetIssue(ctx, repo.Owner, repo.Name, number)
	if err != nil {
		return nil, err
	}
	b.items.mu.Lock()
	if b.items.items == nil {
		b.items.items = map[string]cachedItem{}
	}
	b.items.items[key] = cachedItem{item: *it, when: now}
	b.items.mu.Unlock()
	return it, nil
}

// shownName is how a reply names repo's items: "" for the default repository, else its alias.
func (b *Bot) shownName(ctx context.Context, repo store.Repo) string {
	if def, _ := DefaultRepo(ctx, b.store, b.cfg.DefaultRepo); def != nil && def.Key == repo.Key {
		return ""
	}
	return repo.Alias
}

// linkedItems are the items refs name that GitHub has, in order: a bare #N the default repository's, NAME#N a tracked
// repository's (another NAME is talk).
func (b *Bot) linkedItems(ctx context.Context, refs []IssueRef, now time.Time) []linked {
	var out []linked
	for _, ref := range refs {
		var repo *store.Repo
		if ref.RepoQuery == "" {
			def, reason := DefaultRepo(ctx, b.store, b.cfg.DefaultRepo)
			if def == nil {
				b.noDefault.log("links: no reply to #" + strconv.Itoa(ref.Number) + " and the like: " + reason)
				continue
			}
			repo = def
		} else if r, _ := b.store.ResolveRepo(ctx, ref.RepoQuery); r != nil {
			repo = r
		} else {
			continue
		}
		it, err := b.item(ctx, *repo, ref.Number, now)
		if err != nil {
			log.Printf("links: %s#%d: GitHub did not answer, left out of the reply: %v", repo.Key, ref.Number, err)
			continue
		}
		out = append(out, linked{repo: *repo, shown: b.shownName(ctx, *repo), item: *it})
	}
	return out
}

// linkLine is one item as a reply says it: PR or Issue, its number linked, its title, its state, and its labels.
func linkLine(l linked) string {
	kind := "Issue"
	if l.item.IsPR() {
		kind = "PR"
	}
	title := strings.NewReplacer("[", `\[`, "]", `\]`).Replace(l.item.Title)
	line := fmt.Sprintf("**%s [%s#%d](%s)**: %s  (%s)", kind, l.shown, l.item.Number, l.item.HTMLURL, title, itemState(l.item))
	if chips := labelChips(l.item.Labels); chips != "" {
		line += "\n" + chips
	}
	return line
}

// linkEmbed is a reply's embed: a line per item, in its state's colour when it links one, grey when several.
func linkEmbed(items []linked) *discordgo.MessageEmbed {
	lines := make([]string, len(items))
	for i, l := range items {
		lines[i] = linkLine(l)
	}
	color := colorGrey
	if len(items) == 1 {
		color = stateColor(itemState(items[0].item))
	}
	return &discordgo.MessageEmbed{Description: cutLines(strings.Join(lines, "\n"), embedDescription), Color: color}
}

func embedHash(e *discordgo.MessageEmbed) string {
	h := sha256.New()
	fmt.Fprintf(h, "%s\x00%s\x00%s\x00%d", e.Title, e.URL, e.Description, e.Color)
	for _, f := range e.Fields {
		fmt.Fprintf(h, "\x00%s\x00%s", f.Name, f.Value)
	}
	return hex.EncodeToString(h.Sum(nil))[:16]
}

// LinkEmbed is the reply to text's issue and pull request references, or nil when it names none GitHub has; for a
// transport that keeps no reply to edit (Fluxer).
func (b *Bot) LinkEmbed(ctx context.Context, text string) *discordgo.MessageEmbed {
	refs := ParseIssueRefs(text, linkMost)
	if len(refs) == 0 {
		return nil
	}
	items := b.linkedItems(ctx, refs, time.Now())
	if len(items) == 0 {
		return nil
	}
	return linkEmbed(items)
}

// noPings lets a reply ping no one, its author included.
var noPings = &discordgo.MessageAllowedMentions{Parse: []discordgo.AllowedMentionType{}}

func (b *Bot) handleIssueRefs(ctx context.Context, s *discordgo.Session, m *discordgo.MessageCreate, refs []IssueRef) {
	items := b.linkedItems(ctx, refs, time.Now())
	if len(items) == 0 {
		return
	}
	embed := linkEmbed(items)
	msg, err := s.ChannelMessageSendComplex(m.ChannelID, &discordgo.MessageSend{
		Embeds:          []*discordgo.MessageEmbed{embed},
		Reference:       m.Reference(),
		AllowedMentions: noPings,
	})
	if err != nil {
		log.Printf("links: replying in channel %s failed: %v", m.ChannelID, err)
		return
	}
	keys := make([]string, len(items))
	for i, l := range items {
		keys[i] = l.key()
	}
	if err := b.store.AddLinkReply(ctx, store.LinkReply{ChannelID: m.ChannelID, MessageID: msg.ID, Refs: keys, EmbedHash: embedHash(embed)}); err != nil {
		log.Printf("links: keeping reply %s, to edit it later, failed: %v", msg.ID, err)
	}
}

// linkEditor is Discord as the edited replies use it.
type linkEditor interface {
	EditEmbed(channelID, messageID string, e *discordgo.MessageEmbed) error
}

type sessionLinks struct{ s *discordgo.Session }

func (l sessionLinks) EditEmbed(channelID, messageID string, e *discordgo.MessageEmbed) error {
	_, err := l.s.ChannelMessageEditComplex(&discordgo.MessageEdit{
		Channel: channelID, ID: messageID, Embeds: &[]*discordgo.MessageEmbed{e}, AllowedMentions: noPings,
	})
	return err
}

// refreshLinks edits each kept reply whose items changed since it was drawn; a reply older than linkKeep, past the
// newest linkTrack, or deleted on Discord is forgotten.
func (b *Bot) refreshLinks(ctx context.Context, d linkEditor, now time.Time) {
	if err := b.store.PruneLinkReplies(ctx, now.Add(-linkKeep), linkTrack); err != nil {
		log.Printf("links: forgetting old replies failed: %v", err)
	}
	replies, err := b.store.ListLinkReplies(ctx)
	if err != nil {
		log.Printf("links: reading the kept replies failed: %v", err)
		return
	}
	for _, r := range replies {
		var items []linked
		for _, key := range r.Refs {
			repoKey, num, ok := strings.Cut(key, "#")
			n, err := strconv.Atoi(num)
			if !ok || err != nil {
				continue
			}
			repo, err := b.store.ResolveRepo(ctx, repoKey)
			if err != nil || repo == nil {
				continue
			}
			it, err := b.item(ctx, *repo, n, now)
			if err != nil {
				log.Printf("links: %s: GitHub did not answer, reply %s looked at again later: %v", key, r.MessageID, err)
				items = nil
				break
			}
			items = append(items, linked{repo: *repo, shown: b.shownName(ctx, *repo), item: *it})
		}
		if len(items) == 0 {
			continue
		}
		embed := linkEmbed(items)
		hash := embedHash(embed)
		if hash == r.EmbedHash {
			continue
		}
		if err := d.EditEmbed(r.ChannelID, r.MessageID, embed); err != nil {
			if isUnknownMessage(err) {
				_ = b.store.DeleteLinkReply(ctx, r.ChannelID, r.MessageID)
				continue
			}
			log.Printf("links: editing reply %s in channel %s failed, tried again later: %v", r.MessageID, r.ChannelID, err)
			continue
		}
		if err := b.store.SetLinkReplyHash(ctx, r.ChannelID, r.MessageID, hash); err != nil {
			log.Printf("links: keeping reply %s's new look failed: %v", r.MessageID, err)
		}
	}
}

func (b *Bot) linkLoop(ctx context.Context) {
	ticker := time.NewTicker(linkRefresh)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			b.mu.Lock()
			dg := b.session
			b.mu.Unlock()
			if dg != nil {
				b.refreshLinks(ctx, sessionLinks{dg}, time.Now())
			}
		}
	}
}
