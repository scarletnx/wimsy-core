// SPDX-License-Identifier: GPL-3.0-or-later
package config

import (
	"bufio"
	"os"
	"strings"
	"testing"
	"time"
)

// clearWimsy unsets every WIMSY_ key for the test, so the machine's environment plays no part.
func clearWimsy(t *testing.T) {
	t.Helper()
	for _, kv := range os.Environ() {
		if key, _, _ := strings.Cut(kv, "="); strings.HasPrefix(key, "WIMSY_") {
			t.Setenv(key, "")
			os.Unsetenv(key)
		}
	}
}

func TestLoadRefusesBadValuesNamingThem(t *testing.T) {
	clearWimsy(t)
	t.Setenv("WIMSY_SYNC_INTERVAL", "10 minutes")
	t.Setenv("WIMSY_HA_FAIL_THRESHOLD", "-1")
	t.Setenv("WIMSY_IRC_TLS", "maybe")
	t.Setenv("WIMSY_MCP_TOKN", "x")
	_, err := Load()
	if err == nil {
		t.Fatal("bad values taken")
	}
	for _, want := range []string{
		`WIMSY_SYNC_INTERVAL "10 minutes" is no duration above 0 such as 30s or 10m (unset, it is 10m0s)`,
		`WIMSY_HA_FAIL_THRESHOLD "-1" is no whole number above 0 (unset, it is 3)`,
		`WIMSY_IRC_TLS "maybe" is neither true nor false (unset, it is true)`,
		`unknown key(s) WIMSY_MCP_TOKN`,
	} {
		if !strings.Contains(err.Error(), want) {
			t.Errorf("error lacks %q:\n%v", want, err)
		}
	}
}

func TestLoadGoodValues(t *testing.T) {
	clearWimsy(t)
	t.Setenv("WIMSY_SYNC_INTERVAL", "5m")
	t.Setenv("WIMSY_IRC_TLS", "off")
	t.Setenv("WIMSY_DEFAULT_REPO", "ScarletNX/xspe")
	cfg, err := Load()
	if err != nil {
		t.Fatal(err)
	}
	if cfg.SyncInterval != 5*time.Minute || cfg.IRCTLS || cfg.DefaultRepo != "scarletnx/xspe" || cfg.CardInterval != 5*time.Minute {
		t.Fatalf("got %+v", cfg)
	}
	t.Setenv("WIMSY_DEFAULT_REPO", "xspe")
	if _, err := Load(); err == nil || !strings.Contains(err.Error(), `invalid WIMSY_DEFAULT_REPO "xspe"`) {
		t.Fatalf("a default repo with no owner: %v", err)
	}
}

// Every key the env example sets is one Load reads.
func TestEnvExampleKeysAreKnown(t *testing.T) {
	clearWimsy(t)
	f, err := os.Open("../../deploy/wimsy.env.example")
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	n := 0
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		if key, _, ok := strings.Cut(line, "="); ok && strings.HasPrefix(key, "WIMSY_") {
			t.Setenv(key, "")
			n++
		}
	}
	if _, err := Load(); err != nil && strings.Contains(err.Error(), "unknown key") {
		t.Fatalf("the env example sets keys Load does not read (%d keys): %v", n, err)
	}
}
