// SPDX-License-Identifier: GPL-3.0-or-later
package github

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strconv"
	"testing"
	"time"
)

// ListAllIssues reads every page; one cut short by most says it is not complete.
func TestListAllIssuesPages(t *testing.T) {
	const total = 230
	var pages []string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		page, _ := strconv.Atoi(r.URL.Query().Get("page"))
		pages = append(pages, r.URL.Query().Get("page"))
		var out []Issue
		for n := (page-1)*100 + 1; n <= total && n <= page*100; n++ {
			out = append(out, Issue{Number: n, State: "open"})
		}
		_ = json.NewEncoder(w).Encode(out)
	}))
	defer srv.Close()
	c := New("")
	c.BaseURL = srv.URL

	all, complete, err := c.ListAllIssues(context.Background(), "o", "r", "open", time.Time{}, 1000)
	if err != nil || !complete || len(all) != total || len(pages) != 3 {
		t.Fatalf("whole list: got %d items, complete=%v, pages %v, err=%v", len(all), complete, pages, err)
	}

	pages = nil
	cut, complete, err := c.ListAllIssues(context.Background(), "o", "r", "open", time.Time{}, 150)
	if err != nil || complete || len(cut) != 200 || len(pages) != 2 {
		t.Fatalf("cut list: got %d items, complete=%v, pages %v, err=%v", len(cut), complete, pages, err)
	}
}
