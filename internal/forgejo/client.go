// SPDX-License-Identifier: GPL-3.0-or-later
package forgejo

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"time"
)

// Client is a minimal stdlib REST v1 client for Forgejo / Gitea.
type Client struct {
	BaseURL string
	Token   string
	HTTP    *http.Client
}

func New(baseURL, token string) *Client {
	return &Client{
		BaseURL: strings.TrimRight(baseURL, "/"),
		Token:   token,
		HTTP:    &http.Client{Timeout: 30 * time.Second},
	}
}

type Issue struct {
	Index int64  `json:"number"`
	Title string `json:"title"`
	Body  string `json:"body"`
	State string `json:"state"`
}

func (c *Client) doJSON(ctx context.Context, method, path, sudoUser string, body any, dst any) (int, error) {
	var r io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			return 0, err
		}
		r = bytes.NewReader(b)
	}
	req, err := http.NewRequestWithContext(ctx, method, c.BaseURL+"/api/v1"+path, r)
	if err != nil {
		return 0, err
	}
	req.Header.Set("Authorization", "token "+c.Token)
	req.Header.Set("User-Agent", "wimsy-go/2.0")
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if sudoUser != "" {
		req.Header.Set("Sudo", sudoUser)
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return 0, err
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if resp.StatusCode >= 300 {
		return resp.StatusCode, fmt.Errorf("forgejo %s %s: status %d: %s", method, path, resp.StatusCode, strings.TrimSpace(string(raw)))
	}
	if dst != nil && len(raw) > 0 {
		if err := json.Unmarshal(raw, dst); err != nil {
			return resp.StatusCode, err
		}
	}
	return resp.StatusCode, nil
}

// RepoExists checks if owner/repo exists on Forgejo.
func (c *Client) RepoExists(ctx context.Context, owner, repo string) (bool, error) {
	code, err := c.doJSON(ctx, http.MethodGet, fmt.Sprintf("/repos/%s/%s", url.PathEscape(owner), url.PathEscape(repo)), "", nil, nil)
	if code == http.StatusNotFound {
		return false, nil
	}
	return err == nil, err
}

// UserExists checks whether a Forgejo username exists (so Sudo impersonation can preserve authors).
func (c *Client) UserExists(ctx context.Context, username string) bool {
	if username == "" {
		return false
	}
	code, err := c.doJSON(ctx, http.MethodGet, fmt.Sprintf("/users/%s", url.PathEscape(username)), "", nil, nil)
	return err == nil && code == http.StatusOK
}

// EnsureOrg ensures the target organization exists.
func (c *Client) EnsureOrg(ctx context.Context, org string) error {
	code, err := c.doJSON(ctx, http.MethodGet, fmt.Sprintf("/orgs/%s", url.PathEscape(org)), "", nil, nil)
	if err == nil && code == http.StatusOK {
		return nil
	}
	if code != http.StatusNotFound {
		return err
	}
	payload := map[string]any{
		"username":   org,
		"visibility": "private",
	}
	_, err = c.doJSON(ctx, http.MethodPost, "/orgs", "", payload, nil)
	return err
}

// MigrateMirror creates a native Forgejo pull-mirror importing git, issues, PRs, labels, releases, and wiki.
func (c *Client) MigrateMirror(ctx context.Context, cloneAddr, authToken, repoOwner, repoName, description string, private bool) error {
	payload := map[string]any{
		"clone_addr":     cloneAddr,
		"auth_token":     authToken,
		"repo_owner":     repoOwner,
		"repo_name":      repoName,
		"description":    description,
		"mirror":         true,
		"mirror_interval": "10m",
		"private":        private,
		"service":        "github",
		"issues":         true,
		"pull_requests":  true,
		"labels":         true,
		"milestones":     true,
		"releases":       true,
		"wiki":           true,
	}
	_, err := c.doJSON(ctx, http.MethodPost, "/repos/migrate", "", payload, nil)
	return err
}

// TriggerMirrorSync asks Forgejo to immediately pull new Git refs from upstream.
func (c *Client) TriggerMirrorSync(ctx context.Context, owner, repo string) error {
	_, err := c.doJSON(ctx, http.MethodPost, fmt.Sprintf("/repos/%s/%s/mirror-sync", url.PathEscape(owner), url.PathEscape(repo)), "", nil, nil)
	return err
}

// CreateIssue creates an issue on Forgejo, using Sudo if authorUser exists on Forgejo.
func (c *Client) CreateIssue(ctx context.Context, owner, repo, title, body, sudoUser string) (*Issue, error) {
	var out Issue
	payload := map[string]any{"title": title, "body": body}
	_, err := c.doJSON(ctx, http.MethodPost, fmt.Sprintf("/repos/%s/%s/issues", url.PathEscape(owner), url.PathEscape(repo)), sudoUser, payload, &out)
	if err != nil {
		return nil, err
	}
	return &out, nil
}

// UpdateIssue updates an existing Forgejo issue title, body, and state ("open" or "closed").
func (c *Client) UpdateIssue(ctx context.Context, owner, repo string, index int64, title, body, state string) error {
	payload := map[string]any{"title": title, "body": body, "state": state}
	_, err := c.doJSON(ctx, http.MethodPatch, fmt.Sprintf("/repos/%s/%s/issues/%d", url.PathEscape(owner), url.PathEscape(repo), index), "", payload, nil)
	return err
}

// CreateComment adds a comment to a Forgejo issue, using Sudo if authorUser exists.
func (c *Client) CreateComment(ctx context.Context, owner, repo string, index int64, body, sudoUser string) error {
	payload := map[string]any{"body": body}
	_, err := c.doJSON(ctx, http.MethodPost, fmt.Sprintf("/repos/%s/%s/issues/%d/comments", url.PathEscape(owner), url.PathEscape(repo), index), sudoUser, payload, nil)
	return err
}

// WorkflowDispatch triggers a Forgejo Actions workflow_dispatch event on workflowFile at ref.
func (c *Client) WorkflowDispatch(ctx context.Context, owner, repo, workflowFile, ref string, inputs map[string]string) error {
	path := fmt.Sprintf("/repos/%s/%s/actions/workflows/%s/dispatches",
		url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(workflowFile))
	payload := map[string]any{
		"ref":    ref,
		"inputs": inputs,
	}
	_, err := c.doJSON(ctx, http.MethodPost, path, "", payload, nil)
	return err
}

// CreateCommitStatus posts a commit status to Forgejo (state: pending, success, failure, error).
func (c *Client) CreateCommitStatus(ctx context.Context, owner, repo, sha, state, targetURL, description, contextName string) error {
	path := fmt.Sprintf("/repos/%s/%s/statuses/%s", url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(sha))
	payload := map[string]any{
		"state":       state,
		"target_url":  targetURL,
		"description": description,
		"context":     contextName,
	}
	_, err := c.doJSON(ctx, http.MethodPost, path, "", payload, nil)
	return err
}
