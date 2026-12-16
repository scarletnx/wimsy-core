// SPDX-License-Identifier: GPL-3.0-or-later
package store

import (
	"context"
	"database/sql"
	"encoding/json"
	"fmt"
	"strings"
	"time"

	_ "modernc.org/sqlite"
)

// Binding kinds for Discord channels.
const (
	BindPRs          = "prs"           // Live open PR cards for repo
	BindIssues       = "issues"        // Live open issue cards for repo
	BindNightly      = "nightly"       // Live nightly + main build cards for repo
	BindEdge         = "edge"          // Live card of repo's edge build (main's rolling prerelease)
	BindAutolink     = "autolink"      // Auto-link #123 / repo#123 mentions (even from bots if allowed)
	BindTracerAuto   = "tracer_auto"   // Auto-ingest log attachments as Tracer reports
	BindIRCBridge    = "irc_bridge"    // Bidirectional IRC bridge (extra = "#irc-channel")
	BindStatusAlerts = "status_alerts" // Post ScarletNX & infra status alerts here
	BindCIBuilds     = "ci_builds"     // Live CI dispatch & build status cards for repo
)

// ValidBindKinds lists all supported channel binding kinds.
var ValidBindKinds = []string{
	BindPRs, BindIssues, BindNightly, BindEdge, BindAutolink, BindTracerAuto, BindIRCBridge, BindStatusAlerts, BindCIBuilds,
}

// DefaultCommands lists all configurable commands with default enabled state.
var DefaultCommands = []string{
	"autolink",
	"nightly",
	"release",
	"cards",
	"tracer",
	"status",
	"sync",
	"irc",
	"ci",
}

type Repo struct {
	Key           string    `json:"key"` // owner/name (lowercase)
	Owner         string    `json:"owner"`
	Name          string    `json:"name"`
	Alias         string    `json:"alias"` // short name like "xspe"
	DefaultBranch string    `json:"default_branch"`
	Enabled       bool      `json:"enabled"`
	CreatedAt     time.Time `json:"created_at"`
}

type ChannelBinding struct {
	ID        int64     `json:"id"`
	ChannelID string    `json:"channel_id"`
	Kind      string    `json:"kind"`
	RepoKey   string    `json:"repo_key"` // optional for tracer_auto/status_alerts/irc_bridge
	Extra     string    `json:"extra"`    // e.g. IRC channel "#scarletnx"
	CreatedAt time.Time `json:"created_at"`
}

type CommandToggle struct {
	Name      string    `json:"name"`
	Enabled   bool      `json:"enabled"`
	UpdatedBy string    `json:"updated_by"`
	UpdatedAt time.Time `json:"updated_at"`
}

type TrackedCard struct {
	ChannelID string    `json:"channel_id"`
	RepoKey   string    `json:"repo_key"`
	Kind      string    `json:"kind"`   // pr, issue, nightly, main_build
	Number    int       `json:"number"` // PR/issue number, or 0 for nightly
	MessageID string    `json:"message_id"`
	StateHash string    `json:"state_hash"`
	UpdatedAt time.Time `json:"updated_at"`
}

type Report struct {
	ID          int64     `json:"id"`
	GameTag     string    `json:"game_tag"`
	Title       string    `json:"title"`
	BuildInfo   string    `json:"build_info"`
	Outcome     string    `json:"outcome"`
	Summary     string    `json:"summary"`
	LogExcerpt  string    `json:"log_excerpt"`
	ChannelID   string    `json:"channel_id"`
	MessageID   string    `json:"message_id"`
	Attachments []string  `json:"attachments"`
	CreatedAt   time.Time `json:"created_at"`
}

type StatusTarget struct {
	ID             int64     `json:"id"`
	Name           string    `json:"name"`
	URL            string    `json:"url"`
	ExpectedStatus int       `json:"expected_status"`
	LastOK         bool      `json:"last_ok"`
	LastCode       int       `json:"last_code"`
	LastLatencyMs  int64     `json:"last_latency_ms"`
	LastError      string    `json:"last_error"`
	CheckedAt      time.Time `json:"checked_at"`
}

type SyncMap struct {
	TargetName   string `json:"target_name"`
	RepoKey      string `json:"repo_key"`
	Kind         string `json:"kind"` // issue or pr
	GitHubNumber int    `json:"github_number"`
	ForgejoIndex int64  `json:"forgejo_index"`
	UpdatedHash  string `json:"updated_hash"`
}

// Snapshot is exported by primary and imported by standby for Active-Standby HA.
type Snapshot struct {
	ExportedAt   time.Time        `json:"exported_at"`
	NodeName     string           `json:"node_name"`
	Repos        []Repo           `json:"repos"`
	Bindings     []ChannelBinding `json:"bindings"`
	Commands     []CommandToggle  `json:"commands"`
	Statuses     []StatusTarget   `json:"statuses"`
	CIPipelines  []CIPipeline     `json:"ci_pipelines,omitempty"`
	CIACL        []CIACLEntry     `json:"ci_acl,omitempty"`
	AccountLinks []AccountLink    `json:"account_links,omitempty"`
}

type Store struct {
	db *sql.DB
}

func Open(path string) (*Store, error) {
	dsn := path
	if path != ":memory:" && !strings.Contains(path, "?") {
		dsn = path + "?_pragma=journal_mode(WAL)&_pragma=busy_timeout(5000)&_pragma=foreign_keys(ON)"
	}
	db, err := sql.Open("sqlite", dsn)
	if err != nil {
		return nil, fmt.Errorf("open sqlite %s: %w", path, err)
	}
	db.SetMaxOpenConns(1) // SQLite serializes writes cleanly
	s := &Store{db: db}
	if err := s.migrate(); err != nil {
		_ = db.Close()
		return nil, err
	}
	return s, nil
}

func (s *Store) Close() error {
	return s.db.Close()
}

func (s *Store) migrate() error {
	const schema = `
CREATE TABLE IF NOT EXISTS repos (
	key TEXT PRIMARY KEY,
	owner TEXT NOT NULL,
	name TEXT NOT NULL,
	alias TEXT NOT NULL,
	default_branch TEXT NOT NULL DEFAULT 'main',
	enabled INTEGER NOT NULL DEFAULT 1,
	created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS channel_bindings (
	id INTEGER PRIMARY KEY AUTOINCREMENT,
	channel_id TEXT NOT NULL,
	kind TEXT NOT NULL,
	repo_key TEXT NOT NULL DEFAULT '',
	extra TEXT NOT NULL DEFAULT '',
	created_at TEXT NOT NULL,
	UNIQUE(channel_id, kind, repo_key, extra)
);

CREATE TABLE IF NOT EXISTS command_toggles (
	name TEXT PRIMARY KEY,
	enabled INTEGER NOT NULL DEFAULT 1,
	updated_by TEXT NOT NULL DEFAULT 'system',
	updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS tracked_cards (
	channel_id TEXT NOT NULL,
	repo_key TEXT NOT NULL,
	kind TEXT NOT NULL,
	number INTEGER NOT NULL,
	message_id TEXT NOT NULL,
	state_hash TEXT NOT NULL,
	updated_at TEXT NOT NULL,
	PRIMARY KEY(channel_id, repo_key, kind, number)
);

CREATE TABLE IF NOT EXISTS link_replies (
	channel_id TEXT NOT NULL,
	message_id TEXT NOT NULL,
	refs TEXT NOT NULL,
	embed_hash TEXT NOT NULL,
	created_at TEXT NOT NULL,
	PRIMARY KEY(channel_id, message_id)
);

CREATE TABLE IF NOT EXISTS reports (
	id INTEGER PRIMARY KEY AUTOINCREMENT,
	game_tag TEXT NOT NULL,
	title TEXT NOT NULL,
	build_info TEXT NOT NULL DEFAULT '',
	outcome TEXT NOT NULL DEFAULT '',
	summary TEXT NOT NULL DEFAULT '',
	log_excerpt TEXT NOT NULL DEFAULT '',
	channel_id TEXT NOT NULL DEFAULT '',
	message_id TEXT NOT NULL DEFAULT '',
	attachments_json TEXT NOT NULL DEFAULT '[]',
	created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS status_targets (
	id INTEGER PRIMARY KEY AUTOINCREMENT,
	name TEXT NOT NULL UNIQUE,
	url TEXT NOT NULL,
	expected_status INTEGER NOT NULL DEFAULT 200,
	last_ok INTEGER NOT NULL DEFAULT 0,
	last_code INTEGER NOT NULL DEFAULT 0,
	last_latency_ms INTEGER NOT NULL DEFAULT 0,
	last_error TEXT NOT NULL DEFAULT '',
	checked_at TEXT NOT NULL DEFAULT ''
);

CREATE TABLE IF NOT EXISTS sync_map (
	target_name TEXT NOT NULL,
	repo_key TEXT NOT NULL,
	kind TEXT NOT NULL,
	github_number INTEGER NOT NULL,
	forgejo_index INTEGER NOT NULL,
	updated_hash TEXT NOT NULL DEFAULT '',
	PRIMARY KEY(target_name, repo_key, kind, github_number)
);

CREATE TABLE IF NOT EXISTS ci_pipelines (
	name TEXT PRIMARY KEY,
	source_forge TEXT NOT NULL DEFAULT 'github',
	source_repo TEXT NOT NULL,
	event_kind TEXT NOT NULL DEFAULT 'pull_request',
	backend TEXT NOT NULL DEFAULT 'github',
	target_repo TEXT NOT NULL,
	workflow TEXT NOT NULL DEFAULT 'dispatch-build.yml',
	dispatch_mode TEXT NOT NULL DEFAULT 'repository_dispatch',
	default_targets TEXT NOT NULL DEFAULT '',
	artifact_host TEXT NOT NULL DEFAULT 'github',
	enabled INTEGER NOT NULL DEFAULT 1,
	created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS ci_jobs (
	id INTEGER PRIMARY KEY AUTOINCREMENT,
	idempotency_key TEXT NOT NULL UNIQUE,
	pipeline_name TEXT NOT NULL DEFAULT '',
	build_id TEXT NOT NULL,
	source_forge TEXT NOT NULL DEFAULT 'github',
	source_repo TEXT NOT NULL,
	ref TEXT NOT NULL,
	branch TEXT NOT NULL DEFAULT '',
	pr_number INTEGER NOT NULL DEFAULT 0,
	pr_title TEXT NOT NULL DEFAULT '',
	backend TEXT NOT NULL DEFAULT 'github',
	target_repo TEXT NOT NULL DEFAULT '',
	targets TEXT NOT NULL DEFAULT '',
	artifact_host TEXT NOT NULL DEFAULT 'github',
	state TEXT NOT NULL DEFAULT 'queued',
	run_id INTEGER NOT NULL DEFAULT 0,
	run_url TEXT NOT NULL DEFAULT '',
	release_url TEXT NOT NULL DEFAULT '',
	triggered_by TEXT NOT NULL DEFAULT '',
	platform TEXT NOT NULL DEFAULT '',
	channel_id TEXT NOT NULL DEFAULT '',
	message_id TEXT NOT NULL DEFAULT '',
	created_at TEXT NOT NULL,
	updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS ci_acl (
	user_id TEXT PRIMARY KEY,
	display_name TEXT NOT NULL DEFAULT '',
	granted_by TEXT NOT NULL DEFAULT '',
	created_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS account_links (
	fluxer_id TEXT PRIMARY KEY,
	discord_id TEXT NOT NULL UNIQUE,
	created_at TEXT NOT NULL
);
`
	if _, err := s.db.Exec(schema); err != nil {
		return fmt.Errorf("migrate schema: %w", err)
	}
	now := time.Now().UTC().Format(time.RFC3339)
	for _, cmd := range DefaultCommands {
		_, err := s.db.Exec(
			`INSERT OR IGNORE INTO command_toggles (name, enabled, updated_by, updated_at) VALUES (?, 1, 'default', ?)`,
			cmd, now,
		)
		if err != nil {
			return fmt.Errorf("seed command toggle %s: %w", cmd, err)
		}
	}
	return nil
}

// --- Repos ---

func (s *Store) UpsertRepo(ctx context.Context, owner, name, alias, defaultBranch string) error {
	owner = strings.TrimSpace(owner)
	name = strings.TrimSpace(name)
	if owner == "" || name == "" {
		return fmt.Errorf("owner and name are required")
	}
	if alias == "" {
		alias = strings.ToLower(name)
	} else {
		alias = strings.ToLower(strings.TrimSpace(alias))
	}
	if defaultBranch == "" {
		defaultBranch = "main"
	}
	key := strings.ToLower(owner + "/" + name)
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO repos (key, owner, name, alias, default_branch, enabled, created_at)
		VALUES (?, ?, ?, ?, ?, 1, ?)
		ON CONFLICT(key) DO UPDATE SET alias=excluded.alias, default_branch=excluded.default_branch, enabled=1
	`, key, owner, name, alias, defaultBranch, now)
	return err
}

func (s *Store) RemoveRepo(ctx context.Context, ownerOrKey string) (bool, error) {
	key := strings.ToLower(strings.TrimSpace(ownerOrKey))
	res, err := s.db.ExecContext(ctx, `DELETE FROM repos WHERE key = ? OR alias = ?`, key, key)
	if err != nil {
		return false, err
	}
	n, _ := res.RowsAffected()
	return n > 0, nil
}

func (s *Store) ListRepos(ctx context.Context) ([]Repo, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT key, owner, name, alias, default_branch, enabled, created_at FROM repos ORDER BY key`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Repo
	for rows.Next() {
		var r Repo
		var enabled int
		var ts string
		if err := rows.Scan(&r.Key, &r.Owner, &r.Name, &r.Alias, &r.DefaultBranch, &enabled, &ts); err != nil {
			return nil, err
		}
		r.Enabled = enabled != 0
		r.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, r)
	}
	return out, rows.Err()
}

func (s *Store) ResolveRepo(ctx context.Context, query string) (*Repo, error) {
	q := strings.ToLower(strings.TrimSpace(query))
	if q == "" {
		return nil, nil
	}
	var r Repo
	var enabled int
	var ts string
	err := s.db.QueryRowContext(ctx,
		`SELECT key, owner, name, alias, default_branch, enabled, created_at FROM repos WHERE enabled=1 AND (key=? OR alias=? OR lower(name)=?) LIMIT 1`,
		q, q, q,
	).Scan(&r.Key, &r.Owner, &r.Name, &r.Alias, &r.DefaultBranch, &enabled, &ts)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	r.Enabled = enabled != 0
	r.CreatedAt, _ = time.Parse(time.RFC3339, ts)
	return &r, nil
}

// --- Channel Bindings ---

func IsValidBindKind(kind string) bool {
	for _, k := range ValidBindKinds {
		if k == kind {
			return true
		}
	}
	return false
}

func (s *Store) AddBinding(ctx context.Context, channelID, kind, repoKey, extra string) error {
	kind = strings.ToLower(strings.TrimSpace(kind))
	if !IsValidBindKind(kind) {
		return fmt.Errorf("invalid binding kind %q (valid: %s)", kind, strings.Join(ValidBindKinds, ", "))
	}
	channelID = strings.TrimSpace(channelID)
	if channelID == "" {
		return fmt.Errorf("channel_id is required")
	}
	repoKey = strings.ToLower(strings.TrimSpace(repoKey))
	extra = strings.TrimSpace(extra)
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT OR IGNORE INTO channel_bindings (channel_id, kind, repo_key, extra, created_at)
		VALUES (?, ?, ?, ?, ?)
	`, channelID, kind, repoKey, extra, now)
	return err
}

func (s *Store) RemoveBinding(ctx context.Context, channelID, kind, repoKey string) (int64, error) {
	kind = strings.ToLower(strings.TrimSpace(kind))
	repoKey = strings.ToLower(strings.TrimSpace(repoKey))
	var (
		res sql.Result
		err error
	)
	if repoKey != "" {
		res, err = s.db.ExecContext(ctx, `DELETE FROM channel_bindings WHERE channel_id=? AND kind=? AND repo_key=?`, channelID, kind, repoKey)
	} else if kind != "" {
		res, err = s.db.ExecContext(ctx, `DELETE FROM channel_bindings WHERE channel_id=? AND kind=?`, channelID, kind)
	} else {
		res, err = s.db.ExecContext(ctx, `DELETE FROM channel_bindings WHERE channel_id=?`, channelID)
	}
	if err != nil {
		return 0, err
	}
	return res.RowsAffected()
}

func (s *Store) ListBindings(ctx context.Context, kind string) ([]ChannelBinding, error) {
	var (
		rows *sql.Rows
		err  error
	)
	if kind != "" {
		rows, err = s.db.QueryContext(ctx, `SELECT id, channel_id, kind, repo_key, extra, created_at FROM channel_bindings WHERE kind=? ORDER BY channel_id, kind, repo_key`, kind)
	} else {
		rows, err = s.db.QueryContext(ctx, `SELECT id, channel_id, kind, repo_key, extra, created_at FROM channel_bindings ORDER BY channel_id, kind, repo_key`)
	}
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []ChannelBinding
	for rows.Next() {
		var b ChannelBinding
		var ts string
		if err := rows.Scan(&b.ID, &b.ChannelID, &b.Kind, &b.RepoKey, &b.Extra, &ts); err != nil {
			return nil, err
		}
		b.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, b)
	}
	return out, rows.Err()
}

// --- Command Toggles ---

func (s *Store) SetCommandEnabled(ctx context.Context, name string, enabled bool, by string) error {
	name = strings.ToLower(strings.TrimSpace(name))
	if name == "" {
		return fmt.Errorf("command name required")
	}
	if by == "" {
		by = "admin"
	}
	val := 0
	if enabled {
		val = 1
	}
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO command_toggles (name, enabled, updated_by, updated_at)
		VALUES (?, ?, ?, ?)
		ON CONFLICT(name) DO UPDATE SET enabled=excluded.enabled, updated_by=excluded.updated_by, updated_at=excluded.updated_at
	`, name, val, by, now)
	return err
}

func (s *Store) IsCommandEnabled(ctx context.Context, name string) (bool, error) {
	var enabled int
	err := s.db.QueryRowContext(ctx, `SELECT enabled FROM command_toggles WHERE name=?`, strings.ToLower(name)).Scan(&enabled)
	if err == sql.ErrNoRows {
		return true, nil // enabled by default unless explicitly disabled
	}
	if err != nil {
		return false, err
	}
	return enabled != 0, nil
}

func (s *Store) ListCommands(ctx context.Context) ([]CommandToggle, error) {
	rows, err := s.db.QueryContext(ctx, `SELECT name, enabled, updated_by, updated_at FROM command_toggles ORDER BY name`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []CommandToggle
	for rows.Next() {
		var c CommandToggle
		var enabled int
		var ts string
		if err := rows.Scan(&c.Name, &enabled, &c.UpdatedBy, &ts); err != nil {
			return nil, err
		}
		c.Enabled = enabled != 0
		c.UpdatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, c)
	}
	return out, rows.Err()
}

// --- Tracked Cards ---

func (s *Store) GetCard(ctx context.Context, channelID, repoKey, kind string, number int) (*TrackedCard, error) {
	var c TrackedCard
	var ts string
	err := s.db.QueryRowContext(ctx, `
		SELECT channel_id, repo_key, kind, number, message_id, state_hash, updated_at
		FROM tracked_cards WHERE channel_id=? AND repo_key=? AND kind=? AND number=?
	`, channelID, repoKey, kind, number).Scan(&c.ChannelID, &c.RepoKey, &c.Kind, &c.Number, &c.MessageID, &c.StateHash, &ts)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	c.UpdatedAt, _ = time.Parse(time.RFC3339, ts)
	return &c, nil
}

func (s *Store) UpsertCard(ctx context.Context, c TrackedCard) error {
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO tracked_cards (channel_id, repo_key, kind, number, message_id, state_hash, updated_at)
		VALUES (?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT(channel_id, repo_key, kind, number) DO UPDATE SET
			message_id=excluded.message_id, state_hash=excluded.state_hash, updated_at=excluded.updated_at
	`, c.ChannelID, c.RepoKey, c.Kind, c.Number, c.MessageID, c.StateHash, now)
	return err
}

func (s *Store) DeleteCard(ctx context.Context, channelID, repoKey, kind string, number int) error {
	_, err := s.db.ExecContext(ctx, `DELETE FROM tracked_cards WHERE channel_id=? AND repo_key=? AND kind=? AND number=?`, channelID, repoKey, kind, number)
	return err
}

func (s *Store) ListCards(ctx context.Context, channelID, repoKey, kind string) ([]TrackedCard, error) {
	rows, err := s.db.QueryContext(ctx, `
		SELECT channel_id, repo_key, kind, number, message_id, state_hash, updated_at
		FROM tracked_cards WHERE channel_id=? AND repo_key=? AND kind=? ORDER BY number
	`, channelID, repoKey, kind)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []TrackedCard
	for rows.Next() {
		var c TrackedCard
		var ts string
		if err := rows.Scan(&c.ChannelID, &c.RepoKey, &c.Kind, &c.Number, &c.MessageID, &c.StateHash, &ts); err != nil {
			return nil, err
		}
		c.UpdatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, c)
	}
	return out, rows.Err()
}

// --- Tracer Reports (no RecompReady) ---

func (s *Store) CreateReport(ctx context.Context, r Report) (int64, error) {
	attJSON, _ := json.Marshal(r.Attachments)
	if len(attJSON) == 0 {
		attJSON = []byte("[]")
	}
	now := time.Now().UTC().Format(time.RFC3339)
	res, err := s.db.ExecContext(ctx, `
		INSERT INTO reports (game_tag, title, build_info, outcome, summary, log_excerpt, channel_id, message_id, attachments_json, created_at)
		VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
	`, r.GameTag, r.Title, r.BuildInfo, r.Outcome, r.Summary, r.LogExcerpt, r.ChannelID, r.MessageID, string(attJSON), now)
	if err != nil {
		return 0, err
	}
	return res.LastInsertId()
}

func (s *Store) GetReport(ctx context.Context, id int64) (*Report, error) {
	var r Report
	var attJSON, ts string
	err := s.db.QueryRowContext(ctx, `
		SELECT id, game_tag, title, build_info, outcome, summary, log_excerpt, channel_id, message_id, attachments_json, created_at
		FROM reports WHERE id=?
	`, id).Scan(&r.ID, &r.GameTag, &r.Title, &r.BuildInfo, &r.Outcome, &r.Summary, &r.LogExcerpt, &r.ChannelID, &r.MessageID, &attJSON, &ts)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	_ = json.Unmarshal([]byte(attJSON), &r.Attachments)
	r.CreatedAt, _ = time.Parse(time.RFC3339, ts)
	return &r, nil
}

func (s *Store) ListReports(ctx context.Context, gameTag string, limit int) ([]Report, error) {
	if limit <= 0 || limit > 200 {
		limit = 50
	}
	var (
		rows *sql.Rows
		err  error
	)
	if gameTag != "" {
		rows, err = s.db.QueryContext(ctx, `
			SELECT id, game_tag, title, build_info, outcome, summary, log_excerpt, channel_id, message_id, attachments_json, created_at
			FROM reports WHERE lower(game_tag)=lower(?) ORDER BY id DESC LIMIT ?
		`, gameTag, limit)
	} else {
		rows, err = s.db.QueryContext(ctx, `
			SELECT id, game_tag, title, build_info, outcome, summary, log_excerpt, channel_id, message_id, attachments_json, created_at
			FROM reports ORDER BY id DESC LIMIT ?
		`, limit)
	}
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Report
	for rows.Next() {
		var r Report
		var attJSON, ts string
		if err := rows.Scan(&r.ID, &r.GameTag, &r.Title, &r.BuildInfo, &r.Outcome, &r.Summary, &r.LogExcerpt, &r.ChannelID, &r.MessageID, &attJSON, &ts); err != nil {
			return nil, err
		}
		_ = json.Unmarshal([]byte(attJSON), &r.Attachments)
		r.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, r)
	}
	return out, rows.Err()
}

func (s *Store) SearchReports(ctx context.Context, query string, limit int) ([]Report, error) {
	if limit <= 0 || limit > 100 {
		limit = 25
	}
	pat := "%" + strings.TrimSpace(query) + "%"
	rows, err := s.db.QueryContext(ctx, `
		SELECT id, game_tag, title, build_info, outcome, summary, log_excerpt, channel_id, message_id, attachments_json, created_at
		FROM reports
		WHERE game_tag LIKE ? OR title LIKE ? OR summary LIKE ? OR build_info LIKE ? OR log_excerpt LIKE ?
		ORDER BY id DESC LIMIT ?
	`, pat, pat, pat, pat, pat, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []Report
	for rows.Next() {
		var r Report
		var attJSON, ts string
		if err := rows.Scan(&r.ID, &r.GameTag, &r.Title, &r.BuildInfo, &r.Outcome, &r.Summary, &r.LogExcerpt, &r.ChannelID, &r.MessageID, &attJSON, &ts); err != nil {
			return nil, err
		}
		_ = json.Unmarshal([]byte(attJSON), &r.Attachments)
		r.CreatedAt, _ = time.Parse(time.RFC3339, ts)
		out = append(out, r)
	}
	return out, rows.Err()
}

// --- Status Targets ---

func (s *Store) UpsertStatusTarget(ctx context.Context, name, url string, expectedStatus int) error {
	name = strings.TrimSpace(name)
	url = strings.TrimSpace(url)
	if name == "" || url == "" {
		return fmt.Errorf("status target name and url are required")
	}
	if expectedStatus <= 0 {
		expectedStatus = 200
	}
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO status_targets (name, url, expected_status)
		VALUES (?, ?, ?)
		ON CONFLICT(name) DO UPDATE SET url=excluded.url, expected_status=excluded.expected_status
	`, name, url, expectedStatus)
	return err
}

func (s *Store) RemoveStatusTarget(ctx context.Context, name string) (bool, error) {
	res, err := s.db.ExecContext(ctx, `DELETE FROM status_targets WHERE name=?`, strings.TrimSpace(name))
	if err != nil {
		return false, err
	}
	n, _ := res.RowsAffected()
	return n > 0, nil
}

func (s *Store) UpdateStatusResult(ctx context.Context, name string, ok bool, code int, latencyMs int64, errMsg string) error {
	val := 0
	if ok {
		val = 1
	}
	now := time.Now().UTC().Format(time.RFC3339)
	_, err := s.db.ExecContext(ctx, `
		UPDATE status_targets SET last_ok=?, last_code=?, last_latency_ms=?, last_error=?, checked_at=?
		WHERE name=?
	`, val, code, latencyMs, errMsg, now, name)
	return err
}

func (s *Store) ListStatusTargets(ctx context.Context) ([]StatusTarget, error) {
	rows, err := s.db.QueryContext(ctx, `
		SELECT id, name, url, expected_status, last_ok, last_code, last_latency_ms, last_error, checked_at
		FROM status_targets ORDER BY name
	`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []StatusTarget
	for rows.Next() {
		var t StatusTarget
		var okInt int
		var ts string
		if err := rows.Scan(&t.ID, &t.Name, &t.URL, &t.ExpectedStatus, &okInt, &t.LastCode, &t.LastLatencyMs, &t.LastError, &ts); err != nil {
			return nil, err
		}
		t.LastOK = okInt != 0
		if ts != "" {
			t.CheckedAt, _ = time.Parse(time.RFC3339, ts)
		}
		out = append(out, t)
	}
	return out, rows.Err()
}

// --- Sync Map (GitHub issue/PR -> Forgejo index) ---

func (s *Store) GetSyncMap(ctx context.Context, targetName, repoKey, kind string, ghNum int) (*SyncMap, error) {
	var m SyncMap
	err := s.db.QueryRowContext(ctx, `
		SELECT target_name, repo_key, kind, github_number, forgejo_index, updated_hash
		FROM sync_map WHERE target_name=? AND repo_key=? AND kind=? AND github_number=?
	`, targetName, repoKey, kind, ghNum).Scan(&m.TargetName, &m.RepoKey, &m.Kind, &m.GitHubNumber, &m.ForgejoIndex, &m.UpdatedHash)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	return &m, nil
}

func (s *Store) UpsertSyncMap(ctx context.Context, m SyncMap) error {
	_, err := s.db.ExecContext(ctx, `
		INSERT INTO sync_map (target_name, repo_key, kind, github_number, forgejo_index, updated_hash)
		VALUES (?, ?, ?, ?, ?, ?)
		ON CONFLICT(target_name, repo_key, kind, github_number) DO UPDATE SET
			forgejo_index=excluded.forgejo_index, updated_hash=excluded.updated_hash
	`, m.TargetName, m.RepoKey, m.Kind, m.GitHubNumber, m.ForgejoIndex, m.UpdatedHash)
	return err
}

// --- HA Snapshot Export/Import ---

func (s *Store) ExportSnapshot(ctx context.Context, nodeName string) (*Snapshot, error) {
	repos, err := s.ListRepos(ctx)
	if err != nil {
		return nil, err
	}
	bindings, err := s.ListBindings(ctx, "")
	if err != nil {
		return nil, err
	}
	cmds, err := s.ListCommands(ctx)
	if err != nil {
		return nil, err
	}
	statuses, err := s.ListStatusTargets(ctx)
	if err != nil {
		return nil, err
	}
	pipelines, err := s.ListCIPipelines(ctx)
	if err != nil {
		return nil, err
	}
	acl, err := s.ListCIACL(ctx)
	if err != nil {
		return nil, err
	}
	links, err := s.ListAccountLinks(ctx)
	if err != nil {
		return nil, err
	}
	return &Snapshot{
		ExportedAt:   time.Now().UTC(),
		NodeName:     nodeName,
		Repos:        repos,
		Bindings:     bindings,
		Commands:     cmds,
		Statuses:     statuses,
		CIPipelines:  pipelines,
		CIACL:        acl,
		AccountLinks: links,
	}, nil
}

func (s *Store) ImportSnapshot(ctx context.Context, snap *Snapshot) error {
	if snap == nil {
		return nil
	}
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	defer func() { _ = tx.Rollback() }()

	if _, err := tx.ExecContext(ctx, `DELETE FROM repos`); err != nil {
		return err
	}
	for _, r := range snap.Repos {
		en := 0
		if r.Enabled {
			en = 1
		}
		_, err := tx.ExecContext(ctx,
			`INSERT INTO repos (key, owner, name, alias, default_branch, enabled, created_at) VALUES (?, ?, ?, ?, ?, ?, ?)`,
			r.Key, r.Owner, r.Name, r.Alias, r.DefaultBranch, en, r.CreatedAt.UTC().Format(time.RFC3339),
		)
		if err != nil {
			return err
		}
	}

	if _, err := tx.ExecContext(ctx, `DELETE FROM channel_bindings`); err != nil {
		return err
	}
	for _, b := range snap.Bindings {
		_, err := tx.ExecContext(ctx,
			`INSERT INTO channel_bindings (channel_id, kind, repo_key, extra, created_at) VALUES (?, ?, ?, ?, ?)`,
			b.ChannelID, b.Kind, b.RepoKey, b.Extra, b.CreatedAt.UTC().Format(time.RFC3339),
		)
		if err != nil {
			return err
		}
	}

	for _, c := range snap.Commands {
		en := 0
		if c.Enabled {
			en = 1
		}
		_, err := tx.ExecContext(ctx, `
			INSERT INTO command_toggles (name, enabled, updated_by, updated_at) VALUES (?, ?, ?, ?)
			ON CONFLICT(name) DO UPDATE SET enabled=excluded.enabled, updated_by=excluded.updated_by, updated_at=excluded.updated_at
		`, c.Name, en, c.UpdatedBy, c.UpdatedAt.UTC().Format(time.RFC3339))
		if err != nil {
			return err
		}
	}

	if _, err := tx.ExecContext(ctx, `DELETE FROM status_targets`); err != nil {
		return err
	}
	for _, st := range snap.Statuses {
		ok := 0
		if st.LastOK {
			ok = 1
		}
		ts := ""
		if !st.CheckedAt.IsZero() {
			ts = st.CheckedAt.UTC().Format(time.RFC3339)
		}
		_, err := tx.ExecContext(ctx, `
			INSERT INTO status_targets (name, url, expected_status, last_ok, last_code, last_latency_ms, last_error, checked_at)
			VALUES (?, ?, ?, ?, ?, ?, ?, ?)
		`, st.Name, st.URL, st.ExpectedStatus, ok, st.LastCode, st.LastLatencyMs, st.LastError, ts)
		if err != nil {
			return err
		}
	}

	if err := s.importCISnapshotTx(ctx, tx, snap); err != nil {
		return err
	}

	return tx.Commit()
}
