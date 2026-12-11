// SPDX-License-Identifier: GPL-3.0-or-later
// Package ci implements RFC 0004 multi-backend CI job dispatch, webhook ingestion,
// per-person ACLs (owner-default), and live Discord/Fluxer CI build cards for wimsy-core.
package ci

import (
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"regexp"
	"strings"
	"sync"
	"time"

	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/forgejo"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// DefaultCIChannelRepos maps DraVee's default Discord CI channels to scarletnx/xspe.
// Explicit channel bindings (kind=ci_builds) or command repo arguments override these defaults.
var DefaultCIChannelRepos = map[string]string{
	"1560798248484999310": "scarletnx/xspe",
	"1560833104715710554": "scarletnx/xspe",
}

var (
	repoRe     = regexp.MustCompile(`^[A-Za-z0-9._-]+/[A-Za-z0-9._-]+$`)
	refRe      = regexp.MustCompile(`^[A-Za-z0-9._/@^~+-]{1,200}$`)
	workflowRe = regexp.MustCompile(`^[A-Za-z0-9._-]+\.ya?ml$`)
	userIDRe   = regexp.MustCompile(`^[0-9]{15,22}$`)
)

// Card is a platform-agnostic CI status card posted/edited on Discord and/or Fluxer.
type Card struct {
	Title       string
	Description string
	URL         string
	Color       int
	Footer      string
	Timestamp   string
}

// CardPoster abstracts posting/editing live CI build cards across Discord and Fluxer transports.
type CardPoster interface {
	PostCICard(ctx context.Context, channelID string, card Card) (messageID string, err error)
	EditCICard(ctx context.Context, channelID, messageID string, card Card) error
}

// Manifest is the canonical RFC 0004 dispatch payload sent to CI workflows.
type Manifest struct {
	Schema         int      `json:"schema"`
	BuildID        string   `json:"build_id"`
	SourceForge    string   `json:"source_forge"`
	Host           string   `json:"host"`
	Repo           string   `json:"repo"`
	CloneURL       string   `json:"clone_url"`
	Branch         string   `json:"branch"`
	Ref            string   `json:"ref"`
	ShortSHA       string   `json:"short_sha"`
	PRNumber       int      `json:"pr_number"`
	PRURL          string   `json:"pr_url,omitempty"`
	PRTitle        string   `json:"pr_title,omitempty"`
	Tag            string   `json:"tag,omitempty"`
	Targets        []string `json:"targets,omitempty"`
	ArtifactHost   string   `json:"artifact_host"`
	IdempotencyKey string   `json:"idempotency_key"`
	DispatchedAt   string   `json:"dispatched_at"`
}

// DispatchRequest defines one CI job dispatch request (from Discord, Fluxer, MCP, or webhook).
type DispatchRequest struct {
	PipelineName string
	BuildID      string // pull_request | main | nightly | tag | manual | test
	SourceForge  string // github | forgejo
	SourceHost   string
	SourceRepo   string // owner/repo
	Ref          string
	Branch       string
	PRNumber     int
	PRURL        string
	PRTitle      string
	Tag          string
	Targets      []string
	Backend      string // github | forgejo | lan
	TargetRepo   string // workflow repo owner/repo
	Workflow     string // dispatch-build.yml
	DispatchMode string // repository_dispatch | workflow_dispatch
	ArtifactHost string // github | forgejo | b2
	TriggeredBy  string
	Platform     string // discord | fluxer | webhook | mcp
	ChannelID    string
	ForceNew     bool // true for manual runs so a re-run gets a unique idempotency key
}

// Backend executes a dispatch or cancellation against one CI system (GitHub, Forgejo, or LAN).
type Backend interface {
	Name() string
	Dispatch(ctx context.Context, req DispatchRequest, m Manifest) (runURL string, err error)
	Cancel(ctx context.Context, job store.CIJob) error
}

// Service coordinates CI dispatch, per-person ACLs, webhooks, status sync, and live cards.
type Service struct {
	cfg      *config.Config
	store    *store.Store
	gh       *github.Client
	backends map[string]Backend

	mu     sync.RWMutex
	poster CardPoster
}

// New creates a CI Service with GitHub (default), Forgejo (if configured), and LAN backends.
func New(cfg *config.Config, st *store.Store, gh *github.Client) *Service {
	s := &Service{
		cfg:      cfg,
		store:    st,
		gh:       gh,
		backends: make(map[string]Backend),
	}
	s.backends["github"] = &GitHubBackend{Client: gh}
	s.backends["lan"] = &LANBackend{}
	if len(cfg.ForgejoTargets) > 0 {
		t := cfg.ForgejoTargets[0]
		s.backends["forgejo"] = &ForgejoBackend{
			Target: t,
			Client: forgejo.New(t.BaseURL, t.Token),
		}
	}
	return s
}

// RegisterBackend registers or replaces a named dispatch backend (useful for tests or custom runners).
func (s *Service) RegisterBackend(b Backend) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.backends[b.Name()] = b
}

// SetCardPoster configures the multi-platform card poster (Discord + Fluxer).
func (s *Service) SetCardPoster(p CardPoster) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.poster = p
}

// SeedDefaults ensures the owner's Fluxer link (if configured) and default repo are present without overwriting edits.
func (s *Service) SeedDefaults(ctx context.Context) {
	if s.cfg.FluxerOwnerID != "" && s.cfg.OwnerID != "" {
		_ = s.store.LinkAccount(ctx, s.cfg.FluxerOwnerID, s.cfg.OwnerID)
	}
	if s.cfg.CIDefaultRepo != "" {
		if existing, _ := s.store.ResolveRepo(ctx, s.cfg.CIDefaultRepo); existing == nil {
			parts := strings.SplitN(s.cfg.CIDefaultRepo, "/", 2)
			if len(parts) == 2 {
				_ = s.store.UpsertRepo(ctx, parts[0], parts[1], parts[1], "main")
			}
		}
	}
}

// ResolveCanonicalUserID maps a Fluxer user ID to its linked Discord ID if a link exists.
func (s *Service) ResolveCanonicalUserID(ctx context.Context, userID, platform string) string {
	userID = strings.TrimSpace(userID)
	if userID == "" {
		return ""
	}
	if strings.EqualFold(platform, "fluxer") {
		if s.cfg.FluxerOwnerID != "" && userID == s.cfg.FluxerOwnerID {
			return s.cfg.OwnerID
		}
		if linked, err := s.store.ResolveDiscordIDFromFluxer(ctx, userID); err == nil && linked != "" {
			return linked
		}
	}
	return userID
}

// IsOwner reports whether actorID (on Discord or Fluxer) is the configured owner (default 464275051307335700).
func (s *Service) IsOwner(ctx context.Context, actorID, platform string) bool {
	if s.cfg.OwnerID == "" {
		return false
	}
	return s.ResolveCanonicalUserID(ctx, actorID, platform) == s.cfg.OwnerID
}

// IsAuthorized checks per-person CI permission: owner is always authorized; otherwise user must be in ci_acl.
func (s *Service) IsAuthorized(ctx context.Context, actorID, platform string) (bool, error) {
	if s.IsOwner(ctx, actorID, platform) {
		return true, nil
	}
	canonical := s.ResolveCanonicalUserID(ctx, actorID, platform)
	if canonical != "" {
		if ok, err := s.store.IsCIUserAllowed(ctx, canonical); err != nil {
			return false, err
		} else if ok {
			return true, nil
		}
	}
	if canonical != actorID && actorID != "" {
		return s.store.IsCIUserAllowed(ctx, actorID)
	}
	return false, nil
}

// ResolveDefaultRepo picks the repository for a channel: explicit query -> ci_builds binding -> default channel map -> CIDefaultRepo.
func (s *Service) ResolveDefaultRepo(ctx context.Context, query, channelID string) string {
	query = strings.TrimSpace(query)
	if query != "" {
		if r, _ := s.store.ResolveRepo(ctx, query); r != nil {
			return r.Key
		}
		return strings.ToLower(query)
	}
	if channelID != "" {
		if binds, err := s.store.ListBindings(ctx, store.BindCIBuilds); err == nil {
			for _, b := range binds {
				if b.ChannelID == channelID && b.RepoKey != "" {
					return b.RepoKey
				}
			}
		}
		if def, ok := DefaultCIChannelRepos[channelID]; ok {
			return def
		}
	}
	if s.cfg.CIDefaultRepo != "" {
		return s.cfg.CIDefaultRepo
	}
	if repos, err := s.store.ListRepos(ctx); err == nil && len(repos) > 0 {
		return repos[0].Key
	}
	return "scarletnx/xspe"
}

// Dispatch validates, deduplicates, records, dispatches, and posts a live CI card for one job.
func (s *Service) Dispatch(ctx context.Context, req DispatchRequest) (*store.CIJob, bool, error) {
	if ok, _ := s.store.IsCommandEnabled(ctx, "ci"); !ok {
		return nil, false, fmt.Errorf("CI dispatch is currently disabled (`/wimsy command set ci true`)")
	}
	if req.BuildID == "" {
		req.BuildID = "manual"
	}
	switch req.BuildID {
	case "pull_request", "main", "nightly", "tag", "manual", "test":
	default:
		return nil, false, fmt.Errorf("invalid build_id %q (want pull_request, main, nightly, tag, manual, or test)", req.BuildID)
	}

	req.SourceRepo = strings.ToLower(strings.TrimSpace(req.SourceRepo))
	if !repoRe.MatchString(req.SourceRepo) {
		return nil, false, fmt.Errorf("invalid source repo %q (expected owner/repo)", req.SourceRepo)
	}
	if req.Ref == "" {
		req.Ref = "main"
	}
	if !refRe.MatchString(req.Ref) || strings.Contains(req.Ref, "..") {
		return nil, false, fmt.Errorf("invalid ref %q", req.Ref)
	}
	if req.Branch == "" {
		req.Branch = req.Ref
	}
	if req.Backend == "" {
		req.Backend = s.cfg.CIDefaultBackend
	}
	if req.ArtifactHost == "" {
		req.ArtifactHost = s.cfg.CIDefaultArtifactHost
	}
	if req.SourceForge == "" {
		req.SourceForge = "github"
	}
	if req.SourceHost == "" {
		if req.SourceForge == "github" {
			req.SourceHost = "github.com"
		} else {
			req.SourceHost = "git.scarletnx.dev"
		}
	}
	if req.TargetRepo == "" {
		if s.cfg.CIDefaultWorkflowRepo != "" {
			req.TargetRepo = strings.ToLower(s.cfg.CIDefaultWorkflowRepo)
		} else {
			req.TargetRepo = req.SourceRepo
		}
	}
	if !repoRe.MatchString(req.TargetRepo) {
		return nil, false, fmt.Errorf("invalid target workflow repo %q (expected owner/repo)", req.TargetRepo)
	}
	if req.Workflow == "" {
		req.Workflow = s.cfg.CIDefaultWorkflowFile
	}
	if req.Workflow != "" && !workflowRe.MatchString(req.Workflow) {
		return nil, false, fmt.Errorf("invalid workflow filename %q", req.Workflow)
	}
	if req.DispatchMode == "" {
		if req.Backend == "github" {
			req.DispatchMode = "repository_dispatch"
		} else {
			req.DispatchMode = "workflow_dispatch"
		}
	}

	s.mu.RLock()
	backend, ok := s.backends[req.Backend]
	s.mu.RUnlock()
	if !ok {
		return nil, false, fmt.Errorf("CI backend %q is not configured on this node", req.Backend)
	}

	key := computeIdempotencyKey(req)
	shortSHA := req.Ref
	if len(shortSHA) > 10 {
		shortSHA = shortSHA[:10]
	}
	manifest := Manifest{
		Schema:         1,
		BuildID:        req.BuildID,
		SourceForge:    req.SourceForge,
		Host:           req.SourceHost,
		Repo:           req.SourceRepo,
		CloneURL:       fmt.Sprintf("https://%s/%s.git", req.SourceHost, req.SourceRepo),
		Branch:         req.Branch,
		Ref:            req.Ref,
		ShortSHA:       shortSHA,
		PRNumber:       req.PRNumber,
		PRURL:          req.PRURL,
		PRTitle:        collapseLine(req.PRTitle, 180),
		Tag:            req.Tag,
		Targets:        req.Targets,
		ArtifactHost:   req.ArtifactHost,
		IdempotencyKey: key,
		DispatchedAt:   time.Now().UTC().Format(time.RFC3339),
	}

	jobRecord := store.CIJob{
		IdempotencyKey: key,
		PipelineName:   req.PipelineName,
		BuildID:        req.BuildID,
		SourceForge:    req.SourceForge,
		SourceRepo:     req.SourceRepo,
		Ref:            req.Ref,
		Branch:         req.Branch,
		PRNumber:       req.PRNumber,
		PRTitle:        manifest.PRTitle,
		Backend:        req.Backend,
		TargetRepo:     req.TargetRepo,
		Targets:        strings.Join(req.Targets, ","),
		ArtifactHost:   req.ArtifactHost,
		State:          "queued",
		TriggeredBy:    req.TriggeredBy,
		Platform:       req.Platform,
		ChannelID:      req.ChannelID,
	}
	saved, created, err := s.store.CreateCIJob(ctx, jobRecord)
	if err != nil {
		return nil, false, err
	}
	if !created {
		return saved, false, nil // idempotent dedup
	}

	runURL, err := backend.Dispatch(ctx, req, manifest)
	if err != nil {
		_ = s.store.UpdateCIJobState(ctx, saved.ID, "error", 0, "", "")
		saved.State = "error"
		s.postOrUpdateCard(ctx, saved)
		return saved, true, fmt.Errorf("dispatch via %s failed: %w", req.Backend, err)
	}
	saved.State = "pending"
	saved.RunURL = runURL
	_ = s.store.UpdateCIJobState(ctx, saved.ID, "pending", 0, runURL, "")
	s.postOrUpdateCard(ctx, saved)
	return saved, true, nil
}

// Cancel cancels a recorded CI job via its backend and updates its live card.
func (s *Service) Cancel(ctx context.Context, jobID int64) (*store.CIJob, error) {
	job, err := s.store.GetCIJob(ctx, jobID)
	if err != nil {
		return nil, err
	}
	if job == nil {
		return nil, fmt.Errorf("CI job #%d not found", jobID)
	}
	s.mu.RLock()
	backend := s.backends[job.Backend]
	s.mu.RUnlock()
	if backend != nil {
		if err := backend.Cancel(ctx, *job); err != nil {
			return nil, fmt.Errorf("cancel job #%d on %s: %w", jobID, job.Backend, err)
		}
	}
	job.State = "cancelled"
	_ = s.store.UpdateCIJobState(ctx, job.ID, "cancelled", 0, "", "")
	s.postOrUpdateCard(ctx, job)
	return job, nil
}

// VerifyWebhookSignature validates GitHub (X-Hub-Signature-256: sha256=...) or Forgejo (X-Forgejo-Signature) HMAC-SHA256.
func VerifyWebhookSignature(secret string, payload []byte, sigHeader string) bool {
	if secret == "" {
		return true
	}
	sig := strings.TrimSpace(sigHeader)
	sig = strings.TrimPrefix(sig, "sha256=")
	if sig == "" {
		return false
	}
	mac := hmac.New(sha256.New, []byte(secret))
	mac.Write(payload)
	want := hex.EncodeToString(mac.Sum(nil))
	return hmac.Equal([]byte(strings.ToLower(want)), []byte(strings.ToLower(sig)))
}

// WebhookResult summarizes what HandleWebhook did.
type WebhookResult struct {
	Event      string        `json:"event"`
	Dispatched []store.CIJob `json:"dispatched,omitempty"`
	Updated    *store.CIJob  `json:"updated,omitempty"`
	Skipped    string        `json:"skipped,omitempty"`
}

// HandleWebhook processes an inbound GitHub or Forgejo webhook event.
func (s *Service) HandleWebhook(ctx context.Context, sourceForge, event string, body []byte) (*WebhookResult, error) {
	var payload map[string]any
	if err := json.Unmarshal(body, &payload); err != nil {
		return nil, fmt.Errorf("invalid webhook JSON: %w", err)
	}
	res := &WebhookResult{Event: event}

	// workflow_run status updates from GitHub Actions / Forgejo Actions
	if event == "workflow_run" {
		return s.handleWorkflowRunWebhook(ctx, payload, res)
	}

	repoObj, _ := payload["repository"].(map[string]any)
	sourceRepo, _ := repoObj["full_name"].(string)
	if sourceRepo == "" {
		res.Skipped = "webhook has no repository.full_name"
		return res, nil
	}

	var buildID, ref, branch, prURL, prTitle, tag string
	var prNum int

	switch event {
	case "pull_request":
		action, _ := payload["action"].(string)
		switch action {
		case "opened", "synchronize", "reopened":
		default:
			res.Skipped = fmt.Sprintf("ignored pull_request action %q", action)
			return res, nil
		}
		buildID = "pull_request"
		prObj, _ := payload["pull_request"].(map[string]any)
		if n, ok := payload["number"].(float64); ok {
			prNum = int(n)
		}
		if prNum == 0 {
			if n, ok := prObj["number"].(float64); ok {
				prNum = int(n)
			}
		}
		prURL, _ = prObj["html_url"].(string)
		prTitle, _ = prObj["title"].(string)
		if head, ok := prObj["head"].(map[string]any); ok {
			ref, _ = head["sha"].(string)
			branch, _ = head["ref"].(string)
		}
	case "push":
		rawRef, _ := payload["ref"].(string)
		ref, _ = payload["after"].(string)
		if strings.HasPrefix(rawRef, "refs/tags/") {
			buildID = "tag"
			tag = strings.TrimPrefix(rawRef, "refs/tags/")
			branch = tag
		} else {
			branch = strings.TrimPrefix(rawRef, "refs/heads/")
			defBranch, _ := repoObj["default_branch"].(string)
			if defBranch == "" {
				defBranch = "main"
			}
			if branch != defBranch {
				res.Skipped = fmt.Sprintf("ignored push to non-default branch %q", branch)
				return res, nil
			}
			buildID = "main"
		}
	default:
		res.Skipped = fmt.Sprintf("ignored event %q", event)
		return res, nil
	}

	if ref == "" {
		res.Skipped = "no commit ref in webhook payload"
		return res, nil
	}

	pipelines, err := s.store.FindMatchingPipelines(ctx, sourceForge, sourceRepo, buildID)
	if err != nil {
		return nil, err
	}
	if len(pipelines) == 0 {
		res.Skipped = fmt.Sprintf("no enabled CI pipeline matches %s %s (%s)", sourceForge, sourceRepo, buildID)
		return res, nil
	}

	for _, p := range pipelines {
		var targets []string
		for _, t := range strings.Split(p.DefaultTargets, ",") {
			if t = strings.TrimSpace(t); t != "" {
				targets = append(targets, t)
			}
		}
		job, _, err := s.Dispatch(ctx, DispatchRequest{
			PipelineName: p.Name,
			BuildID:      buildID,
			SourceForge:  sourceForge,
			SourceRepo:   sourceRepo,
			Ref:          ref,
			Branch:       branch,
			PRNumber:     prNum,
			PRURL:        prURL,
			PRTitle:      prTitle,
			Tag:          tag,
			Targets:      targets,
			Backend:      p.Backend,
			TargetRepo:   p.TargetRepo,
			Workflow:     p.Workflow,
			DispatchMode: p.DispatchMode,
			ArtifactHost: p.ArtifactHost,
			TriggeredBy:  "webhook:" + sourceForge,
			Platform:     "webhook",
		})
		if err != nil {
			return res, err
		}
		res.Dispatched = append(res.Dispatched, *job)
	}
	return res, nil
}

func (s *Service) handleWorkflowRunWebhook(ctx context.Context, payload map[string]any, res *WebhookResult) (*WebhookResult, error) {
	runObj, _ := payload["workflow_run"].(map[string]any)
	if runObj == nil {
		res.Skipped = "missing workflow_run object"
		return res, nil
	}
	repoObj, _ := payload["repository"].(map[string]any)
	repoName, _ := repoObj["full_name"].(string)
	headSHA, _ := runObj["head_sha"].(string)
	statusStr, _ := runObj["status"].(string)
	conclusion, _ := runObj["conclusion"].(string)
	runURL, _ := runObj["html_url"].(string)
	var runID int64
	if idF, ok := runObj["id"].(float64); ok {
		runID = int64(idF)
	}

	job, err := s.store.FindLatestCIJobByRef(ctx, repoName, headSHA)
	if err != nil || job == nil {
		res.Skipped = fmt.Sprintf("no tracked CI job for %s@%s", repoName, headSHA)
		return res, nil
	}

	state := "pending"
	if statusStr == "completed" {
		switch conclusion {
		case "success":
			state = "success"
		case "cancelled":
			state = "cancelled"
		default:
			state = "failure"
		}
	}

	// Attach latest GitHub Release link when artifact host is github and job succeeded
	releaseURL := ""
	if state == "success" && job.ArtifactHost == "github" && s.gh != nil {
		parts := strings.SplitN(job.SourceRepo, "/", 2)
		if len(parts) == 2 {
			if rels, err := s.gh.ListReleases(ctx, parts[0], parts[1], 1); err == nil && len(rels) > 0 {
				releaseURL = rels[0].HTMLURL
			}
		}
	}

	_ = s.store.UpdateCIJobState(ctx, job.ID, state, runID, runURL, releaseURL)
	job.State = state
	if runID > 0 {
		job.RunID = runID
	}
	if runURL != "" {
		job.RunURL = runURL
	}
	if releaseURL != "" {
		job.ReleaseURL = releaseURL
	}
	s.postOrUpdateCard(ctx, job)
	res.Updated = job
	return res, nil
}

func (s *Service) postOrUpdateCard(ctx context.Context, job *store.CIJob) {
	s.mu.RLock()
	poster := s.poster
	s.mu.RUnlock()
	if poster == nil || job == nil {
		return
	}

	card := FormatJobCard(*job)
	// Determine target channels: explicit job.ChannelID or bound ci_builds channels for repo
	chID := job.ChannelID
	if chID == "" {
		if binds, err := s.store.ListBindings(ctx, store.BindCIBuilds); err == nil {
			for _, b := range binds {
				if b.RepoKey == "" || strings.EqualFold(b.RepoKey, job.SourceRepo) {
					chID = b.ChannelID
					break
				}
			}
		}
	}
	if chID == "" {
		return
	}

	if job.MessageID != "" {
		_ = poster.EditCICard(ctx, chID, job.MessageID, card)
		return
	}
	if msgID, err := poster.PostCICard(ctx, chID, card); err == nil && msgID != "" {
		job.ChannelID = chID
		job.MessageID = msgID
		_ = s.store.UpdateCIJobCard(ctx, job.ID, chID, msgID)
	}
}

// FormatJobCard renders a CIJob into a clean embed card shared across Discord and Fluxer.
func FormatJobCard(j store.CIJob) Card {
	color := 0xd29922 // pending/queued amber
	badge := "🟡 " + strings.ToUpper(j.State)
	switch j.State {
	case "success":
		color = 0x2da44e
		badge = "🟢 SUCCESS"
	case "failure", "error":
		color = 0xd93025
		badge = "🔴 " + strings.ToUpper(j.State)
	case "cancelled":
		color = 0x6e7681
		badge = "⚪ CANCELLED"
	}

	shortRef := j.Ref
	if len(shortRef) > 10 {
		shortRef = shortRef[:10]
	}
	title := fmt.Sprintf("CI #%d · %s (%s)", j.ID, j.SourceRepo, j.BuildID)
	if j.PRNumber > 0 {
		title = fmt.Sprintf("CI #%d · %s PR #%d", j.ID, j.SourceRepo, j.PRNumber)
	}
	var desc strings.Builder
	desc.WriteString(fmt.Sprintf("**State:** %s\n", badge))
	desc.WriteString(fmt.Sprintf("**Ref:** `%s` · **Backend:** `%s` · **Artifacts:** `%s`\n", shortRef, j.Backend, j.ArtifactHost))
	if j.Targets != "" {
		desc.WriteString(fmt.Sprintf("**Targets:** `%s`\n", j.Targets))
	}
	if j.PRTitle != "" {
		desc.WriteString(fmt.Sprintf("**Title:** %s\n", j.PRTitle))
	}
	if j.RunURL != "" {
		desc.WriteString(fmt.Sprintf("**Run:** %s\n", j.RunURL))
	}
	if j.ReleaseURL != "" {
		desc.WriteString(fmt.Sprintf("**Release:** %s\n", j.ReleaseURL))
	}

	return Card{
		Title:       title,
		Description: strings.TrimSpace(desc.String()),
		URL:         j.RunURL,
		Color:       color,
		Footer:      fmt.Sprintf("Triggered by %s (%s) · key %s", j.TriggeredBy, j.Platform, j.IdempotencyKey),
		Timestamp:   time.Now().UTC().Format(time.RFC3339),
	}
}

func computeIdempotencyKey(req DispatchRequest) string {
	raw := strings.Join([]string{
		req.PipelineName,
		req.BuildID,
		strings.ToLower(req.SourceRepo),
		req.Ref,
		fmt.Sprintf("%d", req.PRNumber),
		req.Backend,
		strings.Join(req.Targets, ","),
	}, "|")
	if req.ForceNew {
		raw += fmt.Sprintf("|%d", time.Now().UnixNano())
	}
	sum := sha256.Sum256([]byte(raw))
	return hex.EncodeToString(sum[:])[:16]
}

func collapseLine(s string, maxLen int) string {
	fields := strings.Fields(strings.NewReplacer("\r", " ", "\n", " ").Replace(s))
	out := strings.Join(fields, " ")
	if len(out) > maxLen {
		return out[:maxLen]
	}
	return out
}

// --- Built-in Backends ---

// GitHubBackend dispatches to GitHub Actions via repository_dispatch or workflow_dispatch.
type GitHubBackend struct {
	Client *github.Client
}

func (b *GitHubBackend) Name() string { return "github" }

func (b *GitHubBackend) Dispatch(ctx context.Context, req DispatchRequest, m Manifest) (string, error) {
	if b.Client == nil {
		return "", fmt.Errorf("github client not configured")
	}
	parts := strings.SplitN(req.TargetRepo, "/", 2)
	if len(parts) != 2 {
		return "", fmt.Errorf("invalid target repo %q", req.TargetRepo)
	}
	if req.DispatchMode == "workflow_dispatch" {
		raw, _ := json.Marshal(m)
		inputs := map[string]string{
			"build_id":      m.BuildID,
			"source_host":   m.Host,
			"source_repo":   m.Repo,
			"source_ref":    m.Ref,
			"source_branch": m.Branch,
			"targets":       strings.Join(m.Targets, ","),
			"payload_json":  string(raw),
		}
		if err := b.Client.WorkflowDispatch(ctx, parts[0], parts[1], req.Workflow, "main", inputs); err != nil {
			return "", err
		}
	} else {
		if err := b.Client.RepositoryDispatch(ctx, parts[0], parts[1], m.BuildID, m); err != nil {
			return "", err
		}
	}
	return fmt.Sprintf("https://github.com/%s/actions", req.TargetRepo), nil
}

func (b *GitHubBackend) Cancel(ctx context.Context, job store.CIJob) error {
	if b.Client == nil || job.RunID <= 0 {
		return nil
	}
	parts := strings.SplitN(job.TargetRepo, "/", 2)
	if len(parts) != 2 {
		return nil
	}
	return b.Client.CancelWorkflowRun(ctx, parts[0], parts[1], job.RunID)
}

// ForgejoBackend dispatches to Forgejo Actions (e.g. git.scarletnx.dev) via workflow_dispatch.
type ForgejoBackend struct {
	Target config.ForgejoTarget
	Client *forgejo.Client
}

func (b *ForgejoBackend) Name() string { return "forgejo" }

func (b *ForgejoBackend) Dispatch(ctx context.Context, req DispatchRequest, m Manifest) (string, error) {
	if b.Client == nil {
		return "", fmt.Errorf("forgejo client not configured")
	}
	parts := strings.SplitN(req.TargetRepo, "/", 2)
	if len(parts) != 2 {
		return "", fmt.Errorf("invalid target repo %q", req.TargetRepo)
	}
	raw, _ := json.Marshal(m)
	inputs := map[string]string{
		"build_id":      m.BuildID,
		"source_host":   m.Host,
		"source_repo":   m.Repo,
		"source_ref":    m.Ref,
		"source_branch": m.Branch,
		"targets":       strings.Join(m.Targets, ","),
		"payload_json":  string(raw),
	}
	if err := b.Client.WorkflowDispatch(ctx, parts[0], parts[1], req.Workflow, "main", inputs); err != nil {
		return "", err
	}
	return fmt.Sprintf("%s/%s/actions", b.Target.BaseURL, req.TargetRepo), nil
}

func (b *ForgejoBackend) Cancel(_ context.Context, _ store.CIJob) error { return nil }

// LANBackend records a lock.sh-compatible local/LAN self-hosted runner job (devola/zero/popola/local).
type LANBackend struct{}

func (b *LANBackend) Name() string { return "lan" }

func (b *LANBackend) Dispatch(_ context.Context, req DispatchRequest, m Manifest) (string, error) {
	return fmt.Sprintf("lan://%s/%s@%s", req.TargetRepo, m.BuildID, m.ShortSHA), nil
}

func (b *LANBackend) Cancel(_ context.Context, _ store.CIJob) error { return nil }
