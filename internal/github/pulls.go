// SPDX-License-Identifier: GPL-3.0-or-later
package github

import (
	"context"
	"fmt"
	"net/url"
	"time"
)

// What the cards draw of a pull request, an issue and a build: the pull request itself, its commits, the comments and
// reviews on it, and how two commits compare.

type Ref struct {
	SHA string `json:"sha"`
	Ref string `json:"ref"`
}

type Pull struct {
	Number         int        `json:"number"`
	Title          string     `json:"title"`
	State          string     `json:"state"`
	Draft          bool       `json:"draft"`
	Merged         bool       `json:"merged"`
	MergeCommitSHA string     `json:"merge_commit_sha"`
	HTMLURL        string     `json:"html_url"`
	User           User       `json:"user"`
	Head           Ref        `json:"head"`
	Base           Ref        `json:"base"`
	Commits        int        `json:"commits"`
	Comments       int        `json:"comments"`
	ReviewComments int        `json:"review_comments"`
	Labels         []Label    `json:"labels"`
	Assignees      []User     `json:"assignees"`
	Milestone      *Milestone `json:"milestone"`
	ClosedAt       *time.Time `json:"closed_at"`
}

type CommitInfo struct {
	Message   string `json:"message"`
	Committer struct {
		Date time.Time `json:"date"`
	} `json:"committer"`
}

type Commit struct {
	SHA     string     `json:"sha"`
	HTMLURL string     `json:"html_url"`
	Commit  CommitInfo `json:"commit"`
}

type Review struct {
	ID          int64     `json:"id"`
	Body        string    `json:"body"`
	User        User      `json:"user"`
	HTMLURL     string    `json:"html_url"`
	SubmittedAt time.Time `json:"submitted_at"`
}

type Comparison struct {
	MergeBaseCommit Commit   `json:"merge_base_commit"`
	TotalCommits    int      `json:"total_commits"`
	Commits         []Commit `json:"commits"`
}

func (c *Client) GetPull(ctx context.Context, owner, repo string, number int) (*Pull, error) {
	var out Pull
	if err := c.getJSON(ctx, fmt.Sprintf("/repos/%s/%s/pulls/%d", url.PathEscape(owner), url.PathEscape(repo), number), &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// PullCommits is a page (100 a page, the oldest first) of a pull request's commits.
func (c *Client) PullCommits(ctx context.Context, owner, repo string, number, page int) ([]Commit, error) {
	var out []Commit
	path := fmt.Sprintf("/repos/%s/%s/pulls/%d/commits?per_page=100&page=%d", url.PathEscape(owner), url.PathEscape(repo), number, page)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

// IssueComments is a page (100 a page, the oldest first) of an issue's or a pull request's comments.
func (c *Client) IssueComments(ctx context.Context, owner, repo string, number, page int) ([]Comment, error) {
	var out []Comment
	path := fmt.Sprintf("/repos/%s/%s/issues/%d/comments?per_page=100&page=%d", url.PathEscape(owner), url.PathEscape(repo), number, page)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

// ReviewComments is a page (100 a page, the oldest first) of a pull request's review comments.
func (c *Client) ReviewComments(ctx context.Context, owner, repo string, number, page int) ([]Comment, error) {
	var out []Comment
	path := fmt.Sprintf("/repos/%s/%s/pulls/%d/comments?per_page=100&page=%d", url.PathEscape(owner), url.PathEscape(repo), number, page)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

// PullReviews is a pull request's first 100 reviews.
func (c *Client) PullReviews(ctx context.Context, owner, repo string, number int) ([]Review, error) {
	var out []Review
	path := fmt.Sprintf("/repos/%s/%s/pulls/%d/reviews?per_page=100", url.PathEscape(owner), url.PathEscape(repo), number)
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return out, nil
}

// Compare is how head compares with base: their merge base and head's commits since it (250 at most).
func (c *Client) Compare(ctx context.Context, owner, repo, base, head string) (*Comparison, error) {
	var out Comparison
	path := fmt.Sprintf("/repos/%s/%s/compare/%s...%s", url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(base), url.PathEscape(head))
	if err := c.getJSON(ctx, path, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// CommitOf is the commit ref (a sha, a branch or a tag) names.
func (c *Client) CommitOf(ctx context.Context, owner, repo, ref string) (*Commit, error) {
	var out Commit
	if err := c.getJSON(ctx, fmt.Sprintf("/repos/%s/%s/commits/%s", url.PathEscape(owner), url.PathEscape(repo), url.PathEscape(ref)), &out); err != nil {
		return nil, err
	}
	return &out, nil
}
