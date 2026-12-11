// SPDX-License-Identifier: GPL-3.0-or-later
package ci

import (
	"context"
	"fmt"
	"strconv"
	"strings"

	"github.com/scarletnx/wimsy-core/internal/store"
)

// CommandArgs carries parsed arguments for `/wimsy ci <subcommand>` (Discord) and `!wimsy ci <subcommand>` (Fluxer/Discord).
type CommandArgs struct {
	Subcommand   string
	ActorID      string
	ActorName    string
	Platform     string // "discord" or "fluxer"
	ChannelID    string
	Repo         string
	Ref          string
	BuildID      string
	Targets      string
	Backend      string
	ArtifactHost string
	TargetRepo   string
	Workflow     string
	PipelineName string
	EventKind    string
	JobID        int64
	UserID       string
	Note         string
}

// HandleCommand executes a CI command enforcing per-person ACLs (owner default, owner-only allow/revoke/pipeline).
func (s *Service) HandleCommand(ctx context.Context, a CommandArgs) string {
	sub := strings.ToLower(strings.TrimSpace(a.Subcommand))
	if sub == "" {
		sub = "status"
	}

	// Owner-only management subcommands
	switch sub {
	case "allow", "revoke", "pipeline-add", "pipeline-remove":
		if !s.IsOwner(ctx, a.ActorID, a.Platform) {
			return fmt.Sprintf("Only the owner (`%s`) can run `ci %s` (your id: `%s`).", s.cfg.OwnerID, sub, a.ActorID)
		}
	default:
		ok, err := s.IsAuthorized(ctx, a.ActorID, a.Platform)
		if err != nil {
			return "Error checking CI permissions: " + err.Error()
		}
		if !ok {
			return fmt.Sprintf("User `%s` is not authorized for CI commands. Only the owner (`%s`) can grant per-person access via `/wimsy ci allow <user_id>`.", a.ActorID, s.cfg.OwnerID)
		}
	}

	switch sub {
	case "status":
		repo := strings.TrimSpace(a.Repo)
		jobs, err := s.store.ListCIJobs(ctx, repo, 10)
		if err != nil {
			return "Error listing CI jobs: " + err.Error()
		}
		if len(jobs) == 0 {
			def := s.ResolveDefaultRepo(ctx, repo, a.ChannelID)
			return fmt.Sprintf("No CI jobs recorded yet (channel default repo: `%s`, backend: `%s`).", def, s.cfg.CIDefaultBackend)
		}
		var sb strings.Builder
		sb.WriteString("**Recent CI Jobs:**\n")
		for _, j := range jobs {
			ref := j.Ref
			if len(ref) > 10 {
				ref = ref[:10]
			}
			line := fmt.Sprintf("- `#%d` `%s` (`%s` @ `%s`) [%s] — **%s**", j.ID, j.SourceRepo, j.BuildID, ref, j.Backend, j.State)
			if j.RunURL != "" {
				line += fmt.Sprintf(" · %s", j.RunURL)
			}
			if j.ReleaseURL != "" {
				line += fmt.Sprintf(" · release: %s", j.ReleaseURL)
			}
			sb.WriteString(line + "\n")
		}
		return strings.TrimSpace(sb.String())

	case "run":
		repo := s.ResolveDefaultRepo(ctx, a.Repo, a.ChannelID)
		ref := strings.TrimSpace(a.Ref)
		if ref == "" {
			ref = "main"
		}
		buildID := strings.TrimSpace(a.BuildID)
		if buildID == "" {
			buildID = "manual"
		}
		backend := strings.TrimSpace(a.Backend)
		if backend == "" {
			backend = s.cfg.CIDefaultBackend
		}
		var targets []string
		for _, t := range strings.Split(a.Targets, ",") {
			if t = strings.TrimSpace(t); t != "" {
				targets = append(targets, t)
			}
		}
		who := a.ActorName
		if who == "" {
			who = a.ActorID
		}
		job, _, err := s.Dispatch(ctx, DispatchRequest{
			BuildID:      buildID,
			SourceRepo:   repo,
			Ref:          ref,
			Branch:       ref,
			Targets:      targets,
			Backend:      backend,
			ArtifactHost: s.cfg.CIDefaultArtifactHost,
			TriggeredBy:  who,
			Platform:     a.Platform,
			ChannelID:    a.ChannelID,
			ForceNew:     true,
		})
		if err != nil {
			return "CI dispatch failed: " + err.Error()
		}
		return fmt.Sprintf("Dispatched CI job `#%d` for `%s` (`%s` @ `%s`) via `%s` (artifacts: `%s`).\n%s",
			job.ID, job.SourceRepo, job.BuildID, job.Ref, job.Backend, job.ArtifactHost, job.RunURL)

	case "cancel":
		if a.JobID <= 0 {
			return "Provide a valid numeric `job_id` to cancel (e.g. `ci cancel 1`)."
		}
		job, err := s.Cancel(ctx, a.JobID)
		if err != nil {
			return "Cancel failed: " + err.Error()
		}
		return fmt.Sprintf("Cancelled CI job `#%d` (`%s` @ `%s`).", job.ID, job.SourceRepo, job.Ref)

	case "allow":
		uid := strings.TrimSpace(a.UserID)
		if !userIDRe.MatchString(uid) {
			return fmt.Sprintf("Invalid user_id %q: expected a numeric Discord or Fluxer user ID.", uid)
		}
		if err := s.store.AllowCIUser(ctx, uid, a.Note, a.ActorID); err != nil {
			return "Error allowing user: " + err.Error()
		}
		return fmt.Sprintf("Granted per-person CI access to user `%s`.", uid)

	case "revoke":
		uid := strings.TrimSpace(a.UserID)
		if uid == s.cfg.OwnerID {
			return "Cannot revoke the primary owner's CI access."
		}
		ok, err := s.store.RevokeCIUser(ctx, uid)
		if err != nil {
			return "Error revoking user: " + err.Error()
		}
		if !ok {
			return fmt.Sprintf("User `%s` was not in the CI allowlist.", uid)
		}
		return fmt.Sprintf("Revoked per-person CI access for user `%s`.", uid)

	case "pipeline-add":
		p := store.CIPipeline{
			Name:           a.PipelineName,
			SourceForge:    "github",
			SourceRepo:     a.Repo,
			EventKind:      a.EventKind,
			Backend:        a.Backend,
			TargetRepo:     a.TargetRepo,
			Workflow:       a.Workflow,
			DefaultTargets: a.Targets,
			ArtifactHost:   a.ArtifactHost,
			Enabled:        true,
		}
		if p.TargetRepo == "" {
			p.TargetRepo = p.SourceRepo
		}
		if p.Backend == "" {
			p.Backend = s.cfg.CIDefaultBackend
		}
		if p.ArtifactHost == "" {
			p.ArtifactHost = s.cfg.CIDefaultArtifactHost
		}
		if err := s.store.UpsertCIPipeline(ctx, p); err != nil {
			return "Error saving pipeline: " + err.Error()
		}
		return fmt.Sprintf("Saved CI pipeline `%s`: `%s` (%s) -> `%s` via `%s` (artifacts: `%s`).",
			strings.ToLower(p.Name), strings.ToLower(p.SourceRepo), p.EventKind, strings.ToLower(p.TargetRepo), p.Backend, p.ArtifactHost)

	case "pipeline-remove":
		ok, err := s.store.RemoveCIPipeline(ctx, a.PipelineName)
		if err != nil {
			return "Error removing pipeline: " + err.Error()
		}
		if !ok {
			return fmt.Sprintf("Pipeline `%s` not found.", a.PipelineName)
		}
		return fmt.Sprintf("Removed CI pipeline `%s`.", a.PipelineName)

	case "config":
		return s.FormatConfig(ctx, a.ChannelID)

	default:
		return "Unknown CI subcommand `" + sub + "`. Available: `status`, `run`, `cancel`, `allow`, `revoke`, `pipeline-add`, `pipeline-remove`, `config`."
	}
}

// ParseTextCommand parses `!wimsy ci <subcommand> [args...]` (used on Fluxer and as a Discord text fallback).
func ParseTextCommand(tokens []string) (CommandArgs, bool) {
	if len(tokens) == 0 || !strings.EqualFold(tokens[0], "ci") {
		return CommandArgs{}, false
	}
	args := CommandArgs{Subcommand: "status"}
	if len(tokens) > 1 {
		args.Subcommand = strings.ToLower(tokens[1])
	}
	rest := []string{}
	if len(tokens) > 2 {
		rest = tokens[2:]
	}
	// Support both positional args and key=value flags (e.g. repo=scarletnx/xspe ref=main backend=github)
	var pos []string
	for _, tok := range rest {
		if eq := strings.IndexByte(tok, '='); eq > 0 {
			k := strings.ToLower(tok[:eq])
			v := tok[eq+1:]
			switch k {
			case "repo":
				args.Repo = v
			case "ref":
				args.Ref = v
			case "build_id", "build":
				args.BuildID = v
			case "targets":
				args.Targets = v
			case "backend":
				args.Backend = v
			case "artifacts", "artifact_host":
				args.ArtifactHost = v
			case "target_repo":
				args.TargetRepo = v
			case "workflow":
				args.Workflow = v
			case "event":
				args.EventKind = v
			case "name":
				args.PipelineName = v
			case "user", "user_id":
				args.UserID = v
			case "note":
				args.Note = v
			}
		} else {
			pos = append(pos, tok)
		}
	}

	switch args.Subcommand {
	case "status":
		if args.Repo == "" && len(pos) > 0 {
			args.Repo = pos[0]
		}
	case "run":
		if args.Repo == "" && len(pos) > 0 {
			args.Repo = pos[0]
		}
		if args.Ref == "" && len(pos) > 1 {
			args.Ref = pos[1]
		}
		if args.BuildID == "" && len(pos) > 2 {
			args.BuildID = pos[2]
		}
		if args.Targets == "" && len(pos) > 3 {
			args.Targets = pos[3]
		}
		if args.Backend == "" && len(pos) > 4 {
			args.Backend = pos[4]
		}
	case "cancel":
		if len(pos) > 0 {
			args.JobID, _ = strconv.ParseInt(strings.TrimPrefix(pos[0], "#"), 10, 64)
		}
	case "allow", "revoke":
		if args.UserID == "" && len(pos) > 0 {
			uid := strings.Trim(pos[0], "<@!>")
			args.UserID = uid
		}
		if args.Note == "" && len(pos) > 1 {
			args.Note = strings.Join(pos[1:], " ")
		}
	case "pipeline-add":
		if args.PipelineName == "" && len(pos) > 0 {
			args.PipelineName = pos[0]
		}
		if args.Repo == "" && len(pos) > 1 {
			args.Repo = pos[1]
		}
		if args.TargetRepo == "" && len(pos) > 2 {
			args.TargetRepo = pos[2]
		}
	case "pipeline-remove":
		if args.PipelineName == "" && len(pos) > 0 {
			args.PipelineName = pos[0]
		}
	}
	return args, true
}

// FormatConfig renders active CI configuration, pipelines, and per-person ACLs.
func (s *Service) FormatConfig(ctx context.Context, channelID string) string {
	var sb strings.Builder
	sb.WriteString("**Wimsy CI Configuration**\n")
	sb.WriteString(fmt.Sprintf("- Owner (always allowed): `%s`\n", s.cfg.OwnerID))
	sb.WriteString(fmt.Sprintf("- Default backend: `%s` · Default artifacts: `%s`\n", s.cfg.CIDefaultBackend, s.cfg.CIDefaultArtifactHost))
	sb.WriteString(fmt.Sprintf("- Channel default repo: `%s` (channels `1560798248484999310`, `1560833104715710554` -> `scarletnx/xspe`)\n", s.ResolveDefaultRepo(ctx, "", channelID)))

	s.mu.RLock()
	var bNames []string
	for name := range s.backends {
		bNames = append(bNames, name)
	}
	s.mu.RUnlock()
	sb.WriteString(fmt.Sprintf("- Enabled backends: `%s`\n", strings.Join(bNames, "`, `")))

	acl, _ := s.store.ListCIACL(ctx)
	sb.WriteString("\n**Per-Person CI Allowlist:**\n")
	if len(acl) == 0 {
		sb.WriteString("- *(owner only — grant per-person access with `/wimsy ci allow <user_id>`)*\n")
	}
	for _, a := range acl {
		line := fmt.Sprintf("- `%s`", a.UserID)
		if a.DisplayName != "" {
			line += fmt.Sprintf(" (%s)", a.DisplayName)
		}
		sb.WriteString(line + "\n")
	}

	pipes, _ := s.store.ListCIPipelines(ctx)
	sb.WriteString("\n**CI Pipelines:**\n")
	if len(pipes) == 0 {
		sb.WriteString("- *(none — add with `/wimsy ci pipeline-add`)*\n")
	}
	for _, p := range pipes {
		sb.WriteString(fmt.Sprintf("- `%s`: `%s` (%s) -> `%s` via `%s` (artifacts: `%s`)\n",
			p.Name, p.SourceRepo, p.EventKind, p.TargetRepo, p.Backend, p.ArtifactHost))
	}
	return strings.TrimSpace(sb.String())
}
