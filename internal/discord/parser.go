// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"regexp"
	"strconv"
	"strings"
)

// IssueRef is a parsed issue or PR reference from a Discord message.
type IssueRef struct {
	RepoQuery string // "" for default repo, or "xspe" / "scarletnx/xspe"
	Number    int
}

var (
	// Matches optional "owner/repo" or "repo" followed by "#123", excluding code blocks/URLs.
	refPattern = regexp.MustCompile(`(?i)(^|[\s(])(?:([a-z0-9_.-]+(?:/[a-z0-9_.-]+)?))?#([1-9][0-9]{0,5})\b`)
	// Prefixes that refer to Tracer reports rather than GitHub issues/PRs.
	ignorePrefixPattern = regexp.MustCompile(`(?i)(?:report|reports|tracer)\s+$`)
	codeBlockPattern    = regexp.MustCompile("(?s)```.*?```|`[^`]*`")
)

// ParseIssueRefs extracts up to maxRefs unique GitHub issue/PR references from text.
func ParseIssueRefs(text string, maxRefs int) []IssueRef {
	if maxRefs <= 0 {
		maxRefs = 5
	}
	cleaned := codeBlockPattern.ReplaceAllString(text, " ")
	matches := refPattern.FindAllStringSubmatchIndex(cleaned, -1)
	if len(matches) == 0 {
		return nil
	}
	seen := make(map[string]bool)
	var out []IssueRef
	for _, m := range matches {
		// m[0]:m[1] full match, m[2]:m[3] leading boundary/whitespace, m[4]:m[5] repo, m[6]:m[7] number
		prefixText := cleaned[:m[3]]
		if ignorePrefixPattern.MatchString(prefixText) {
			continue
		}
		repo := ""
		if m[4] >= 0 && m[5] > m[4] {
			repo = strings.ToLower(cleaned[m[4]:m[5]])
			// Ignore C# / F# language mentions
			if repo == "c" || repo == "f" {
				continue
			}
		}
		num, err := strconv.Atoi(cleaned[m[6]:m[7]])
		if err != nil || num <= 0 {
			continue
		}
		key := repo + "#" + strconv.Itoa(num)
		if seen[key] {
			continue
		}
		seen[key] = true
		out = append(out, IssueRef{RepoQuery: repo, Number: num})
		if len(out) >= maxRefs {
			break
		}
	}
	return out
}

// ParseBangCommand parses "!nightly [repo]" or "!release [repo] [#PR]".
func ParseBangCommand(text string) (cmd, repoQuery string, prNum int) {
	fields := strings.Fields(strings.TrimSpace(text))
	if len(fields) == 0 {
		return "", "", 0
	}
	first := strings.ToLower(fields[0])
	if first != "!nightly" && first != "!release" {
		return "", "", 0
	}
	cmd = strings.TrimPrefix(first, "!")
	for _, f := range fields[1:] {
		if strings.HasPrefix(f, "#") {
			if n, err := strconv.Atoi(strings.TrimPrefix(f, "#")); err == nil && n > 0 {
				prNum = n
				continue
			}
		}
		if repoQuery == "" {
			repoQuery = strings.ToLower(f)
		}
	}
	return cmd, repoQuery, prNum
}
