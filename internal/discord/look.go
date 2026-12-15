// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"math"
	"strconv"
	"strings"
	"unicode/utf8"

	"github.com/scarletnx/wimsy-core/internal/github"
)

// How an issue or a pull request reads in a reply and on a card: its state as GitHub words it, in GitHub's colours,
// and its labels as GitHub's pills. Lengths are of letters, as Discord counts them.

// GitHub's colours for a state: open, draft, merged, closed; an issue done, or not planned. grey is also the colour
// of a reply that links several items.
const (
	colorOpen       = 0x1F883D
	colorDraft      = 0x6E7781
	colorMerged     = 0x8250DF
	colorClosed     = 0xCF222E
	colorDone       = 0x8250DF
	colorNotPlanned = 0x6E7781
	colorGrey       = 0x6E7781
)

// itemState is an issue's or a pull request's state as GitHub words it: open, draft, merged, closed; an issue
// closed is done, or not planned.
func itemState(it github.Issue) string {
	if it.IsPR() {
		switch {
		case it.PullRequest.MergedAt != nil:
			return "merged"
		case it.State == "closed":
			return "closed"
		case it.Draft:
			return "draft"
		default:
			return "open"
		}
	}
	switch {
	case it.State == "open":
		return "open"
	case it.StateReason == "completed":
		return "done"
	default:
		return "not planned"
	}
}

func stateColor(state string) int {
	switch state {
	case "open":
		return colorOpen
	case "draft":
		return colorDraft
	case "merged":
		return colorMerged
	case "closed":
		return colorClosed
	case "done":
		return colorDone
	default:
		return colorNotPlanned
	}
}

// settled is a state that no longer changes by itself: merged, closed, done, not planned.
func settled(state string) bool { return state != "open" && state != "draft" }

// rgbToHLS is Python's colorsys.rgb_to_hls.
func rgbToHLS(r, g, b float64) (h, l, s float64) {
	maxc, minc := math.Max(r, math.Max(g, b)), math.Min(r, math.Min(g, b))
	l = (maxc + minc) / 2
	if maxc == minc {
		return 0, l, 0
	}
	rng := maxc - minc
	if l <= 0.5 {
		s = rng / (maxc + minc)
	} else {
		s = rng / (2 - maxc - minc)
	}
	rc, gc, bc := (maxc-r)/rng, (maxc-g)/rng, (maxc-b)/rng
	switch {
	case r == maxc:
		h = bc - gc
	case g == maxc:
		h = 2 + rc - bc
	default:
		h = 4 + gc - rc
	}
	h = math.Mod(h/6, 1)
	if h < 0 {
		h++
	}
	return h, l, s
}

// colorSquare is the coloured square emoji nearest a colour (RRGGBB): a grey by its lightness, a dark orange brown,
// else by hue.
func colorSquare(rrggbb string) string {
	v, err := strconv.ParseUint(rrggbb, 16, 32)
	if err != nil || len(rrggbb) != 6 {
		return ""
	}
	h, l, s := rgbToHLS(float64(v>>16&0xff)/255, float64(v>>8&0xff)/255, float64(v&0xff)/255)
	if l < 0.2 || l > 0.92 || s < 0.2 {
		if l >= 0.5 {
			return "⬜"
		}
		return "⬛"
	}
	h *= 360
	if h >= 10 && h <= 45 && l < 0.3 {
		return "🟫"
	}
	hues := []float64{0, 30, 50, 120, 210, 275}
	squares := []string{"🟥", "🟧", "🟨", "🟩", "🟦", "🟪"}
	best, pick := math.Inf(1), 0
	for i, hue := range hues {
		d := math.Abs(h - hue)
		if 360-d < d {
			d = 360 - d
		}
		if d < best {
			best, pick = d, i
		}
	}
	return squares[pick]
}

// labelChips is every label as GitHub's pill, the square of its colour before its name in code, a space between; ""
// for none.
func labelChips(labels []github.Label) string {
	chips := make([]string, 0, len(labels))
	for _, l := range labels {
		if sq := colorSquare(l.Color); sq != "" {
			chips = append(chips, sq+" `"+l.Name+"`")
		} else {
			chips = append(chips, "`"+l.Name+"`")
		}
	}
	return strings.Join(chips, " ")
}

// escapeMarkdown is text shown as it is in Discord's markdown.
func escapeMarkdown(text string) string {
	var b strings.Builder
	for _, r := range text {
		if strings.ContainsRune("\\`*_[]<>|~", r) {
			b.WriteByte('\\')
		}
		b.WriteRune(r)
	}
	return b.String()
}

// cutLetters is s's first n letters (code points, as Discord counts them).
func cutLetters(s string, n int) string {
	if utf8.RuneCountInString(s) <= n {
		return s
	}
	i := 0
	for pos := range s {
		if i == n {
			return s[:pos]
		}
		i++
	}
	return s
}

// cutLines is text cut to at most n letters by whole lines, the last first; a single line longer than n is cut.
func cutLines(text string, n int) string {
	for utf8.RuneCountInString(text) > n {
		nl := strings.LastIndexByte(text, '\n')
		if nl < 0 {
			return cutLetters(text, n)
		}
		text = text[:nl]
	}
	return text
}
