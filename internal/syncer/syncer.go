// SPDX-License-Identifier: GPL-3.0-or-later
package syncer

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"log"
	"strings"
	"sync"

	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/forgejo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// Syncer mirrors GitHub organizations/repos to one or more Forgejo targets (for redundancy & rapid migration).
// It uses Forgejo's native pull-mirror for Git and incrementally syncs issues/PRs/comments preserving author info.
type Syncer struct {
	gh      *github.Client
	store   *store.Store
	targets []config.ForgejoTarget
	orgs    []string
	ghToken string

	mu        sync.Mutex
	userCache map[string]bool // targetName:username -> exists on Forgejo
}

func New(gh *github.Client, st *store.Store, targets []config.ForgejoTarget, orgs []string, ghToken string) *Syncer {
	return &Syncer{
		gh:        gh,
		store:     st,
		targets:   targets,
		orgs:      orgs,
		ghToken:   ghToken,
		userCache: make(map[string]bool),
	}
}

type Summary struct {
	ReposSynced  int
	IssuesSynced int
	Errors       []string
}

// RunOnce performs a full mirror + incremental issue/PR sync across all configured orgs & tracked repos.
func (s *Syncer) RunOnce(ctx context.Context) Summary {
	var sum Summary
	if len(s.targets) == 0 {
		return sum
	}

	// Collect unique GitHub repos from configured orgs + dynamic SQLite repos
	repoSet := make(map[string]github.RepoInfo)
	for _, org := range s.orgs {
		repos, err := s.gh.ListOrgRepos(ctx, org)
		if err != nil {
			sum.Errors = append(sum.Errors, fmt.Sprintf("list org %s: %v", org, err))
			continue
		}
		for _, r := range repos {
			repoSet[strings.ToLower(r.FullName)] = r
		}
	}
	if dbRepos, err := s.store.ListRepos(ctx); err == nil {
		for _, r := range dbRepos {
			if !r.Enabled {
				continue
			}
			if _, ok := repoSet[r.Key]; !ok {
				repoSet[r.Key] = github.RepoInfo{
					Name:          r.Name,
					FullName:      r.Owner + "/" + r.Name,
					CloneURL:      fmt.Sprintf("https://github.com/%s/%s.git", r.Owner, r.Name),
					DefaultBranch: r.DefaultBranch,
				}
			}
		}
	}

	for _, target := range s.targets {
		fj := forgejo.New(target.BaseURL, target.Token)
		for key, r := range repoSet {
			parts := strings.SplitN(r.FullName, "/", 2)
			if len(parts) != 2 {
				continue
			}
			ghOwner, repoName := parts[0], parts[1]
			dstOrg := target.TargetOrg
			if dstOrg == "" {
				dstOrg = ghOwner
			}

			if err := fj.EnsureOrg(ctx, dstOrg); err != nil {
				sum.Errors = append(sum.Errors, fmt.Sprintf("%s ensure org %s: %v", target.Name, dstOrg, err))
				continue
			}

			exists, err := fj.RepoExists(ctx, dstOrg, repoName)
			if err != nil {
				sum.Errors = append(sum.Errors, fmt.Sprintf("%s check %s/%s: %v", target.Name, dstOrg, repoName, err))
				continue
			}
			if !exists {
				log.Printf("sync[%s]: migrating %s -> %s/%s (with issues/PRs/releases)", target.Name, r.FullName, dstOrg, repoName)
				if err := fj.MigrateMirror(ctx, r.CloneURL, s.ghToken, dstOrg, repoName, r.Description, r.Private); err != nil {
					sum.Errors = append(sum.Errors, fmt.Sprintf("%s migrate %s: %v", target.Name, r.FullName, err))
					continue
				}
				sum.ReposSynced++
				continue
			}

			// Existing mirror: trigger Git mirror sync + incremental issue/PR sync
			if err := fj.TriggerMirrorSync(ctx, dstOrg, repoName); err != nil {
				sum.Errors = append(sum.Errors, fmt.Sprintf("%s mirror-sync %s/%s: %v", target.Name, dstOrg, repoName, err))
			} else {
				sum.ReposSynced++
			}

			n, err := s.syncIssues(ctx, fj, target.Name, ghOwner, repoName, dstOrg, key)
			if err != nil {
				sum.Errors = append(sum.Errors, fmt.Sprintf("%s issues %s: %v", target.Name, r.FullName, err))
			}
			sum.IssuesSynced += n
		}
	}
	return sum
}

func (s *Syncer) resolveSudo(ctx context.Context, fj *forgejo.Client, targetName, ghLogin string) string {
	if ghLogin == "" {
		return ""
	}
	ck := targetName + ":" + strings.ToLower(ghLogin)
	s.mu.Lock()
	exists, cached := s.userCache[ck]
	s.mu.Unlock()
	if cached {
		if exists {
			return ghLogin
		}
		return ""
	}
	ok := fj.UserExists(ctx, ghLogin)
	s.mu.Lock()
	s.userCache[ck] = ok
	s.mu.Unlock()
	if ok {
		return ghLogin
	}
	return ""
}

func (s *Syncer) syncIssues(ctx context.Context, fj *forgejo.Client, targetName, ghOwner, repoName, dstOrg, repoKey string) (int, error) {
	issues, err := s.gh.ListIssues(ctx, ghOwner, repoName, "all", 50)
	if err != nil {
		return 0, err
	}
	synced := 0
	for _, iss := range issues {
		kind := "issue"
		prefix := ""
		if iss.IsPR() {
			kind = "pr"
			prefix = "[PR] "
		}
		title := fmt.Sprintf("%s%s (GH #%d)", prefix, iss.Title, iss.Number)
		body := FormatMirrorBody(iss)
		hash := hashIssue(title, body, iss.State)

		existing, err := s.store.GetSyncMap(ctx, targetName, repoKey, kind, iss.Number)
		if err != nil {
			return synced, err
		}
		if existing != nil && existing.UpdatedHash == hash {
			continue
		}

		if existing == nil {
			sudo := s.resolveSudo(ctx, fj, targetName, iss.User.Login)
			created, err := fj.CreateIssue(ctx, dstOrg, repoName, title, body, sudo)
			if err != nil {
				return synced, err
			}
			if iss.State == "closed" {
				_ = fj.UpdateIssue(ctx, dstOrg, repoName, created.Index, title, body, "closed")
			}
			// Mirror comments on initial sync preserving authors
			if comments, err := s.gh.ListIssueComments(ctx, ghOwner, repoName, iss.Number); err == nil {
				for _, cm := range comments {
					cmSudo := s.resolveSudo(ctx, fj, targetName, cm.User.Login)
					cmBody := fmt.Sprintf("_Mirrored comment by **@%s** on %s ([original](%s))_\n\n%s",
						cm.User.Login, cm.CreatedAt.UTC().Format("2006-01-02 15:04 UTC"), cm.HTMLURL, cm.Body)
					_ = fj.CreateComment(ctx, dstOrg, repoName, created.Index, cmBody, cmSudo)
				}
			}
			_ = s.store.UpsertSyncMap(ctx, store.SyncMap{
				TargetName:   targetName,
				RepoKey:      repoKey,
				Kind:         kind,
				GitHubNumber: iss.Number,
				ForgejoIndex: created.Index,
				UpdatedHash:  hash,
			})
			synced++
		} else {
			if err := fj.UpdateIssue(ctx, dstOrg, repoName, existing.ForgejoIndex, title, body, iss.State); err != nil {
				return synced, err
			}
			existing.UpdatedHash = hash
			_ = s.store.UpsertSyncMap(ctx, *existing)
			synced++
		}
	}
	return synced, nil
}

// FormatMirrorBody preserves full GitHub author, timestamp, labels, and original URL for fast Forgejo migration.
func FormatMirrorBody(iss github.Issue) string {
	var labels []string
	for _, l := range iss.Labels {
		labels = append(labels, "`"+l.Name+"`")
	}
	labelLine := ""
	if len(labels) > 0 {
		labelLine = " | Labels: " + strings.Join(labels, ", ")
	}
	header := fmt.Sprintf(
		"> Mirrored from GitHub #%d by **@%s** on %s%s\n> Original: %s\n\n",
		iss.Number,
		iss.User.Login,
		iss.CreatedAt.UTC().Format("2006-01-02 15:04 UTC"),
		labelLine,
		iss.HTMLURL,
	)
	return header + iss.Body
}

func hashIssue(title, body, state string) string {
	h := sha256.New()
	h.Write([]byte(state))
	h.Write([]byte{0})
	h.Write([]byte(title))
	h.Write([]byte{0})
	h.Write([]byte(body))
	return hex.EncodeToString(h.Sum(nil))[:16]
}
