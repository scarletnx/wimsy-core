// SPDX-License-Identifier: GPL-3.0-or-later
package store

import (
	"context"
	"database/sql"
	"fmt"
	"strings"
	"time"
)

// CIPipeline maps a source repository + event to a dispatch target (GitHub Actions, Forgejo Actions, or LAN).
type CIPipeline struct {
	Name           string    `json:"name"`
	SourceForge    string    `json:"source_forge"`    // github | forgejo
	SourceRepo     string    `json:"source_repo"`     // owner/repo
	EventKind      string    `json:"event_kind"`      // pull_request | main | nightly | tag | manual | any
	Backend        string    `json:"backend"`         // github | forgejo | lan
	TargetRepo     string    `json:"target_repo"`     // workflow repo owner/repo
	Workflow       string    `json:"workflow"`        // dispatch-build.yml
	DispatchMode   string    `json:"dispatch_mode"`   // repository_dispatch | workflow_dispatch
	DefaultTargets string    `json:"default_targets"` // comma-separated targets
	ArtifactHost   string    `json:"artifact_host"`   // github | forgejo | b2
	Enabled        bool      `json:"enabled"`
	CreatedAt      time.Time `json:"created_at"`
}

// CIJob tracks one dispatched CI build, its live status, and its Discord/Fluxer card message.
type CIJob struct {
	ID             int64     `json:"id"`
	IdempotencyKey string    `json:"idempotency_key"`
	PipelineName   string    `json:"pipeline_name"`
	BuildID        string    `json:"build_id"`
	SourceForge    string    `json:"source_forge"`
	SourceRepo     string    `json:"source_repo"`
	Ref            string    `json:"ref"`
	Branch         string    `json:"branch"`
	PRNumber       int       `json:"pr_number"`
	PRTitle        string    `json:"pr_title"`
	Backend        string    `json:"backend"`
	TargetRepo     string    `json:"target_repo"`
	Targets        string    `json:"targets"`
	ArtifactHost   string    `json:"artifact_host"`
	State          string    `json:"state"` // queued | pending | success | failure | cancelled | error
	RunID          int64     `json:"run_id"`
	RunURL         string    `json:"run_url"`
	ReleaseURL     string    `json:"release_url"`
	TriggeredBy    string    `json:"triggered_by"`
	Platform       string    `json:"platform"` // discord | fluxer | webhook | mcp
	ChannelID      string    `json:"channel_id"`
	MessageID      string    `json:"message_id"`
	CreatedAt      time.Time `json:"created_at"`
	UpdatedAt      time.Time `json:"updated_at"`
}

// CIACLEntry represents one individual user explicitly authorized by the owner to run CI commands.
type CIACLEntry struct {
	UserID      string    `json:"user_id"`
	DisplayName string    `json:"display_name"`
	GrantedBy   string    `json:"granted_by"`
	CreatedAt   time.Time `json:"created_at"`
}

// AccountLink maps one Fluxer user ID to one Discord user ID for unified owner/ACL identity across platforms.
type AccountLink struct {
	FluxerID  string    `json:"fluxer_id"`
	DiscordID string    `json:"discord_id"`
	CreatedAt time.Time `json:"created_at"`
}

// --- CI Pipelines ---

func (s *Store) UpsertCIPipeline(ctx context.Context, p CIPipeline) error {
	p.Name = strings.ToLower(strings.TrimSpace(p.Name))
	p.SourceRepo = strings.ToLower(strings.TrimSpace(p.SourceRepo))
	p.TargetRepo = strings.ToLower(strings.TrimSpace(p.TargetRepo))
	if p.Name == "" || p.SourceRepo == "" || p.TargetRepo == "" {
		return fmt.Errorf("pipeline name, source_repo, and target_repo are required")
	}
	if p.SourceForge == "" {
		p.SourceForge = "github"
	}
	if p.EventKind == "" {
		p.EventKind = "pull_request"
	}
	if p.Backend == "" {
		p.Backend = "github"
	}
	if p.Workflow == "" {
		p.Workflow = "dispatch-build.yml"
	}
	if p.DispatchMode == "" {
		if p.Backend == "github" {
			p.DispatchMode = "repository_dispatch"
		} else {
			p.DispatchMode = "workflow_dispatch"
		}
	}
	if p.ArtifactHost == "" {
		p.ArtifactHost = "github"
	}
	en := 1
	if !p.Enabled {
		en = 0
	}
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO ci_pipelines (
			name, source_forge, source_repo, event_kind, backend, target_repo,
			workflow, dispatch_mode, default_targets, artifact_host, enabled, created_at
		) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT(name) DO UPDATE SET
			source_forge=excluded.source_forge,
			source_repo=excluded.source_repo,
			event_kind=excluded.event_kind,
			backend=excluded.backend,
			target_repo=excluded.target_repo,
			workflow=excluded.workflow,
			dispatch_mode=excluded.dispatch_mode,
			default_targets=excluded.default_targets,
			artifact_host=excluded.artifact_host,
			enabled=excluded.enabled
	`, p.Name, p.SourceForge, p.SourceRepo, p.EventKind, p.Backend, p.TargetRepo,
		p.Workflow, p.DispatchMode, p.DefaultTargets, p.ArtifactHost, en, now)
	return err
}

func (s *Store) RemoveCIPipeline(ctx context.Context, name string) (bool, error) {
	res, err := s.db.ExecContext(ctx, `DELETE FROM ci_pipelines WHERE name=?`, strings.ToLower(strings.TrimSpace(name)))
	if err != nil {
		return false, err
	}
	n, _ := res.RowsAffected()
	return n > 0, nil
}

func (s *Store) ListCIPipelines(ctx context.Context) ([]CIPipeline, error) {
	rows, err := s.db.QueryContext(ctx, `
		SELECT name, source_forge, source_repo, event_kind, backend, target_repo,
		       workflow, dispatch_mode, default_targets, artifact_host, enabled, created_at
		FROM ci_pipelines ORDER BY name
	`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []CIPipeline
	for rows.Next() {
		var p CIPipeline
		var en int
		var ts string
		if err := rows.Scan(
			&p.Name, &p.SourceForge, &p.SourceRepo, &p.EventKind, &p.Backend, &p.TargetRepo,
			&p.Workflow, &p.DispatchMode, &p.DefaultTargets, &p.ArtifactHost, &en, &ts,
		); err != nil {
			return nil, err
		}
		p.Enabled = en != 0
		p.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, p)
	}
	return out, rows.Err()
}

func (s *Store) FindMatchingPipelines(ctx context.Context, sourceForge, sourceRepo, eventKind string) ([]CIPipeline, error) {
	rows, err := s.db.QueryContext(ctx, `
		SELECT name, source_forge, source_repo, event_kind, backend, target_repo,
		       workflow, dispatch_mode, default_targets, artifact_host, enabled, created_at
		FROM ci_pipelines
		WHERE enabled=1
		  AND lower(source_repo)=lower(?)
		  AND (lower(source_forge)=lower(?) OR source_forge='any')
		  AND (lower(event_kind)=lower(?) OR event_kind='any')
		ORDER BY name
	`, sourceRepo, sourceForge, eventKind)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []CIPipeline
	for rows.Next() {
		var p CIPipeline
		var en int
		var ts string
		if err := rows.Scan(
			&p.Name, &p.SourceForge, &p.SourceRepo, &p.EventKind, &p.Backend, &p.TargetRepo,
			&p.Workflow, &p.DispatchMode, &p.DefaultTargets, &p.ArtifactHost, &en, &ts,
		); err != nil {
			return nil, err
		}
		p.Enabled = en != 0
		p.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, p)
	}
	return out, rows.Err()
}

// --- CI Jobs ---

// CreateCIJob inserts a job; returns (job, true, nil) if newly created, or (existing, false, nil) if idempotency_key already exists.
func (s *Store) CreateCIJob(ctx context.Context, j CIJob) (*CIJob, bool, error) {
	if j.IdempotencyKey == "" {
		return nil, false, fmt.Errorf("idempotency_key is required")
	}
	if j.State == "" {
		j.State = "queued"
	}
	existing, err := s.GetCIJobByKey(ctx, j.IdempotencyKey)
	if err != nil {
		return nil, false, err
	}
	if existing != nil {
		return existing, false, nil
	}
	now := time.Now().UTC()
	ts := now.Format(time.RFC3339)
	res, err := s.db.ExecContext(ctx, `
		INSERT INTO ci_jobs (
			idempotency_key, pipeline_name, build_id, source_forge, source_repo,
			ref, branch, pr_number, pr_title, backend, target_repo, targets,
			artifact_host, state, run_id, run_url, release_url, triggered_by,
			platform, channel_id, message_id, created_at, updated_at
		) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
	`, j.IdempotencyKey, j.PipelineName, j.BuildID, j.SourceForge, strings.ToLower(j.SourceRepo),
		j.Ref, j.Branch, j.PRNumber, j.PRTitle, j.Backend, strings.ToLower(j.TargetRepo), j.Targets,
		j.ArtifactHost, j.State, j.RunID, j.RunURL, j.ReleaseURL, j.TriggeredBy,
		j.Platform, j.ChannelID, j.MessageID, ts, ts)
	if err != nil {
		return nil, false, err
	}
	id, _ := res.LastInsertId()
	j.ID = id
	j.CreatedAt = now
	j.UpdatedAt = now
	return &j, true, nil
}

func scanCIJob(scan func(dest ...any) error) (*CIJob, error) {
	var j CIJob
	var created, updated string
	if err := scan(
		&j.ID, &j.IdempotencyKey, &j.PipelineName, &j.BuildID, &j.SourceForge, &j.SourceRepo,
		&j.Ref, &j.Branch, &j.PRNumber, &j.PRTitle, &j.Backend, &j.TargetRepo, &j.Targets,
		&j.ArtifactHost, &j.State, &j.RunID, &j.RunURL, &j.ReleaseURL, &j.TriggeredBy,
		&j.Platform, &j.ChannelID, &j.MessageID, &created, &updated,
	); err != nil {
		return nil, err
	}
	j.CreatedAt, _ = time.Parse(time.RFC3339, created)
	j.UpdatedAt, _ = time.Parse(time.RFC3339, updated)
	return &j, nil
}

const ciJobCols = `id, idempotency_key, pipeline_name, build_id, source_forge, source_repo,
	ref, branch, pr_number, pr_title, backend, target_repo, targets,
	artifact_host, state, run_id, run_url, release_url, triggered_by,
	platform, channel_id, message_id, created_at, updated_at`

func (s *Store) GetCIJob(ctx context.Context, id int64) (*CIJob, error) {
	row := s.db.QueryRowContext(ctx, `SELECT `+ciJobCols+` FROM ci_jobs WHERE id=?`, id)
	j, err := scanCIJob(row.Scan)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	return j, err
}

func (s *Store) GetCIJobByKey(ctx context.Context, key string) (*CIJob, error) {
	row := s.db.QueryRowContext(ctx, `SELECT `+ciJobCols+` FROM ci_jobs WHERE idempotency_key=?`, key)
	j, err := scanCIJob(row.Scan)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	return j, err
}

func (s *Store) FindLatestCIJobByRef(ctx context.Context, sourceRepo, ref string) (*CIJob, error) {
	row := s.db.QueryRowContext(ctx, `
		SELECT `+ciJobCols+` FROM ci_jobs
		WHERE lower(source_repo)=lower(?) AND ref=?
		ORDER BY id DESC LIMIT 1
	`, sourceRepo, ref)
	j, err := scanCIJob(row.Scan)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	return j, err
}

func (s *Store) UpdateCIJobState(ctx context.Context, id int64, state string, runID int64, runURL, releaseURL string) error {
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		UPDATE ci_jobs SET
			state=?,
			run_id=CASE WHEN ? > 0 THEN ? ELSE run_id END,
			run_url=CASE WHEN ? != '' THEN ? ELSE run_url END,
			release_url=CASE WHEN ? != '' THEN ? ELSE release_url END,
			updated_at=?
		WHERE id=?
	`, state, runID, runID, runURL, runURL, releaseURL, releaseURL, now, id)
	return err
}

func (s *Store) UpdateCIJobCard(ctx context.Context, id int64, channelID, messageID string) error {
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `UPDATE ci_jobs SET channel_id=?, message_id=?, updated_at=? WHERE id=?`, channelID, messageID, now, id)
	return err
}

func (s *Store) ListCIJobs(ctx context.Context, repo string, limit int) ([]CIJob, error) {
	if limit <= 0 || limit > 100 {
		limit = 20
	}
	var (
		rows *sql.Rows
		err  error
	)
	if strings.TrimSpace(repo) != "" {
		rows, err = s.db.QueryContext(ctx, `
			SELECT `+ciJobCols+` FROM ci_jobs WHERE lower(source_repo)=lower(?) ORDER BY id DESC LIMIT ?
		`, strings.TrimSpace(repo), limit)
	} else {
		rows, err = s.db.QueryContext(ctx, `SELECT `+ciJobCols+` FROM ci_jobs ORDER BY id DESC LIMIT ?`, limit)
	}
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []CIJob
	for rows.Next() {
		j, err := scanCIJob(rows.Scan)
		if err != nil {
			return nil, err
		}
		out = append(out, *j)
	}
	return out, rows.Err()
}

// --- Per-Person CI ACL (NOT per-role) ---

func (s *Store) AllowCIUser(ctx context.Context, userID, displayName, grantedBy string) error {
	userID = strings.TrimSpace(userID)
	if userID == "" {
		return fmt.Errorf("user_id is required")
	}
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO ci_acl (user_id, display_name, granted_by, created_at)
		VALUES (?, ?, ?, ?)
		ON CONFLICT(user_id) DO UPDATE SET display_name=excluded.display_name, granted_by=excluded.granted_by
	`, userID, strings.TrimSpace(displayName), strings.TrimSpace(grantedBy), now)
	return err
}

func (s *Store) RevokeCIUser(ctx context.Context, userID string) (bool, error) {
	res, err := s.db.ExecContext(ctx, `DELETE FROM ci_acl WHERE user_id=?`, strings.TrimSpace(userID))
	if err != nil {
		return false, err
	}
	n, _ := res.RowsAffected()
	return n > 0, nil
}

func (s *Store) IsCIUserAllowed(ctx context.Context, userID string) (bool, error) {
	var one int
	err := s.db.QueryRowContext(ctx, `SELECT 1 FROM ci_acl WHERE user_id=?`, strings.TrimSpace(userID)).Scan(&one)
	if err == sql.ErrNoRows {
		return false, nil
	}
	return err == nil, err
}

func (s *Store) ListCIACL(ctx context.Context) ([]CIACLEntry, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT user_id, display_name, granted_by, created_at FROM ci_acl ORDER BY user_id`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []CIACLEntry
	for rows.Next() {
		var e CIACLEntry
		var ts string
		if err := rows.Scan(&e.UserID, &e.DisplayName, &e.GrantedBy, &ts); err != nil {
			return nil, err
		}
		e.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, e)
	}
	return out, rows.Err()
}

// --- Fluxer <-> Discord Account Links ---

func (s *Store) LinkAccount(ctx context.Context, fluxerID, discordID string) error {
	fluxerID = strings.TrimSpace(fluxerID)
	discordID = strings.TrimSpace(discordID)
	if fluxerID == "" || discordID == "" {
		return fmt.Errorf("fluxer_id and discord_id are required")
	}
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO account_links (fluxer_id, discord_id, created_at)
		VALUES (?, ?, ?)
		ON CONFLICT(fluxer_id) DO UPDATE SET discord_id=excluded.discord_id
	`, fluxerID, discordID, now)
	return err
}

func (s *Store) UnlinkAccount(ctx context.Context, id string) (bool, error) {
	id = strings.TrimSpace(id)
	res, err := s.db.ExecContext(ctx, `DELETE FROM account_links WHERE fluxer_id=? OR discord_id=?`, id, id)
	if err != nil {
		return false, err
	}
	n, _ := res.RowsAffected()
	return n > 0, nil
}

func (s *Store) ResolveDiscordIDFromFluxer(ctx context.Context, fluxerID string) (string, error) {
	var discordID string
	err := s.db.QueryRowContext(ctx, `SELECT discord_id FROM account_links WHERE fluxer_id=?`, strings.TrimSpace(fluxerID)).Scan(&discordID)
	if err == sql.ErrNoRows {
		return "", nil
	}
	return discordID, err
}

func (s *Store) ListAccountLinks(ctx context.Context) ([]AccountLink, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT fluxer_id, discord_id, created_at FROM account_links ORDER BY discord_id`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []AccountLink
	for rows.Next() {
		var l AccountLink
		var ts string
		if err := rows.Scan(&l.FluxerID, &l.DiscordID, &ts); err != nil {
			return nil, err
		}
		l.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, l)
	}
	return out, rows.Err()
}

func (s *Store) importCISnapshotTx(ctx context.Context, tx *sql.Tx, snap *Snapshot) error {
	if snap.CIPipelines != nil {
		if _, err := tx.ExecContext(ctx, `DELETE FROM ci_pipelines`); err != nil {
			return err
		}
		for _, p := range snap.CIPipelines {
			en := 0
			if p.Enabled {
				en = 1
			}
			_, err := tx.ExecContext(ctx, `
				INSERT INTO ci_pipelines (
					name, source_forge, source_repo, event_kind, backend, target_repo,
					workflow, dispatch_mode, default_targets, artifact_host, enabled, created_at
				) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
			`, p.Name, p.SourceForge, p.SourceRepo, p.EventKind, p.Backend, p.TargetRepo,
				p.Workflow, p.DispatchMode, p.DefaultTargets, p.ArtifactHost, en, p.CreatedAt.UTC().Format(time.RFC3339))
			if err != nil {
				return err
			}
		}
	}
	if snap.CIACL != nil {
		if _, err := tx.ExecContext(ctx, `DELETE FROM ci_acl`); err != nil {
			return err
		}
		for _, a := range snap.CIACL {
			_, err := tx.ExecContext(ctx, `
				INSERT INTO ci_acl (user_id, display_name, granted_by, created_at) VALUES (?, ?, ?, ?)
			`, a.UserID, a.DisplayName, a.GrantedBy, a.CreatedAt.UTC().Format(time.RFC3339))
			if err != nil {
				return err
			}
		}
	}
	if snap.AccountLinks != nil {
		if _, err := tx.ExecContext(ctx, `DELETE FROM account_links`); err != nil {
			return err
		}
		for _, l := range snap.AccountLinks {
			_, err := tx.ExecContext(ctx, `
				INSERT INTO account_links (fluxer_id, discord_id, created_at) VALUES (?, ?, ?)
			`, l.FluxerID, l.DiscordID, l.CreatedAt.UTC().Format(time.RFC3339))
			if err != nil {
				return err
			}
		}
	}
	return nil
}
