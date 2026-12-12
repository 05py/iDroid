// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// writeMember makes a file of exactly n bytes, with the given first bytes.
func writeMember(t *testing.T, dir, name string, n int64, magic string) {
	t.Helper()
	path := filepath.Join(dir, name)
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	if magic != "" {
		if _, err := f.WriteString(magic); err != nil {
			t.Fatal(err)
		}
	}
	// Sparse: an 8 GB image costs no disk space or write time, and the header
	// bytes above are exactly what verify reads.
	if err := f.Truncate(n); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestAllOK(t *testing.T) {
	dir := t.TempDir()
	ms := firmwares[defaultDevice]
	for _, m := range ms {
		writeMember(t, dir, m.name, m.size, m.magic)
	}
	rs, err := verify(dir, defaultDevice)
	if err != nil {
		t.Fatal(err)
	}
	if len(rs) != len(ms) {
		t.Fatalf("got %d results, want %d", len(rs), len(ms))
	}
	if !allOK(rs) {
		t.Fatalf("expected all ok, got:\n%s", format(rs))
	}
}

func TestShortAndBadMagic(t *testing.T) {
	dir := t.TempDir()
	ms := firmwares[defaultDevice]
	for _, m := range ms {
		writeMember(t, dir, m.name, m.size, m.magic)
	}
	// The System image is one byte short; the cryptex has the wrong magic.
	system := ms[2]
	writeMember(t, dir, system.name, system.size-1, system.magic)
	cryptex := ms[1]
	writeMember(t, dir, cryptex.name, cryptex.size, "AEA0")

	rs, _ := verify(dir, defaultDevice)
	if rs[2].status != "short" || !strings.Contains(rs[2].detail, "want") {
		t.Errorf("short member: %+v", rs[2])
	}
	if rs[1].status != "bad-magic" || !strings.Contains(rs[1].detail, "AEA0") {
		t.Errorf("bad-magic member: %+v", rs[1])
	}
	if allOK(rs) {
		t.Error("expected failures")
	}
}

func TestMissingWithPartial(t *testing.T) {
	dir := t.TempDir()
	ms := firmwares[defaultDevice]
	for _, m := range ms {
		writeMember(t, dir, m.name, m.size, m.magic)
	}
	cryptex := ms[1]
	os.Remove(filepath.Join(dir, cryptex.name))
	os.WriteFile(filepath.Join(dir, cryptex.name+".part"), make([]byte, 12345), 0644)

	rs, _ := verify(dir, defaultDevice)
	if rs[1].status != "missing" {
		t.Errorf("missing member: %+v", rs[1])
	}
	if !strings.Contains(rs[1].detail, "12345") {
		t.Errorf("partial hint: %+v", rs[1])
	}
}

func TestWatchFirmware(t *testing.T) {
	dir := t.TempDir()
	ms := firmwares["Watch7,1"]
	if len(ms) != 2 {
		t.Fatalf("watch has %d members, want 2", len(ms))
	}
	for _, m := range ms {
		writeMember(t, dir, m.name, m.size, m.magic)
	}
	rs, err := verify(dir, "Watch7,1")
	if err != nil {
		t.Fatal(err)
	}
	if len(rs) != 2 || !allOK(rs) {
		t.Fatalf("watch results: %+v", rs)
	}
}

func TestUnknownDevice(t *testing.T) {
	if _, err := verify(t.TempDir(), "Pixel9"); err == nil {
		t.Fatal("expected an error for an unknown device")
	}
}
