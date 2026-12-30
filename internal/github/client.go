// SPDX-License-Identifier: GPL-3.0-or-later
package github

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"time"
)

type Client struct {
	BaseURL string
	Token   string
	HTTP    *http.Client

	last answers
}

func New(token string) *Client {
	return &Client{
		BaseURL: "https://api.github.com",
		Token:   token,
		HTTP:    &http.Client{Timeout: 20 * time.Second},
	}
}

type User struct {
	Login     string `json:"login"`
	Email     string `json:"email"`
	HTMLURL   string `json:"html_url"`
	AvatarURL string `json:"avatar_url"`
	Type      string `json:"type"` // "User", "Bot"
}

type Label struct {
	Name  string `json:"name"`
	Color string `json:"color"`
}

type Issue struct {
	Number      int        `json:"number"`
	Title       string     `json:"title"`
	Body        string     `json:"body"`
	State       string     `json:"state"`
	HTMLURL     string     `json:"html_url"`
	User        User       `json:"user"`
	Labels      []Label    `json:"labels"`
	PullRequest *IssuePR   `json:"pull_request,omitempty"`
	Draft       bool       `json:"draft"`
	CreatedAt   time.Time  `json:"created_at"`
	UpdatedAt   time.Time  `json:"updated_at"`
	ClosedAt    *time.Time `json:"closed_at"`
	StateReason string     `json:"state_reason"` // an issue's: completed, not_planned, reopened
	Comments    int        `json:"comments"`
	Assignees   []User     `json:"assignees"`
	Milestone   *Milestone `json:"milestone"`
	IssueType   *IssueType `json:"type"`
}

type Milestone struct {
	Title   string `json:"title"`
	HTMLURL string `json:"html_url"`
}

// IssueType is an issue's type as the organization names it (Bug, Feature...).
type IssueType struct {
	Name string `json:"name"`
}

// IssuePR is the pull_request object the issues API gives a pull request: merged_at is set once it merged.
type IssuePR struct {
	MergedAt *time.Time `json:"merged_at"`
}

func (i Issue) IsPR() bool { return i.PullRequest != nil }

type Comment struct {
	ID        int64     `json:"id"`
	Body      string    `json:"body"`
	User      User      `json:"user"`
	HTMLURL   string    `json:"html_url"`
	CreatedAt time.Time `json:"created_at"`
	UpdatedAt time.Time `json:"updated_at"`
}

type ReleaseAsset struct {
	Name               string    `json:"name"`
	BrowserDownloadURL string    `json:"browser_download_url"`
	Size               int64     `json:"size"`
	UpdatedAt          time.Time `json:"updated_at"`
}

type Release struct {
	TagName     string         `json:"tag_name"`
	Name        string         `json:"name"`
	HTMLURL     string         `json:"html_url"`
	Prerelease  bool           `json:"prerelease"`
	Draft       bool           `json:"draft"`
	PublishedAt time.Time      `json:"published_at"`
	Assets      []ReleaseAsset `json:"assets"`
}

type RepoInfo struct {
	Name          string `json:"name"`
	FullName      string `json:"full_name"`
	Description   string `json:"description"`
	CloneURL      string `json:"clone_url"`
	Private       bool   `json:"private"`
	Archived      bool   `json:"archived"`
	DefaultBranch string `json:"default_branch"`
}

func (c *Client) doJSON(ctx context.Context, method, path string, body any, dst any) (int, error) {
	var r io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			return 0, err
		}
		r = bytes.NewReader(b)
	}
	if err := c.last.limited(time.Now()); err != nil {
		return 0, err
	}
	req, err := http.NewRequestWithContext(ctx, method, c.BaseURL+path, r)
	if err != nil {
		return 0, err
	}
	var had *kept
	if method == http.MethodGet {
		if had = c.last.get(path); had != nil {
			req.Header.Set("If-None-Match", had.etag)
		}
	}
	req.Header.Set("Accept", "application/vnd.github+json")
	req.Header.Set("User-Agent", "wimsy-go/2.0")
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if c.Token != "" {
		req.Header.Set("Authorization", "Bearer "+c.Token)
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return 0, err
	}
	defer resp.Body.Close()
	if had != nil && resp.StatusCode == http.StatusNotModified {
		if dst == nil {
			return resp.StatusCode, nil
		}
		return resp.StatusCode, json.Unmarshal(had.body, dst)
	}
	if err := c.last.refused(resp, time.Now()); err != nil {
		return resp.StatusCode, err
	}
	if resp.StatusCode >= 300 {
		raw, _ := io.ReadAll(io.LimitReader(resp.Body, 1024))
		return resp.StatusCode, &StatusError{Method: method, Path: path, Code: resp.StatusCode, Body: strings.TrimSpace(string(raw))}
	}
	if etag := resp.Header.Get("ETag"); etag != "" && method == http.MethodGet && dst != nil {
		answer, err := io.ReadAll(resp.Body)
		if err != nil {
			return resp.StatusCode, err
		}
		if err := json.Unmarshal(answer, dst); err != nil {
			return resp.StatusCode, err
		}
		c.last.put(&kept{path: path, etag: etag, body: answer})
		return resp.StatusCode, nil
	}
	if dst != nil && resp.StatusCode != http.StatusNoContent {
		if err := json.NewDecoder(resp.Body).Decode(dst); err != nil && err != io.EOF {
			return resp.StatusCode, err
		}
	}
	return resp.StatusCode, nil
}

// StatusError is GitHub's answer when it is not a success.
type StatusError struct {
	Method, Path string
	Code         int
	Body         string
}

func (e *StatusError) Error() string {
	return fmt.Sprintf("github %s %s: status %d: %s", e.Method, e.Path, e.Code, e.Body)
}

// IsNotFound reports whether GitHub answered 404: it has no such thing.
func IsNotFound(err error) bool {
	var se *StatusError
	return errors.As(err, &se) && se.Code == http.StatusNotFound
}

func (c *Client) getJSON(ctx context.Context, path string, dst any) error {
	_, err := c.doJSON(ctx, http.MethodGet, path, nil, dst)
	return err
}

func (c *Client) GetIssue(ctx context.Context, owner, repo string, number int) (*Issue, error) {
	var out Issue
	path := fmt.Sprintf("/repos/%s/%s/issues/%d", url.PathEscape(owner), url.PathEscape(repo), number)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

func (c *Client) ListIssues(ctx context.Context, owner, repo, state string, perPage int) ([]Issue, error) {
	if state == "" {
		state = "open"
	}
	if perPage <= 0 || perPage > 100 {
		perPage = 100
	}
	var out []Issue
	path := fmt.Sprintf("/repos/%s/%s/issues?state=%s&sort=updated&direction=desc&per_page=%d",
		url.PathEscape(owner), url.PathEscape(repo), url.QueryEscape(state), perPage)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

// ListAllIssues lists a repository's issues and pull requests in state, the most recently updated first, a page of
// 100 at a time up to most of them; only those updated since then, unless since is zero. complete is false when most
// cut the list short, so the caller does not take an item it did not see as closed.
func (c *Client) ListAllIssues(ctx context.Context, owner, repo, state string, since time.Time, most int) (out []Issue, complete bool, err error) {
	if state == "" {
		state = "open"
	}
	after := ""
	if !since.IsZero() {
		after = "&since=" + url.QueryEscape(since.UTC().Format(time.RFC3339))
	}
	for page := 1; len(out) < most; page++ {
		var batch []Issue
		path := fmt.Sprintf("/repos/%s/%s/issues?state=%s&sort=updated&direction=desc%s&per_page=100&page=%d",
			url.PathEscape(owner), url.PathEscape(repo), url.QueryEscape(state), after, page)
		if err := c.getJSON(ctx, path, &batch); err != nil {
			return nil, false, err
		}
		out = append(out, batch...)
		if len(batch) < 100 {
			return out, true, nil
		}
	}
	return out, false, nil
}

func (c *Client) ListIssueComments(ctx context.Context, owner, repo string, number int) ([]Comment, error) {
	var out []Comment
	path := fmt.Sprintf("/repos/%s/%s/issues/%d/comments?per_page=100",
		url.PathEscape(owner), url.PathEscape(repo), number)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

func (c *Client) ListReleases(ctx context.Context, owner, repo string, limit int) ([]Release, error) {
	if limit <= 0 || limit > 30 {
		limit = 10
	}
	var out []Release
	path := fmt.Sprintf("/repos/%s/%s/releases?per_page=%d",
		url.PathEscape(owner), url.PathEscape(repo), limit)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

// ReleaseByTag is repo's release tagged tag; nil, nil when GitHub has none.
func (c *Client) ReleaseByTag(ctx context.Context, owner, repo, tag string) (*Release, error) {
	return c.release(ctx, fmt.Sprintf("/repos/%s/%s/releases/tags/%s", url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(tag)))
}

// LatestRelease is repo's latest release (a published one that is no prerelease); nil, nil when GitHub has none.
func (c *Client) LatestRelease(ctx context.Context, owner, repo string) (*Release, error) {
	return c.release(ctx, fmt.Sprintf("/repos/%s/%s/releases/latest", url.PathEscape(owner), url.PathEscape(repo)))
}

func (c *Client) release(ctx context.Context, path string) (*Release, error) {
	var out Release
	if err := c.getJSON(ctx, path, &out); err != nil {
		if IsNotFound(err) {
			return nil, nil
		}
		return nil, err
	}
	return &out, nil
}

// WorkflowRun is a run of a GitHub Actions workflow.
type WorkflowRun struct {
	ID           int64     `json:"id"`
	Name         string    `json:"name"`
	Status       string    `json:"status"`     // queued, in_progress, completed...
	Conclusion   string    `json:"conclusion"` // success, failure...
	HTMLURL      string    `json:"html_url"`
	HeadSHA      string    `json:"head_sha"`
	Event        string    `json:"event"`
	CreatedAt    time.Time `json:"created_at"`
	RunStartedAt time.Time `json:"run_started_at"`
}

// NewestRun is the newest run of repo's workflows for event on branch; nil, nil when there is none.
func (c *Client) NewestRun(ctx context.Context, owner, repo, event, branch string) (*WorkflowRun, error) {
	var out struct {
		WorkflowRuns []WorkflowRun `json:"workflow_runs"`
	}
	path := fmt.Sprintf("/repos/%s/%s/actions/runs?event=%s&branch=%s&per_page=1",
		url.PathEscape(owner), url.PathEscape(repo), url.QueryEscape(event), url.QueryEscape(branch))
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	if len(out.WorkflowRuns) == 0 {
		return nil, nil
	}
	return &out.WorkflowRuns[0], nil
}

func (c *Client) ListOrgRepos(ctx context.Context, org string) ([]RepoInfo, error) {
	var all []RepoInfo
	for page := 1; page <= 10; page++ {
		var batch []RepoInfo
		path := fmt.Sprintf("/orgs/%s/repos?type=all&per_page=100&page=%d", url.PathEscape(org), page)
		if err := c.getJSON(ctx, path, &batch); err != nil {
			return nil, err
		}
		all = append(all, batch...)
		if len(batch) < 100 {
			break
		}
	}
	return all, nil
}

// RepositoryDispatch triggers a GitHub Actions repository_dispatch event (Eden-CI compatible).
func (c *Client) RepositoryDispatch(ctx context.Context, owner, repo, eventType string, clientPayload any) error {
	path := fmt.Sprintf("/repos/%s/%s/dispatches", url.PathEscape(owner), url.PathEscape(repo))
	body := map[string]any{
		"event_type":     eventType,
		"client_payload": clientPayload,
	}
	_, err := c.doJSON(ctx, http.MethodPost, path, body, nil)
	return err
}

// WorkflowDispatch triggers a GitHub Actions workflow_dispatch event on workflowFile at ref.
func (c *Client) WorkflowDispatch(ctx context.Context, owner, repo, workflowFile, ref string, inputs map[string]string) error {
	path := fmt.Sprintf("/repos/%s/%s/actions/workflows/%s/dispatches",
		url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(workflowFile))
	body := map[string]any{
		"ref":    ref,
		"inputs": inputs,
	}
	_, err := c.doJSON(ctx, http.MethodPost, path, body, nil)
	return err
}

// CancelWorkflowRun requests cancellation of an in-flight GitHub Actions workflow run.
func (c *Client) CancelWorkflowRun(ctx context.Context, owner, repo string, runID int64) error {
	path := fmt.Sprintf("/repos/%s/%s/actions/runs/%d/cancel", url.PathEscape(owner), url.PathEscape(repo), runID)
	_, err := c.doJSON(ctx, http.MethodPost, path, nil, nil)
	return err
}

// CreateCommitStatus posts a commit status to GitHub (state: pending, success, failure, error).
func (c *Client) CreateCommitStatus(ctx context.Context, owner, repo, sha, state, targetURL, description, contextName string) error {
	path := fmt.Sprintf("/repos/%s/%s/statuses/%s", url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(sha))
	body := map[string]any{
		"state":       state,
		"target_url":  targetURL,
		"description": description,
		"context":     contextName,
	}
	_, err := c.doJSON(ctx, http.MethodPost, path, body, nil)
	return err
}
