// SPDX-License-Identifier: GPL-3.0-or-later
package syncer_test

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"
	"time"

	"github.com/scarletnx/wimsy-core/internal/config"
	"github.com/scarletnx/wimsy-core/internal/github"
	"github.com/scarletnx/wimsy-core/internal/store"
	"github.com/scarletnx/wimsy-core/internal/syncer"
)

func TestSyncerMirrorsAndPreservesAuthors(t *testing.T) {
	ctx := context.Background()

	// Mock GitHub API
	ghSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/orgs/scarletnx/repos":
			_ = json.NewEncoder(w).Encode([]github.RepoInfo{{
				Name: "xspe", FullName: "scarletnx/xspe", CloneURL: "https://github.com/scarletnx/xspe.git", DefaultBranch: "main",
			}})
		case "/repos/scarletnx/xspe/issues":
			_ = json.NewEncoder(w).Encode([]github.Issue{{
				Number: 42, Title: "Fix A64 tile", Body: "Details", State: "open",
				HTMLURL: "https://github.com/scarletnx/xspe/issues/42",
				User:    github.User{Login: "dravee"},
				CreatedAt: time.Now().UTC(),
			}})
		case "/repos/scarletnx/xspe/issues/42/comments":
			_ = json.NewEncoder(w).Encode([]github.Comment{{
				ID: 1, Body: "LGTM", User: github.User{Login: "liz"},
				HTMLURL: "https://github.com/scarletnx/xspe/issues/42#issuecomment-1",
				CreatedAt: time.Now().UTC(),
			}})
		default:
			http.NotFound(w, r)
		}
	}))
	defer ghSrv.Close()

	// Mock Forgejo API
	var (
		mu             sync.Mutex
		gotSudoHeaders []string
		mirrorSynced   bool
	)
	fjSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		defer mu.Unlock()
		switch {
		case r.Method == http.MethodGet && r.URL.Path == "/api/v1/orgs/scarletnx":
			w.WriteHeader(200)
		case r.Method == http.MethodGet && r.URL.Path == "/api/v1/repos/scarletnx/xspe":
			w.WriteHeader(200)
		case r.Method == http.MethodPost && r.URL.Path == "/api/v1/repos/scarletnx/xspe/mirror-sync":
			mirrorSynced = true
			w.WriteHeader(200)
		case r.Method == http.MethodGet && r.URL.Path == "/api/v1/users/dravee":
			w.WriteHeader(200)
		case r.Method == http.MethodGet && r.URL.Path == "/api/v1/users/liz":
			w.WriteHeader(404)
		case r.Method == http.MethodPost && r.URL.Path == "/api/v1/repos/scarletnx/xspe/issues":
			gotSudoHeaders = append(gotSudoHeaders, r.Header.Get("Sudo"))
			_ = json.NewEncoder(w).Encode(map[string]any{"number": 7})
		case r.Method == http.MethodPost && r.URL.Path == "/api/v1/repos/scarletnx/xspe/issues/7/comments":
			gotSudoHeaders = append(gotSudoHeaders, r.Header.Get("Sudo"))
			w.WriteHeader(201)
		default:
			http.NotFound(w, r)
		}
	}))
	defer fjSrv.Close()

	st, err := store.Open(":memory:")
	if err != nil {
		t.Fatal(err)
	}
	defer st.Close()

	gh := github.New("tok")
	gh.BaseURL = ghSrv.URL
	sy := syncer.New(gh, st, []config.ForgejoTarget{{
		Name: "accord", BaseURL: fjSrv.URL, Token: "fjtok", TargetOrg: "scarletnx",
	}}, []string{"scarletnx"}, "tok")

	sum := sy.RunOnce(ctx)
	if len(sum.Errors) != 0 || sum.ReposSynced != 1 || sum.IssuesSynced != 1 || !mirrorSynced {
		t.Fatalf("unexpected sync summary: %+v mirrorSynced=%v", sum, mirrorSynced)
	}
	// dravee exists on Forgejo -> Sudo="dravee"; liz does not -> Sudo="" (attribution preserved in body)
	if len(gotSudoHeaders) != 2 || gotSudoHeaders[0] != "dravee" || gotSudoHeaders[1] != "" {
		t.Fatalf("unexpected Sudo headers: %+v", gotSudoHeaders)
	}
}
