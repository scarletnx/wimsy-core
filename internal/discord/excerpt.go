// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"regexp"
	"strings"
	"unicode/utf8"
)

var (
	htmlComment = regexp.MustCompile(`(?s)<!--.*?-->`)
	mdImage     = regexp.MustCompile(`!\[[^\]]*\]\([^)]*\)`)
	htmlImage   = regexp.MustCompile(`(?i)<img\b[^>]*>`)
	htmlDetails = regexp.MustCompile(`(?is)<details>.*?</details>`)
	blankLines  = regexp.MustCompile(`\n{3,}`)
)

// excerpt is a comment or a description as a card quotes it: no hidden comments, an image as [image], <details> as
// [details], at most most letters cut by a word (and "..."), a code fence it opened closed, each line after "> ".
func excerpt(text string, most int) string {
	t := htmlComment.ReplaceAllString(text, "")
	t = mdImage.ReplaceAllString(t, "[image]")
	t = htmlImage.ReplaceAllString(t, "[image]")
	t = htmlDetails.ReplaceAllString(t, "[details]")
	t = strings.ReplaceAll(t, "\r", "")
	t = blankLines.ReplaceAllString(t, "\n\n")
	t = strings.TrimSpace(t)
	if utf8.RuneCountInString(t) > most {
		t = cutLetters(t, most)
		if sp := strings.LastIndexByte(t, ' '); sp > 0 {
			t = t[:sp]
		}
		t = strings.TrimRight(t, " \t\n") + "..."
	}
	if strings.Count(t, "```")%2 == 1 {
		t += "\n```"
	}
	if t == "" {
		return ""
	}
	lines := strings.Split(t, "\n")
	for i, l := range lines {
		if l == "" {
			lines[i] = ">"
		} else {
			lines[i] = "> " + l
		}
	}
	return strings.Join(lines, "\n")
}
