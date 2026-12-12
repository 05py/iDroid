// SPDX-License-Identifier: GPL-3.0-or-later

// Package fwverify performs a quick preflight check of downloaded firmware
// members: existence, size and the first four magic bytes. It never decrypts
// firmware, fetches keys or reads the whole image, so it is safe to run on a
// phone or a computer before the minutes-long prepare step.
package main

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

// A firmware member the downloader puts in the firmware directory. Names are
// the base names (the downloader keeps only those), sizes are the byte counts
// as downloaded (as in app/.../Device.java), and magic is the expected first
// four bytes. An empty magic means any header is accepted (the device tree's
// DER header is not a fixed four-byte tag).
type member struct {
	name  string
	size  int64
	magic string
}

// A firmware's members. The phone downloads a System image, an OS cryptex and
// a device tree; the watch has no cryptex. Sizes match Device.java, which is
// what the downloader checks with the IPSW's CRC.
var firmwares = map[string][]member{
	"iPhone14,7": {
		{"DeviceTree.d27ap.im4p", 51588, ""},
		{"141-09773-235.dmg.aea", 2415919104, "AEA1"},
		{"141-10327-223.dmg.aea", 8388608000, "AEA1"},
	},
	"Watch7,1": {
		{"DeviceTree.n207sap.im4p", 39628, ""},
		{"141-08453-168.dmg.aea", 5033164800, "AEA1"},
	},
}

// result is one member's verdict.
type result struct {
	name   string
	status string // "ok", "missing", "short", "long", "bad-magic", "unreadable"
	detail string // extra detail (got/want sizes, partial bytes)
}

// verifyMember checks one file. A missing .part beside it is reported as a
// hint, not a failure on its own: a partial download is expected to leave one.
func verifyMember(dir string, m member) result {
	path := filepath.Join(dir, m.name)
	st, err := os.Stat(path)
	if err != nil {
		if os.IsNotExist(err) {
			r := result{name: m.name, status: "missing"}
			if p, e := os.Stat(path + ".part"); e == nil {
				r.detail = fmt.Sprintf("partial: %d/%d bytes downloaded", p.Size(), m.size)
			}
			return r
		}
		return result{name: m.name, status: "unreadable", detail: err.Error()}
	}
	if st.Size() != m.size {
		status := "short"
		if st.Size() > m.size {
			status = "long"
		}
		return result{name: m.name, status: status,
			detail: fmt.Sprintf("got %d bytes, want %d", st.Size(), m.size)}
	}
	if m.magic != "" {
		f, err := os.Open(path)
		if err != nil {
			return result{name: m.name, status: "unreadable", detail: err.Error()}
		}
		buf := make([]byte, len(m.magic))
		_, err = io.ReadFull(f, buf)
		f.Close()
		if err != nil {
			return result{name: m.name, status: "unreadable", detail: err.Error()}
		}
		if string(buf) != m.magic {
			return result{name: m.name, status: "bad-magic",
				detail: fmt.Sprintf("got %q, want %q", buf, m.magic)}
		}
	}
	return result{name: m.name, status: "ok"}
}

// verify checks every member of a device's firmware, in table order.
func verify(dir, device string) ([]result, error) {
	ms, ok := firmwares[device]
	if !ok {
		return nil, fmt.Errorf("no firmware known for %s", device)
	}
	out := make([]result, 0, len(ms))
	for _, m := range ms {
		out = append(out, verifyMember(dir, m))
	}
	return out, nil
}

// allOK reports whether every member passed.
func allOK(rs []result) bool {
	for _, r := range rs {
		if r.status != "ok" {
			return false
		}
	}
	return true
}

// format renders the one-line-per-member report used on stdout.
func format(rs []result) string {
	var b strings.Builder
	for _, r := range rs {
		b.WriteString(r.status)
		b.WriteByte(' ')
		b.WriteString(r.name)
		if r.detail != "" {
			b.WriteString(": ")
			b.WriteString(r.detail)
		}
		b.WriteByte('\n')
	}
	return b.String()
}
