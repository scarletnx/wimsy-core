// SPDX-License-Identifier: GPL-3.0-or-later
package github

import (
	"container/list"
	"errors"
	"fmt"
	"log"
	"net/http"
	"strconv"
	"sync"
	"time"
)

// GitHub counts an account's requests, 5,000 an hour over all its tokens. Two things keep this client within them: a GET
// is asked again with the ETag of its last answer, and the 304 that says nothing changed is not counted; once GitHub
// refuses a request because they are used up, none is sent until the time it names.

// keptMost is the most bytes of answers kept for the next conditional request, the longest unused dropped first.
const keptMost = 32 << 20

// LimitError is a request that was refused, or not sent, because the account's requests are used up until Until.
type LimitError struct{ Until time.Time }

func (e *LimitError) Error() string {
	return fmt.Sprintf("GitHub takes no request of this account until %s: its limit is used up", e.Until.UTC().Format("15:04:05 UTC"))
}

// IsLimit reports whether err is GitHub's limit: every other request fails the same way until it passes.
func IsLimit(err error) bool {
	var le *LimitError
	return errors.As(err, &le)
}

// kept is the last answer to a GET, by its path.
type kept struct {
	path, etag string
	body       []byte
}

// answers keeps the last answers, and the time before which no request is sent.
type answers struct {
	mu     sync.Mutex
	byPath map[string]*list.Element
	order  list.List // the last used first
	size   int
	until  time.Time
}

func (a *answers) get(path string) *kept {
	a.mu.Lock()
	defer a.mu.Unlock()
	e := a.byPath[path]
	if e == nil {
		return nil
	}
	a.order.MoveToFront(e)
	return e.Value.(*kept)
}

func (a *answers) put(k *kept) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.byPath == nil {
		a.byPath = map[string]*list.Element{}
	}
	if e := a.byPath[k.path]; e != nil {
		a.drop(e)
	}
	a.byPath[k.path] = a.order.PushFront(k)
	a.size += len(k.body)
	for a.size > keptMost {
		a.drop(a.order.Back())
	}
}

func (a *answers) drop(e *list.Element) {
	k := a.order.Remove(e).(*kept)
	delete(a.byPath, k.path)
	a.size -= len(k.body)
}

// limited is the LimitError of a request that would go out at now, nil when it may.
func (a *answers) limited(now time.Time) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	if now.Before(a.until) {
		return &LimitError{Until: a.until}
	}
	return nil
}

// refused reads a refusal: the LimitError it is when GitHub names a time to wait for, kept so that no request is sent
// before; nil when it is another refusal.
func (a *answers) refused(resp *http.Response, now time.Time) error {
	if resp.StatusCode != http.StatusForbidden && resp.StatusCode != http.StatusTooManyRequests {
		return nil
	}
	var until time.Time
	if s, err := strconv.Atoi(resp.Header.Get("Retry-After")); err == nil && s >= 0 {
		until = now.Add(time.Duration(s) * time.Second)
	} else if resp.Header.Get("X-RateLimit-Remaining") == "0" {
		if at, err := strconv.ParseInt(resp.Header.Get("X-RateLimit-Reset"), 10, 64); err == nil {
			until = time.Unix(at, 0).Add(time.Second)
		}
	}
	if until.IsZero() {
		return nil
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	if until.After(a.until) {
		a.until = until
		log.Printf("github: %v; no request is sent before", &LimitError{Until: until})
	}
	return &LimitError{Until: until}
}
