// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"fmt"
	"log"
	"regexp"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// The builds: !nightly (the newest nightly, and the one being built while a scheduled run has not ended), !release
// (the newest version, the nightly while there is none) and !release #N (a pull request's builds), each a release's
// downloads, a line per system with the application's emoji of it.

// platform is a system a release file is for: the word its file name says it with, its name, and the application's
// emoji of it (Wimsy as that system, drawn in scarletnx/wimsy-dist), "" for none.
type platform struct {
	words []string
	name  string
	emoji string
}

// platforms are in the order a release's downloads list them; a system not here is listed after them by its word.
var platforms = []platform{
	{[]string{"linux"}, "Linux", "wimsy_linux"},
	{[]string{"windows", "win64", "win32", "win"}, "Windows", "wimsy_windows"},
	{[]string{"android"}, "Android", "wimsy_android"},
	{[]string{"macos", "mac", "osx", "darwin"}, "macOS", "wimsy_macos"},
	{[]string{"ios"}, "iOS", "wimsy_ios"},
	{[]string{"dos"}, "DOS", ""},
	{[]string{"freebsd"}, "FreeBSD", ""},
}

// packageExts are the files a release's downloads list, the longest first; any other file (checksums, signatures,
// zsync's) is left out.
var packageExts = []string{".tar.gz", ".tar.xz", ".tar.zst", ".appimage", ".zip", ".apk", ".ipa", ".exe", ".msi", ".dmg", ".7z", ".tgz", ".deb", ".rpm"}

// icons are the application's emojis as a message writes them (<:name:id>), by name; found at each start.
type icons struct {
	mu     sync.Mutex
	byName map[string]string
}

func (i *icons) get(name string) string {
	if name == "" {
		return ""
	}
	i.mu.Lock()
	defer i.mu.Unlock()
	return i.byName[name]
}

// load keeps emojis (the application's), logging each platform's emoji the application lacks: its downloads go
// without it.
func (i *icons) load(emojis []*discordgo.Emoji) {
	byName := map[string]string{}
	for _, e := range emojis {
		if e != nil && e.Name != "" && e.ID != "" {
			byName[e.Name] = "<:" + e.Name + ":" + e.ID + ">"
		}
	}
	for _, p := range platforms {
		if p.emoji != "" && byName[p.emoji] == "" {
			log.Printf("discord: the application has no emoji %s: the %s downloads go without their icon", p.emoji, p.name)
		}
	}
	i.mu.Lock()
	i.byName = byName
	i.mu.Unlock()
}

// assetCommit is the commit a release file's name says it was made from: xspe-<commit>-linux-arm64.tar.gz.
var assetCommit = regexp.MustCompile(`^[A-Za-z]+-([0-9a-f]{7,40})-`)

// releaseFile is a release file the downloads list: its system, what it is for (its architecture, as its name says
// it), its kind of file and its address.
type releaseFile struct {
	system, arch, ext, url string
	// commit is the one its name says, "" for none; at is when the file was last uploaded
	commit string
	at     time.Time
}

// fileOf reads a release file's name: xspe-<commit>-linux-arm64.tar.gz, ScarletNX-windows-x86_64.zip. ok is false
// for a file the downloads leave out, or one that names no system.
func fileOf(a github.ReleaseAsset) (f releaseFile, ok bool) {
	lower := strings.ToLower(a.Name)
	for _, ext := range packageExts {
		if strings.HasSuffix(lower, ext) {
			f.ext = a.Name[len(a.Name)-len(ext):]
			lower = lower[:len(lower)-len(ext)]
			break
		}
	}
	if f.ext == "" {
		return f, false
	}
	words := strings.Split(lower, "-")
	for i, w := range words {
		for _, p := range platforms {
			for _, pw := range p.words {
				if w == pw {
					f.system = p.name
					f.arch = strings.Join(words[i+1:], "-")
					f.url = a.BrowserDownloadURL
					f.at = a.UpdatedAt
					if m := assetCommit.FindStringSubmatch(a.Name); m != nil {
						f.commit = m[1]
					}
					return f, true
				}
			}
		}
	}
	return f, false
}

// older says whether f was made from another commit than the release's (either may be a short hash).
func (f releaseFile) older(commit string) bool {
	return f.commit != "" && commit != "" && !strings.HasPrefix(commit, f.commit) && !strings.HasPrefix(f.commit, commit)
}

// downloadLines are a release's downloads, a line per system: its emoji, its name, its kind of file when it has one
// kind, and each file linked by its architecture. With the release's commit, a file whose name says another one is
// marked with that commit and its day: a rolling release keeps the last file of a system whose build failed.
func (b *Bot) downloadLines(r *github.Release, commit ...string) []string {
	bySystem := map[string][]releaseFile{}
	for _, a := range r.Assets {
		if f, ok := fileOf(a); ok {
			bySystem[f.system] = append(bySystem[f.system], f)
		}
	}
	var lines []string
	for _, p := range platforms {
		files := bySystem[p.name]
		if len(files) == 0 {
			continue
		}
		sort.SliceStable(files, func(i, j int) bool { return files[i].arch < files[j].arch })
		exts := map[string]bool{}
		for _, f := range files {
			exts[strings.ToLower(f.ext)] = true
		}
		links := make([]string, len(files))
		for i, f := range files {
			text := f.arch
			if len(exts) > 1 || text == "" {
				text = strings.TrimSpace(f.arch + " " + f.ext)
			}
			links[i] = fmt.Sprintf("[%s](%s)", text, f.url)
			if len(commit) > 0 && f.older(commit[0]) {
				links[i] += fmt.Sprintf(" (old: `%.7s`", f.commit)
				if !f.at.IsZero() {
					links[i] += ", " + f.at.UTC().Format("2006-01-02")
				}
				links[i] += ")"
			}
		}
		line := p.name
		if len(exts) == 1 && files[0].arch != "" {
			line += " (" + files[0].ext + ")"
		}
		line += ": " + strings.Join(links, " · ")
		if icon := b.icons.get(p.emoji); icon != "" {
			line = icon + " " + line
		}
		lines = append(lines, line)
	}
	return lines
}

// buildEmbed is a release as a command's answer shows it: its name linked, said over its downloads, grey for a
// prerelease.
func (b *Bot) buildEmbed(r *github.Release, said string) *discordgo.MessageEmbed {
	desc := said
	lines := b.downloadLines(r)
	if len(lines) == 0 {
		lines = []string{"No downloads on it yet."}
	}
	if desc != "" {
		desc += "\n"
	}
	desc += strings.Join(lines, "\n")
	title := r.Name
	if title == "" {
		title = r.TagName
	}
	color := colorOpen
	if r.Prerelease {
		color = colorGrey
	}
	return &discordgo.MessageEmbed{Title: cutLetters(title, 256), URL: r.HTMLURL, Description: cutLines(desc, embedDescription), Color: color}
}

func note(text string) *discordgo.MessageEmbed {
	return &discordgo.MessageEmbed{Description: text, Color: colorGrey}
}

// isNightlyTag is a nightly's tag: nightly, or nightly-<day>-<commit>.
func isNightlyTag(tag string) bool { return tag == "nightly" || strings.HasPrefix(tag, "nightly-") }

// newestNightly is the newest nightly published in repo with a download on it; nil, nil when there is none.
func (b *Bot) newestNightly(ctx context.Context, repo store.Repo) (*github.Release, error) {
	rels, err := b.gh.ListReleases(ctx, repo.Owner, repo.Name, 30)
	if err != nil {
		return nil, err
	}
	var best *github.Release
	for i := range rels {
		r := &rels[i]
		if r.Draft || !isNightlyTag(r.TagName) || len(b.downloadLines(r)) == 0 {
			continue
		}
		if best == nil || r.PublishedAt.After(best.PublishedAt) {
			best = r
		}
	}
	return best, nil
}

// nightlyBuilding is the nightly being built, when the newest scheduled run of repo's branch has not ended: its run
// and when it began; "" when none is, and what GitHub did not answer when it did not.
func (b *Bot) nightlyBuilding(ctx context.Context, repo store.Repo) string {
	run, err := b.gh.NewestRun(ctx, repo.Owner, repo.Name, "schedule", repo.DefaultBranch)
	if err != nil {
		log.Printf("builds: %s's scheduled runs: %v", repo.Key, err)
		return "Whether a nightly is being built is not known: GitHub did not list the scheduled builds."
	}
	if run == nil || run.Status == "completed" {
		return ""
	}
	began := run.RunStartedAt
	if began.IsZero() {
		began = run.CreatedAt
	}
	return fmt.Sprintf("A nightly is being built: [run %d](%s), begun %s UTC.", run.ID, run.HTMLURL, began.UTC().Format("2006-01-02 15:04"))
}

// nightlyRepo is where repo's nightlies and pull requests' builds are released: WIMSY_NIGHTLY_REPO for the default
// repository, else repo itself.
func (b *Bot) nightlyRepo(ctx context.Context, repo store.Repo) store.Repo {
	if b.cfg.NightlyRepo == "" {
		return repo
	}
	if def, _ := DefaultRepo(ctx, b.store, b.cfg.DefaultRepo); def == nil || def.Key != repo.Key {
		return repo
	}
	owner, name, _ := strings.Cut(b.cfg.NightlyRepo, "/")
	return store.Repo{Key: b.cfg.NightlyRepo, Owner: owner, Name: name, Alias: name, DefaultBranch: "main"}
}

// CommandEmbed is the answer to !nightly, !release or !release #N (prNum) of repoQ's repository (the default one when
// repoQ is ""), or nil, the reason logged, when there is no repository to answer of.
func (b *Bot) CommandEmbed(ctx context.Context, cmd, repoQ string, prNum int) *discordgo.MessageEmbed {
	target, reason := DefaultRepo(ctx, b.store, b.cfg.DefaultRepo)
	if repoQ != "" {
		if r, _ := b.store.ResolveRepo(ctx, repoQ); r != nil {
			target = r
		} else {
			return note(fmt.Sprintf("`%s` is no repository tracked here.", escapeMarkdown(repoQ)))
		}
	}
	if target == nil {
		b.noDefault.log("builds: no answer to !" + cmd + ": " + reason)
		return nil
	}
	nightlies := b.nightlyRepo(ctx, *target)
	switch {
	case cmd == "nightly":
		building := b.nightlyBuilding(ctx, *target)
		r, err := b.newestNightly(ctx, nightlies)
		if err != nil {
			log.Printf("builds: %s's releases: %v", nightlies.Key, err)
			return note("GitHub did not list the nightlies; try again in a minute.")
		}
		if r == nil {
			return note(strings.TrimSpace("No nightly is published yet. " + building))
		}
		return b.buildEmbed(r, building)
	case prNum > 0:
		r, err := b.gh.ReleaseByTag(ctx, nightlies.Owner, nightlies.Name, fmt.Sprintf("pr-%d", prNum))
		if err != nil {
			log.Printf("builds: %s's release pr-%d: %v", nightlies.Key, prNum, err)
			return note("GitHub did not answer; try again in a minute.")
		}
		if r == nil {
			return note(fmt.Sprintf("No builds for #%d: a pull request has them while it is open and its last push built.", prNum))
		}
		return b.buildEmbed(r, "")
	default:
		r, err := b.gh.LatestRelease(ctx, target.Owner, target.Name)
		if err != nil {
			log.Printf("builds: %s's latest release: %v", target.Key, err)
			return note("GitHub did not answer; try again in a minute.")
		}
		if r != nil {
			return b.buildEmbed(r, "")
		}
		n, err := b.newestNightly(ctx, nightlies)
		if err == nil && n != nil {
			return b.buildEmbed(n, "No version is released yet. The newest nightly:")
		}
		return note("No version and no nightly are published yet.")
	}
}

func (b *Bot) handleBangCommand(ctx context.Context, s *discordgo.Session, m *discordgo.MessageCreate, cmd, repoQ string, prNum int) {
	e := b.CommandEmbed(ctx, cmd, repoQ, prNum)
	if e == nil {
		return
	}
	if _, err := s.ChannelMessageSendComplex(m.ChannelID, &discordgo.MessageSend{
		Embeds: []*discordgo.MessageEmbed{e}, Reference: m.Reference(), AllowedMentions: noPings,
	}); err != nil {
		log.Printf("builds: answering !%s in channel %s failed: %v", cmd, m.ChannelID, err)
	}
}

// loadIcons asks Discord for the application's emojis once the session is up.
func (b *Bot) loadIcons(dg *discordgo.Session) {
	appID := dg.State.User.ID
	emojis, err := dg.ApplicationEmojis(appID)
	if err != nil {
		log.Printf("discord: listing the application's emojis failed, the downloads go without their icons: %v", err)
		return
	}
	b.icons.load(emojis)
}
