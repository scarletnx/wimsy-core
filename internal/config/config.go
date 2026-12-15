// SPDX-License-Identifier: GPL-3.0-or-later
package config

import (
	"fmt"
	"os"
	"sort"
	"strconv"
	"strings"
	"time"
)

// ForgejoTarget represents one destination Forgejo instance for redundant syncing.
// Format in WIMSY_FORGEJO_TARGETS:
//
//	name|https://accord.dravee.dev|token|target_org;backup|https://backup.example|token2|target_org
type ForgejoTarget struct {
	Name      string
	BaseURL   string
	Token     string
	TargetOrg string
}

// Config holds static deployment & secret settings loaded from environment variables.
// Dynamic operational config (tracked repos, channel bindings, command toggles, status targets)
// lives in SQLite and is edited live via Discord slash commands (/wimsy ...).
type Config struct {
	NodeName   string
	ListenAddr string
	PublicURL  string
	DBPath     string
	DataDir    string

	// Secrets
	DiscordToken   string
	DiscordGuildID string // Optional: register slash commands instantly in one guild
	OwnerID        string // Primary owner user ID (default DraVee: 464275051307335700); always authorized
	AdminRoleIDs   []string
	GitHubToken    string
	ForgejoTargets []ForgejoTarget
	MCPToken       string // Optional bearer token for /mcp
	DefaultRepo    string // owner/name (lowercase) a bare #N, !nightly and !release are of; "" with one repo tracked: that one
	NightlyRepo    string // owner/name whose releases hold the nightlies and the pull requests' builds; "" the default repo

	// CI Dispatch (RFC 0004: GitHub Actions + GitHub Releases defaults, Forgejo/LAN/B2 pluggable)
	CIWebhookSecret       string
	CIDefaultBackend      string // "github" (default), "forgejo", "lan"
	CIDefaultArtifactHost string // "github" (default), "forgejo", "b2"
	CIDefaultWorkflowRepo string // Optional central workflow repo (e.g. scarletnx/ci-workflows); empty = source repo
	CIDefaultWorkflowFile string // Default workflow filename for workflow_dispatch (default dispatch-build.yml)
	CIDefaultRepo         string // Default repository for CI commands (default scarletnx/xspe)

	// Patch-less Native Fluxer Transport (commands + failover when Discord is offline)
	FluxerToken      string
	FluxerAPIBaseURL string // Default https://fluxer.com/api/v1
	FluxerOwnerID    string // Optional Fluxer user ID auto-linked to OwnerID
	FluxerPrefix     string // Prefix for Fluxer text commands (default !wimsy)

	// Active-Standby HA (devola = primary, zero = standby)
	HARole           string // "standalone", "primary", "standby"
	HAPrimaryURL     string
	HASharedSecret   string
	HAPollInterval   time.Duration
	HAFailThreshold  int
	HARecoverConfirm int

	// IRC Bridge (optional; activates when IRCServer is set)
	IRCServer   string // host:port
	IRCTLS      bool
	IRCNick     string
	IRCPassword string
	IRCSASLUser string
	IRCSASLPass string

	// Sync & Monitor intervals
	SyncInterval   time.Duration
	SyncOrgs       []string // GitHub orgs to mirror (e.g. "scarletnx")
	StatusInterval time.Duration
	CardInterval   time.Duration
}

// Load reads Config from environment variables with safe defaults.
func Load() (*Config, error) {
	l := &loader{known: map[string]bool{}}
	hostname, _ := os.Hostname()
	if hostname == "" {
		hostname = "wimsy"
	}

	cfg := &Config{
		NodeName:         l.or("WIMSY_NODE_NAME", hostname),
		ListenAddr:       l.or("WIMSY_LISTEN_ADDR", "127.0.0.1:8080"),
		PublicURL:        strings.TrimRight(l.or("WIMSY_PUBLIC_URL", "http://127.0.0.1:8080"), "/"),
		DBPath:           l.or("WIMSY_DB_PATH", "./wimsy.db"),
		DataDir:          l.or("WIMSY_DATA_DIR", "./data"),
		DiscordToken:          strings.TrimSpace(l.get("WIMSY_DISCORD_TOKEN")),
		DiscordGuildID:        strings.TrimSpace(l.get("WIMSY_DISCORD_GUILD_ID")),
		OwnerID:               l.or("WIMSY_OWNER_ID", "464275051307335700"),
		AdminRoleIDs:          splitCSV(l.get("WIMSY_ADMIN_ROLE_IDS")),
		GitHubToken:           strings.TrimSpace(l.get("WIMSY_GITHUB_TOKEN")),
		MCPToken:              strings.TrimSpace(l.get("WIMSY_MCP_TOKEN")),
		DefaultRepo:           strings.ToLower(strings.TrimSpace(l.get("WIMSY_DEFAULT_REPO"))),
		NightlyRepo:           strings.ToLower(strings.TrimSpace(l.get("WIMSY_NIGHTLY_REPO"))),
		CIWebhookSecret:       strings.TrimSpace(l.get("WIMSY_CI_WEBHOOK_SECRET")),
		CIDefaultBackend:      strings.ToLower(l.or("WIMSY_CI_DEFAULT_BACKEND", "github")),
		CIDefaultArtifactHost: strings.ToLower(l.or("WIMSY_CI_DEFAULT_ARTIFACT_HOST", "github")),
		CIDefaultWorkflowRepo: strings.TrimSpace(l.get("WIMSY_CI_WORKFLOW_REPO")),
		CIDefaultWorkflowFile: l.or("WIMSY_CI_WORKFLOW_FILE", "dispatch-build.yml"),
		CIDefaultRepo:         strings.ToLower(l.or("WIMSY_CI_DEFAULT_REPO", "scarletnx/xspe")),
		FluxerToken:           strings.TrimSpace(l.get("WIMSY_FLUXER_TOKEN")),
		FluxerAPIBaseURL:      strings.TrimRight(l.or("WIMSY_FLUXER_API", "https://fluxer.com/api/v1"), "/"),
		FluxerOwnerID:         strings.TrimSpace(l.get("WIMSY_FLUXER_OWNER_ID")),
		FluxerPrefix:          l.or("WIMSY_FLUXER_PREFIX", "!wimsy"),
		HARole:           strings.ToLower(l.or("WIMSY_HA_ROLE", "standalone")),
		HAPrimaryURL:     strings.TrimRight(strings.TrimSpace(l.get("WIMSY_HA_PRIMARY_URL")), "/"),
		HASharedSecret:   strings.TrimSpace(l.get("WIMSY_HA_SHARED_SECRET")),
		HAPollInterval:   l.dur("WIMSY_HA_POLL_INTERVAL", 10*time.Second),
		HAFailThreshold:  l.int("WIMSY_HA_FAIL_THRESHOLD", 3),
		HARecoverConfirm: l.int("WIMSY_HA_RECOVER_CONFIRM", 3),
		IRCServer:        strings.TrimSpace(l.get("WIMSY_IRC_SERVER")),
		IRCTLS:           l.bool("WIMSY_IRC_TLS", true),
		IRCNick:          l.or("WIMSY_IRC_NICK", "wimsy"),
		IRCPassword:      strings.TrimSpace(l.get("WIMSY_IRC_PASSWORD")),
		IRCSASLUser:      strings.TrimSpace(l.get("WIMSY_IRC_SASL_USER")),
		IRCSASLPass:      strings.TrimSpace(l.get("WIMSY_IRC_SASL_PASS")),
		SyncInterval:     l.dur("WIMSY_SYNC_INTERVAL", 10*time.Minute),
		SyncOrgs:         splitCSV(l.get("WIMSY_SYNC_ORGS")),
		StatusInterval:   l.dur("WIMSY_STATUS_INTERVAL", 60*time.Second),
		CardInterval:     l.dur("WIMSY_CARD_INTERVAL", 5*time.Minute),
	}

	for key, v := range map[string]string{"WIMSY_DEFAULT_REPO": cfg.DefaultRepo, "WIMSY_NIGHTLY_REPO": cfg.NightlyRepo} {
		if v == "" {
			continue
		}
		if parts := strings.Split(v, "/"); len(parts) != 2 || parts[0] == "" || parts[1] == "" {
			return nil, fmt.Errorf("invalid %s %q (want owner/name, e.g. scarletnx/xspe)", key, v)
		}
	}

	forgejo := l.get("WIMSY_FORGEJO_TARGETS")
	if err := l.err(); err != nil {
		return nil, err
	}

	targets, err := ParseForgejoTargets(forgejo)
	if err != nil {
		return nil, err
	}
	cfg.ForgejoTargets = targets

	switch cfg.HARole {
	case "standalone", "primary", "standby":
	default:
		return nil, fmt.Errorf("invalid WIMSY_HA_ROLE %q (want standalone, primary, or standby)", cfg.HARole)
	}
	if cfg.HARole == "standby" && cfg.HAPrimaryURL == "" {
		return nil, fmt.Errorf("WIMSY_HA_PRIMARY_URL is required when WIMSY_HA_ROLE=standby")
	}
	if (cfg.HARole == "primary" || cfg.HARole == "standby") && cfg.HASharedSecret == "" {
		return nil, fmt.Errorf("WIMSY_HA_SHARED_SECRET is required for primary/standby HA mode")
	}
	switch cfg.CIDefaultBackend {
	case "github", "forgejo", "lan":
	default:
		return nil, fmt.Errorf("invalid WIMSY_CI_DEFAULT_BACKEND %q (want github, forgejo, or lan)", cfg.CIDefaultBackend)
	}
	switch cfg.CIDefaultArtifactHost {
	case "github", "forgejo", "b2":
	default:
		return nil, fmt.Errorf("invalid WIMSY_CI_DEFAULT_ARTIFACT_HOST %q (want github, forgejo, or b2)", cfg.CIDefaultArtifactHost)
	}

	return cfg, nil
}

// ParseForgejoTargets parses semicolon-separated "name|url|token|org" entries.
func ParseForgejoTargets(raw string) ([]ForgejoTarget, error) {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return nil, nil
	}
	var out []ForgejoTarget
	for _, entry := range strings.Split(raw, ";") {
		entry = strings.TrimSpace(entry)
		if entry == "" {
			continue
		}
		parts := strings.Split(entry, "|")
		if len(parts) < 3 || len(parts) > 4 {
			return nil, fmt.Errorf("invalid WIMSY_FORGEJO_TARGETS entry %q (expected name|url|token[|org])", entry)
		}
		t := ForgejoTarget{
			Name:    strings.TrimSpace(parts[0]),
			BaseURL: strings.TrimRight(strings.TrimSpace(parts[1]), "/"),
			Token:   strings.TrimSpace(parts[2]),
		}
		if len(parts) == 4 {
			t.TargetOrg = strings.TrimSpace(parts[3])
		}
		if t.Name == "" || t.BaseURL == "" || t.Token == "" {
			return nil, fmt.Errorf("WIMSY_FORGEJO_TARGETS entry %q has empty name, url, or token", entry)
		}
		out = append(out, t)
	}
	return out, nil
}

// loader reads the WIMSY_ keys of the environment, keeping each it knows and each value it refuses: a bad value is
// never quietly replaced by its default.
type loader struct {
	known map[string]bool
	bad   []string
}

func (l *loader) get(key string) string {
	l.known[key] = true
	return os.Getenv(key)
}

func (l *loader) or(key, fallback string) string {
	if v := strings.TrimSpace(l.get(key)); v != "" {
		return v
	}
	return fallback
}

func (l *loader) int(key string, fallback int) int {
	v := strings.TrimSpace(l.get(key))
	if v == "" {
		return fallback
	}
	n, err := strconv.Atoi(v)
	if err != nil || n <= 0 {
		l.bad = append(l.bad, fmt.Sprintf("%s %q is no whole number above 0 (unset, it is %d)", key, v, fallback))
		return fallback
	}
	return n
}

func (l *loader) bool(key string, fallback bool) bool {
	v := strings.TrimSpace(strings.ToLower(l.get(key)))
	switch v {
	case "":
		return fallback
	case "1", "true", "yes", "on":
		return true
	case "0", "false", "no", "off":
		return false
	}
	l.bad = append(l.bad, fmt.Sprintf("%s %q is neither true nor false (unset, it is %v)", key, v, fallback))
	return fallback
}

func (l *loader) dur(key string, fallback time.Duration) time.Duration {
	v := strings.TrimSpace(l.get(key))
	if v == "" {
		return fallback
	}
	d, err := time.ParseDuration(v)
	if err != nil || d <= 0 {
		l.bad = append(l.bad, fmt.Sprintf("%s %q is no duration above 0 such as 30s or 10m (unset, it is %s)", key, v, fallback))
		return fallback
	}
	return d
}

// err names every value refused and every WIMSY_ key of the environment Load does not read (a misspelt key would
// otherwise be a setting quietly not taken).
func (l *loader) err() error {
	bad := append([]string(nil), l.bad...)
	var unknown []string
	for _, kv := range os.Environ() {
		key, _, _ := strings.Cut(kv, "=")
		if strings.HasPrefix(key, "WIMSY_") && !l.known[key] {
			unknown = append(unknown, key)
		}
	}
	if len(unknown) > 0 {
		sort.Strings(unknown)
		bad = append(bad, "unknown key(s) "+strings.Join(unknown, ", "))
	}
	if len(bad) == 0 {
		return nil
	}
	return fmt.Errorf("settings refused: %s", strings.Join(bad, "; "))
}

func splitCSV(raw string) []string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return nil
	}
	var out []string
	for _, s := range strings.Split(raw, ",") {
		s = strings.TrimSpace(s)
		if s != "" {
			out = append(out, s)
		}
	}
	return out
}
