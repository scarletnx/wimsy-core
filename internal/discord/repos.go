// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"fmt"
	"log"
	"strings"
	"sync"

	"github.com/scarletnx/wimsy-core/internal/store"
)

// DefaultRepo is the repository a bare #N, !nightly and !release are of: configured (WIMSY_DEFAULT_REPO, owner/name)
// when set, else the one repository tracked. With none, reason says why, naming the values.
func DefaultRepo(ctx context.Context, st *store.Store, configured string) (repo *store.Repo, reason string) {
	if configured != "" {
		r, err := st.ResolveRepo(ctx, configured)
		if err != nil {
			return nil, fmt.Sprintf("reading WIMSY_DEFAULT_REPO %s failed: %v", configured, err)
		}
		if r == nil {
			return nil, fmt.Sprintf("WIMSY_DEFAULT_REPO %s is not tracked (/wimsy repo add)", configured)
		}
		return r, ""
	}
	repos, err := st.ListRepos(ctx)
	if err != nil {
		return nil, fmt.Sprintf("listing the tracked repos failed: %v", err)
	}
	switch len(repos) {
	case 0:
		return nil, "no repo is tracked (/wimsy repo add)"
	case 1:
		return &repos[0], ""
	}
	keys := make([]string, len(repos))
	for i, r := range repos {
		keys[i] = r.Key
	}
	return nil, fmt.Sprintf("%d repos are tracked (%s) and WIMSY_DEFAULT_REPO is not set, so a bare #N names none of them",
		len(repos), strings.Join(keys, ", "))
}

// TrackDefaultRepo tracks WIMSY_DEFAULT_REPO when it is set and not tracked yet, as the start of the program does.
func TrackDefaultRepo(ctx context.Context, st *store.Store, configured string) error {
	if configured == "" {
		return nil
	}
	r, err := st.ResolveRepo(ctx, configured)
	if err != nil || r != nil {
		return err
	}
	owner, name, _ := strings.Cut(configured, "/")
	if err := st.UpsertRepo(ctx, owner, name, "", "main"); err != nil {
		return err
	}
	log.Printf("repos: WIMSY_DEFAULT_REPO %s was not tracked: tracked now", configured)
	return nil
}

// saidOnce logs each reason the first time it comes, so that a reason every message meets is said once.
type saidOnce struct {
	mu   sync.Mutex
	said map[string]bool
}

func (o *saidOnce) log(reason string) {
	o.mu.Lock()
	defer o.mu.Unlock()
	if o.said == nil {
		o.said = map[string]bool{}
	}
	if !o.said[reason] {
		o.said[reason] = true
		log.Print(reason)
	}
}
