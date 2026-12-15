// SPDX-License-Identifier: GPL-3.0-or-later
package discord

import (
	"context"
	"strings"
	"testing"

	"github.com/bwmarrin/discordgo"
	"github.com/scarletnx/wimsy-core/internal/github"
)

func TestFileOf(t *testing.T) {
	for name, want := range map[string]string{
		"xspe-013b1eca9dbf-linux-arm64.tar.gz":  "Linux arm64 .tar.gz",
		"ScarletNX-windows-x86_64.zip":          "Windows x86_64 .zip",
		"ScarletNX-linux-x86_64.AppImage":       "Linux x86_64 .AppImage",
		"ScarletNX-android-universal.apk":       "Android universal .apk",
		"xspe-dd7a7519cf28-dos-i486.zip":        "DOS i486 .zip",
		"ScarletNX-macos-arm64.zip":             "macOS arm64 .zip",
		"SHA256SUMS.txt":                        "",
		"ScarletNX-linux-x86_64.AppImage.zsync": "",
	} {
		f, ok := fileOf(github.ReleaseAsset{Name: name, BrowserDownloadURL: "u"})
		got := ""
		if ok {
			got = f.system + " " + f.arch + " " + f.ext
		}
		if got != want {
			t.Errorf("fileOf(%s) = %q, want %q", name, got, want)
		}
	}
}

const xspeReleases = `[
 {"tag_name":"edge","name":"xspe edge","html_url":"https://g/edge","prerelease":true,"published_at":"2026-12-12T22:25:31Z",
  "assets":[{"name":"xspe-013b-linux-arm64.tar.gz","browser_download_url":"https://g/e1"}]},
 {"tag_name":"nightly-2026-12-13-dd7a751","name":"xspe nightly 2026-12-13 (dd7a751)","html_url":"https://g/n13","prerelease":true,"published_at":"2026-12-13T18:19:36Z",
  "assets":[{"name":"SHA256SUMS.txt","browser_download_url":"https://g/sums"},
            {"name":"xspe-dd7a-linux-x86_64.tar.gz","browser_download_url":"https://g/lx"},
            {"name":"xspe-dd7a-linux-arm64.tar.gz","browser_download_url":"https://g/la"},
            {"name":"xspe-dd7a-android-arm64.zip","browser_download_url":"https://g/aa"}]},
 {"tag_name":"nightly-2026-12-12-aaaaaaa","name":"older","html_url":"https://g/n12","prerelease":true,"published_at":"2026-12-12T18:00:00Z",
  "assets":[{"name":"xspe-aaaa-linux-x86_64.tar.gz","browser_download_url":"https://g/old"}]}
]`

func TestCommandEmbed(t *testing.T) {
	ctx := context.Background()
	b, _, fake := testBot(t, "scarletnx/xspe")
	b.icons.load([]*discordgo.Emoji{{Name: "wimsy_linux", ID: "11"}})
	fake.set("/repos/scarletnx/xspe/releases", xspeReleases)
	fake.set("/repos/scarletnx/xspe/actions/runs", `{"workflow_runs":[{"id":42,"status":"in_progress","html_url":"https://g/run42","run_started_at":"2026-12-15T03:00:00Z"}]}`)

	e := b.CommandEmbed(ctx, "nightly", "", 0)
	if e == nil || e.Title != "xspe nightly 2026-12-13 (dd7a751)" || e.URL != "https://g/n13" {
		t.Fatalf("!nightly: want the newest nightly with downloads, got %+v", e)
	}
	wantDesc := "A nightly is being built: [run 42](https://g/run42), begun 2026-12-15 03:00 UTC.\n" +
		"<:wimsy_linux:11> Linux (.tar.gz): [arm64](https://g/la) · [x86_64](https://g/lx)\n" +
		"Android (.zip): [arm64](https://g/aa)"
	if e.Description != wantDesc {
		t.Fatalf("!nightly description:\n%s\nwant:\n%s", e.Description, wantDesc)
	}

	// No version released (latest answers 404): the newest nightly, said so.
	if e := b.CommandEmbed(ctx, "release", "", 0); e == nil || !strings.HasPrefix(e.Description, "No version is released yet. The newest nightly:\n") {
		t.Fatalf("!release with no version: got %+v", e)
	}
	fake.set("/repos/scarletnx/xspe/releases/latest", `{"tag_name":"v1.0.0","name":"xspe 1.0.0","html_url":"https://g/v1","assets":[]}`)
	if e := b.CommandEmbed(ctx, "release", "", 0); e == nil || e.Title != "xspe 1.0.0" || e.Color != colorOpen || e.Description != "No downloads on it yet." {
		t.Fatalf("!release: got %+v", e)
	}

	// A pull request's builds, and one that has none.
	if e := b.CommandEmbed(ctx, "release", "", 355); e == nil || e.Description != "No builds for #355: a pull request has them while it is open and its last push built." {
		t.Fatalf("!release #355 with none: got %+v", e)
	}
	fake.set("/repos/scarletnx/xspe/releases/tags/pr-355", `{"tag_name":"pr-355","name":"PR #355","html_url":"https://g/pr355","prerelease":true,"assets":[{"name":"xspe-x-ios-arm64.zip","browser_download_url":"https://g/ios"}]}`)
	if e := b.CommandEmbed(ctx, "release", "", 355); e == nil || e.Title != "PR #355" || e.Description != "iOS (.zip): [arm64](https://g/ios)" {
		t.Fatalf("!release #355: got %+v", e)
	}

	// A repo that is not tracked is said so; a scheduled run that ended says nothing.
	if e := b.CommandEmbed(ctx, "nightly", "nope", 0); e == nil || !strings.Contains(e.Description, "is no repository tracked here") {
		t.Fatalf("!nightly nope: got %+v", e)
	}
	fake.set("/repos/scarletnx/xspe/actions/runs", `{"workflow_runs":[{"id":43,"status":"completed"}]}`)
	if e := b.CommandEmbed(ctx, "nightly", "", 0); e == nil || strings.Contains(e.Description, "being built") {
		t.Fatalf("!nightly after the run ended: got %+v", e)
	}
}
