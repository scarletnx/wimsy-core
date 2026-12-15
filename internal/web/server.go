// SPDX-License-Identifier: GPL-3.0-or-later
package web

import (
	"context"
	"crypto/subtle"
	"encoding/json"
	"fmt"
	"html/template"
	"io"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/scarletnx/wimsy-core/internal/ci"
	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/ha"
	"github.com/scarletnx/wimsy-core/internal/store"
)

// Server serves the ScarletNX status page, Tracer reports UI, HTTP MCP server, CI webhooks, and HA snapshot endpoint.
type Server struct {
	cfg   *config.Config
	store *store.Store
	ha    *ha.Coordinator
	ci    *ci.Service
	mux   *http.ServeMux
}

func New(cfg *config.Config, st *store.Store, coord *ha.Coordinator) *Server {
	s := &Server{
		cfg:   cfg,
		store: st,
		ha:    coord,
		mux:   http.NewServeMux(),
	}
	s.routes()
	return s
}

// SetCI attaches the CI dispatch service for POST /webhooks/ci and MCP CI tools.
func (s *Server) SetCI(svc *ci.Service) { s.ci = svc }

func (s *Server) Handler() http.Handler { return s.mux }

func (s *Server) ListenAndServe(ctx context.Context) error {
	srv := &http.Server{
		Addr:              s.cfg.ListenAddr,
		Handler:           s.mux,
		ReadHeaderTimeout: 10 * time.Second,
		ReadTimeout:       30 * time.Second,
		WriteTimeout:      30 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	go func() {
		<-ctx.Done()
		shutCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		_ = srv.Shutdown(shutCtx)
	}()
	err := srv.ListenAndServe()
	if err == http.ErrServerClosed {
		return nil
	}
	return err
}

func (s *Server) routes() {
	s.mux.HandleFunc("GET /{$}", s.handleStatusPage)
	s.mux.HandleFunc("GET /status", s.handleStatusPage)
	s.mux.HandleFunc("GET /api/status", s.handleStatusAPI)
	s.mux.HandleFunc("GET /reports", s.handleReportsPage)
	s.mux.HandleFunc("GET /reports/{id}", s.handleReportDetail)
	s.mux.HandleFunc("GET /mcp/docs", s.handleMCPDocs)
	s.mux.HandleFunc("POST /mcp", s.handleMCP)
	s.mux.HandleFunc("POST /webhooks/ci", s.handleCIWebhook)
	s.mux.HandleFunc("GET /healthz", s.handleHealthz)
	s.mux.HandleFunc("GET /internal/ha/snapshot", s.handleHASnapshot)
}

func (s *Server) handleCIWebhook(w http.ResponseWriter, r *http.Request) {
	if s.ci == nil {
		http.Error(w, "CI service not enabled", http.StatusNotFound)
		return
	}
	if !s.ha.IsActive() {
		http.Error(w, "node is in standby", http.StatusServiceUnavailable)
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, 2<<20))
	if err != nil {
		http.Error(w, "read error", http.StatusBadRequest)
		return
	}
	sourceForge := "github"
	event := strings.TrimSpace(r.Header.Get("X-GitHub-Event"))
	sig := r.Header.Get("X-Hub-Signature-256")
	if event == "" {
		sourceForge = "forgejo"
		event = strings.TrimSpace(r.Header.Get("X-Forgejo-Event"))
		if event == "" {
			event = strings.TrimSpace(r.Header.Get("X-Gitea-Event"))
		}
		if fSig := r.Header.Get("X-Forgejo-Signature"); fSig != "" {
			sig = fSig
		} else if gSig := r.Header.Get("X-Gitea-Signature"); gSig != "" {
			sig = gSig
		}
	}
	if event == "" {
		http.Error(w, "missing X-GitHub-Event or X-Forgejo-Event header", http.StatusBadRequest)
		return
	}
	if s.cfg.CIWebhookSecret == "" {
		// A webhook may start builds: with no secret to check its signature against, none is taken.
		http.Error(w, "WIMSY_CI_WEBHOOK_SECRET is not set on node "+s.cfg.NodeName+", so webhooks are refused", http.StatusForbidden)
		return
	}
	if !ci.VerifyWebhookSignature(s.cfg.CIWebhookSecret, body, sig) {
		http.Error(w, "invalid webhook signature", http.StatusUnauthorized)
		return
	}
	res, err := s.ci.HandleWebhook(r.Context(), sourceForge, event, body)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(res)
}

func (s *Server) handleHealthz(w http.ResponseWriter, r *http.Request) {
	st := s.ha.State()
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{
		"ok":     true,
		"node":   st.NodeName,
		"role":   st.Role,
		"active": st.Active,
		"time":   time.Now().UTC().Format(time.RFC3339),
	})
}

func (s *Server) handleHASnapshot(w http.ResponseWriter, r *http.Request) {
	if s.cfg.HASharedSecret == "" {
		http.Error(w, "HA not enabled", http.StatusNotFound)
		return
	}
	ts := r.Header.Get("X-Wimsy-HA-Timestamp")
	auth := r.Header.Get("X-Wimsy-HA-Auth")
	tsInt, err := strconv.ParseInt(ts, 10, 64)
	if err != nil {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}
	delta := time.Now().Unix() - tsInt
	if delta < -60 || delta > 60 {
		http.Error(w, "stale timestamp", http.StatusUnauthorized)
		return
	}
	if !ha.VerifySignature(s.cfg.HASharedSecret, []byte("snapshot:"+ts), auth) {
		http.Error(w, "unauthorized", http.StatusUnauthorized)
		return
	}

	snap, err := s.store.ExportSnapshot(r.Context(), s.cfg.NodeName)
	if err != nil {
		http.Error(w, "export failed", http.StatusInternalServerError)
		return
	}
	body, err := json.Marshal(snap)
	if err != nil {
		http.Error(w, "marshal failed", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("X-Wimsy-HA-Sig", ha.SignPayload(s.cfg.HASharedSecret, body))
	_, _ = w.Write(body)
}

func (s *Server) handleStatusAPI(w http.ResponseWriter, r *http.Request) {
	targets, err := s.store.ListStatusTargets(r.Context())
	if err != nil {
		http.Error(w, "db error", http.StatusInternalServerError)
		return
	}
	allOK := true
	for _, t := range targets {
		if !t.LastOK && !t.CheckedAt.IsZero() {
			allOK = false
		}
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{
		"all_ok":  allOK,
		"ha":      s.ha.State(),
		"targets": targets,
	})
}

var statusTmpl = template.Must(template.New("status").Parse(`<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ScarletNX Status — Wimsy</title>
<style>
body{font-family:system-ui,sans-serif;max-width:860px;margin:2rem auto;padding:0 1rem;background:#111;color:#eee}
a{color:#7cc4ff} nav{margin-bottom:1.5rem;display:flex;gap:1rem}
table{width:100%;border-collapse:collapse} th,td{padding:.6rem;border-bottom:1px solid #2a2a2a;text-align:left}
.up{color:#4ade80;font-weight:600} .down{color:#f87171;font-weight:600} .muted{color:#9ca3af;font-size:.9rem}
</style></head><body>
<nav><a href="/status">Status</a><a href="/reports">Tracer Reports</a><a href="/mcp/docs">MCP Docs</a></nav>
<h1>ScarletNX Status</h1>
<p class="muted">Node: <strong>{{.HA.NodeName}}</strong> · Role: <code>{{.HA.Role}}</code> · Active: <code>{{.HA.Active}}</code></p>
<table><thead><tr><th>Service</th><th>State</th><th>HTTP</th><th>Latency</th><th>Checked</th></tr></thead><tbody>
{{range .Targets}}
<tr>
  <td>{{.Name}}</td>
  <td>{{if .LastOK}}<span class="up">UP</span>{{else}}<span class="down">DOWN</span>{{end}}</td>
  <td>{{.LastCode}}</td>
  <td>{{.LastLatencyMs}} ms</td>
  <td class="muted">{{if not .CheckedAt.IsZero}}{{.CheckedAt.Format "2006-01-02 15:04:05 UTC"}}{{else}}pending{{end}}</td>
</tr>
{{else}}
<tr><td colspan="5" class="muted">No endpoints configured yet. Add one in Discord with <code>/wimsy status add</code>.</td></tr>
{{end}}
</tbody></table></body></html>`))

func (s *Server) handleStatusPage(w http.ResponseWriter, r *http.Request) {
	targets, _ := s.store.ListStatusTargets(r.Context())
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	_ = statusTmpl.Execute(w, map[string]any{
		"HA":      s.ha.State(),
		"Targets": targets,
	})
}

var reportsTmpl = template.Must(template.New("reports").Parse(`<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Tracer Reports — Wimsy</title>
<style>
body{font-family:system-ui,sans-serif;max-width:960px;margin:2rem auto;padding:0 1rem;background:#111;color:#eee}
a{color:#7cc4ff} nav{margin-bottom:1.5rem;display:flex;gap:1rem}
table{width:100%;border-collapse:collapse} th,td{padding:.6rem;border-bottom:1px solid #2a2a2a;text-align:left}
.muted{color:#9ca3af;font-size:.9rem}
</style></head><body>
<nav><a href="/status">Status</a><a href="/reports">Tracer Reports</a><a href="/mcp/docs">MCP Docs</a></nav>
<h1>Tracer Reports</h1>
<table><thead><tr><th>ID</th><th>Tag</th><th>Title</th><th>Outcome</th><th>Date</th></tr></thead><tbody>
{{range .Reports}}
<tr>
  <td><a href="/reports/{{.ID}}">#{{.ID}}</a></td>
  <td><code>{{.GameTag}}</code></td>
  <td>{{.Title}}</td>
  <td>{{.Outcome}}</td>
  <td class="muted">{{.CreatedAt.Format "2006-01-02 15:04 UTC"}}</td>
</tr>
{{else}}
<tr><td colspan="5" class="muted">No reports yet.</td></tr>
{{end}}
</tbody></table></body></html>`))

func (s *Server) handleReportsPage(w http.ResponseWriter, r *http.Request) {
	tag := strings.TrimSpace(r.URL.Query().Get("tag"))
	reports, _ := s.store.ListReports(r.Context(), tag, 100)
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	_ = reportsTmpl.Execute(w, map[string]any{"Reports": reports})
}

var reportDetailTmpl = template.Must(template.New("report").Parse(`<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Report #{{.ID}} — Wimsy</title>
<style>
body{font-family:system-ui,sans-serif;max-width:960px;margin:2rem auto;padding:0 1rem;background:#111;color:#eee}
a{color:#7cc4ff} pre{background:#1b1b1b;padding:1rem;overflow:auto;border-radius:6px}
</style></head><body>
<p><a href="/reports">&larr; All reports</a></p>
<h1>Report #{{.ID}}: {{.Title}}</h1>
<p>Tag: <code>{{.GameTag}}</code> · Outcome: <strong>{{.Outcome}}</strong> · Build: <code>{{.BuildInfo}}</code></p>
<p>{{.Summary}}</p>
{{if .LogExcerpt}}<h2>Log Excerpt</h2><pre>{{.LogExcerpt}}</pre>{{end}}
</body></html>`))

func (s *Server) handleReportDetail(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseInt(r.PathValue("id"), 10, 64)
	if err != nil {
		http.Error(w, "invalid report id", http.StatusBadRequest)
		return
	}
	rep, err := s.store.GetReport(r.Context(), id)
	if err != nil || rep == nil {
		http.Error(w, "report not found", http.StatusNotFound)
		return
	}
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	_ = reportDetailTmpl.Execute(w, rep)
}

// --- Built-in HTTP MCP Server (JSON-RPC 2.0) + Docs ---

type rpcRequest struct {
	JSONRPC string          `json:"jsonrpc"`
	ID      any             `json:"id"`
	Method  string          `json:"method"`
	Params  json.RawMessage `json:"params,omitempty"`
}

type rpcResponse struct {
	JSONRPC string `json:"jsonrpc"`
	ID      any    `json:"id"`
	Result  any    `json:"result,omitempty"`
	Error   any    `json:"error,omitempty"`
}

func (s *Server) handleMCP(w http.ResponseWriter, r *http.Request) {
	if s.cfg.MCPToken != "" {
		want := "Bearer " + s.cfg.MCPToken
		got := r.Header.Get("Authorization")
		if subtle.ConstantTimeCompare([]byte(got), []byte(want)) != 1 {
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil {
		http.Error(w, "read error", http.StatusBadRequest)
		return
	}
	var req rpcRequest
	if err := json.Unmarshal(body, &req); err != nil {
		writeRPC(w, rpcResponse{JSONRPC: "2.0", Error: map[string]any{"code": -32700, "message": "parse error"}})
		return
	}

	switch req.Method {
	case "initialize":
		writeRPC(w, rpcResponse{
			JSONRPC: "2.0",
			ID:      req.ID,
			Result: map[string]any{
				"protocolVersion": "2024-11-05",
				"serverInfo":      map[string]string{"name": "wimsy", "version": "2.0.0"},
				"capabilities":    map[string]any{"tools": map[string]any{}},
			},
		})
	case "tools/list":
		writeRPC(w, rpcResponse{
			JSONRPC: "2.0",
			ID:      req.ID,
			Result: map[string]any{
				"tools": []map[string]any{
					{
						"name":        "list_reports",
						"description": "List recent Tracer game reports, optionally filtered by game tag.",
						"inputSchema": map[string]any{
							"type": "object",
							"properties": map[string]any{
								"tag":   map[string]any{"type": "string", "description": "Optional game tag filter"},
								"limit": map[string]any{"type": "integer", "description": "Max reports (default 25)"},
							},
						},
					},
					{
						"name":        "get_report",
						"description": "Fetch full details and log excerpt of one Tracer report by ID.",
						"inputSchema": map[string]any{
							"type":     "object",
							"required": []string{"id"},
							"properties": map[string]any{
								"id": map[string]any{"type": "integer", "description": "Report numeric ID"},
							},
						},
					},
					{
						"name":        "search_reports",
						"description": "Search Tracer reports by keyword across title, summary, build info, and log excerpt.",
						"inputSchema": map[string]any{
							"type":     "object",
							"required": []string{"query"},
							"properties": map[string]any{
								"query": map[string]any{"type": "string"},
								"limit": map[string]any{"type": "integer"},
							},
						},
					},
					{
						"name":        "get_status",
						"description": "Get live ScarletNX infrastructure status checks and HA node state (devola/zero).",
						"inputSchema": map[string]any{"type": "object", "properties": map[string]any{}},
					},
					{
						"name":        "list_repos",
						"description": "List GitHub repositories and Discord channel bindings currently tracked by Wimsy.",
						"inputSchema": map[string]any{"type": "object", "properties": map[string]any{}},
					},
					{
						"name":        "ci_dispatch",
						"description": "Dispatch a CI build via Wimsy (defaults to scarletnx/xspe, GitHub Actions, GitHub Releases; Forgejo/LAN configurable).",
						"inputSchema": map[string]any{
							"type": "object",
							"properties": map[string]any{
								"repo":       map[string]any{"type": "string", "description": "Source repo owner/name (default: channel default or scarletnx/xspe)"},
								"ref":        map[string]any{"type": "string", "description": "Git ref or SHA (default: main)"},
								"build_id":   map[string]any{"type": "string", "description": "pull_request, main, nightly, tag, manual, or test"},
								"targets":    map[string]any{"type": "string", "description": "Optional comma-separated targets"},
								"backend":    map[string]any{"type": "string", "description": "github (default), forgejo, or lan"},
								"channel_id": map[string]any{"type": "string", "description": "Optional channel ID for live card and default repo lookup"},
							},
						},
					},
					{
						"name":        "ci_jobs",
						"description": "List recent CI jobs dispatched by Wimsy.",
						"inputSchema": map[string]any{
							"type": "object",
							"properties": map[string]any{
								"repo":  map[string]any{"type": "string", "description": "Optional owner/name filter"},
								"limit": map[string]any{"type": "integer", "description": "Max jobs (default 20)"},
							},
						},
					},
					{
						"name":        "ci_pipelines",
						"description": "List configured CI dispatch pipelines and per-person ACLs.",
						"inputSchema": map[string]any{"type": "object", "properties": map[string]any{}},
					},
				},
			},
		})
	case "tools/call":
		var p struct {
			Name      string         `json:"name"`
			Arguments map[string]any `json:"arguments"`
		}
		if err := json.Unmarshal(req.Params, &p); err != nil {
			writeRPC(w, rpcResponse{JSONRPC: "2.0", ID: req.ID, Error: map[string]any{"code": -32602, "message": "invalid params"}})
			return
		}
		if mcpChangesState[p.Name] && s.cfg.MCPToken == "" {
			// The bearer check above runs only with a token: without one, anyone who reaches the port could start builds.
			writeRPC(w, rpcResponse{JSONRPC: "2.0", ID: req.ID, Error: map[string]any{"code": -32001, "message": fmt.Sprintf(
				"%s changes state, so it needs WIMSY_MCP_TOKEN set and sent as a bearer token; WIMSY_MCP_TOKEN is not set on node %s",
				p.Name, s.cfg.NodeName)}})
			return
		}
		res, toolErr := s.callMCPTool(r.Context(), p.Name, p.Arguments)
		if toolErr != nil {
			writeRPC(w, rpcResponse{JSONRPC: "2.0", ID: req.ID, Error: map[string]any{"code": -32000, "message": toolErr.Error()}})
			return
		}
		text, _ := json.MarshalIndent(res, "", "  ")
		writeRPC(w, rpcResponse{
			JSONRPC: "2.0",
			ID:      req.ID,
			Result: map[string]any{
				"content": []map[string]any{{"type": "text", "text": string(text)}},
			},
		})
	default:
		writeRPC(w, rpcResponse{JSONRPC: "2.0", ID: req.ID, Error: map[string]any{"code": -32601, "message": "method not found"}})
	}
}

// mcpChangesState names the MCP tools that change state (start builds): refused unless WIMSY_MCP_TOKEN is set, so that
// a caller has sent it.
var mcpChangesState = map[string]bool{"ci_dispatch": true}

func (s *Server) callMCPTool(ctx context.Context, name string, args map[string]any) (any, error) {
	switch name {
	case "list_reports":
		tag, _ := args["tag"].(string)
		limit := intArg(args, "limit", 25)
		return s.store.ListReports(ctx, tag, limit)
	case "get_report":
		id := int64(intArg(args, "id", 0))
		if id <= 0 {
			return nil, fmt.Errorf("id is required")
		}
		rep, err := s.store.GetReport(ctx, id)
		if err != nil {
			return nil, err
		}
		if rep == nil {
			return nil, fmt.Errorf("report #%d not found", id)
		}
		return rep, nil
	case "search_reports":
		q, _ := args["query"].(string)
		if strings.TrimSpace(q) == "" {
			return nil, fmt.Errorf("query is required")
		}
		return s.store.SearchReports(ctx, q, intArg(args, "limit", 25))
	case "get_status":
		targets, err := s.store.ListStatusTargets(ctx)
		if err != nil {
			return nil, err
		}
		return map[string]any{"ha": s.ha.State(), "targets": targets}, nil
	case "list_repos":
		repos, err := s.store.ListRepos(ctx)
		if err != nil {
			return nil, err
		}
		binds, err := s.store.ListBindings(ctx, "")
		if err != nil {
			return nil, err
		}
		return map[string]any{"repos": repos, "bindings": binds}, nil
	case "ci_dispatch":
		if s.ci == nil {
			return nil, fmt.Errorf("CI dispatch service is not enabled")
		}
		repoQ, _ := args["repo"].(string)
		chID, _ := args["channel_id"].(string)
		ref, _ := args["ref"].(string)
		buildID, _ := args["build_id"].(string)
		targetsRaw, _ := args["targets"].(string)
		backend, _ := args["backend"].(string)
		var targets []string
		for _, t := range strings.Split(targetsRaw, ",") {
			if t = strings.TrimSpace(t); t != "" {
				targets = append(targets, t)
			}
		}
		job, created, err := s.ci.Dispatch(ctx, ci.DispatchRequest{
			BuildID:     buildID,
			SourceRepo:  s.ci.ResolveDefaultRepo(ctx, repoQ, chID),
			Ref:         ref,
			Targets:     targets,
			Backend:     backend,
			TriggeredBy: "mcp",
			Platform:    "mcp",
			ChannelID:   chID,
			ForceNew:    true,
		})
		if err != nil {
			return nil, err
		}
		return map[string]any{"created": created, "job": job}, nil
	case "ci_jobs":
		repoQ, _ := args["repo"].(string)
		return s.store.ListCIJobs(ctx, repoQ, intArg(args, "limit", 20))
	case "ci_pipelines":
		pipes, err := s.store.ListCIPipelines(ctx)
		if err != nil {
			return nil, err
		}
		acl, err := s.store.ListCIACL(ctx)
		if err != nil {
			return nil, err
		}
		return map[string]any{"pipelines": pipes, "acl": acl, "owner_id": s.cfg.OwnerID}, nil
	default:
		return nil, fmt.Errorf("unknown tool %q", name)
	}
}

func (s *Server) handleMCPDocs(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	const doc = `<!doctype html><html lang="en"><head><meta charset="utf-8"><title>Wimsy MCP Docs</title>
<style>body{font-family:system-ui,sans-serif;max-width:860px;margin:2rem auto;padding:0 1rem;background:#111;color:#eee}
a{color:#7cc4ff} pre{background:#1b1b1b;padding:1rem;border-radius:6px;overflow:auto}</style></head><body>
<p><a href="/status">Status</a> · <a href="/reports">Tracer Reports</a></p>
<h1>Wimsy HTTP MCP Endpoint</h1>
<p>Endpoint: <code>POST /mcp</code> (JSON-RPC 2.0). If <code>WIMSY_MCP_TOKEN</code> is set, pass <code>Authorization: Bearer &lt;token&gt;</code>.</p>
<h2>Available Tools</h2>
<ul>
  <li><code>list_reports(tag?, limit?)</code> — list recent Tracer reports</li>
  <li><code>get_report(id)</code> — fetch full report and log excerpt</li>
  <li><code>search_reports(query, limit?)</code> — search reports by keyword</li>
  <li><code>get_status()</code> — live ScarletNX status checks and HA node state</li>
  <li><code>list_repos()</code> — tracked GitHub repos and Discord channel bindings</li>
  <li><code>ci_dispatch(repo?, ref?, build_id?, targets?, backend?, channel_id?)</code> — dispatch a CI build (RFC 0004)</li>
  <li><code>ci_jobs(repo?, limit?)</code> — list recent CI jobs and statuses</li>
  <li><code>ci_pipelines()</code> — list configured CI pipelines and per-person ACLs</li>
</ul>
<h2>Quick Test</h2>
<pre>curl -s -X POST http://127.0.0.1:8080/mcp \
  -H 'Content-Type: application/json' \
  -d '{"jsonrpc":"2.0","id":1,"method":"tools/list"}'</pre>
</body></html>`
	_, _ = io.WriteString(w, doc)
}

func writeRPC(w http.ResponseWriter, resp rpcResponse) {
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(resp)
}

func intArg(m map[string]any, key string, fallback int) int {
	if m == nil {
		return fallback
	}
	switch v := m[key].(type) {
	case float64:
		return int(v)
	case int:
		return v
	default:
		return fallback
	}
}
