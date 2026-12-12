// SPDX-License-Identifier: GPL-3.0-or-later

// fwverify checks that a firmware download directory has every member at the
// right size with the right header before fwprep spends minutes preparing it.
//
//	fwverify -device MODEL DIR
//
// MODEL is iPhone14,7 (the default) or Watch7,1. DIR is the app's files/
// firmware/ directory (or wherever the members were downloaded). Every member
// gets one line: ok, missing, short, long, bad-magic or unreadable. The exit
// status is 0 when all are ok, 1 otherwise, 2 for a usage error.
package main

import (
	"flag"
	"fmt"
	"os"
)

const defaultDevice = "iPhone14,7"

func main() {
	device := flag.String("device", defaultDevice, "device model (iPhone14,7 or Watch7,1)")
	flag.Usage = func() {
		fmt.Fprintln(os.Stderr, "usage: fwverify [-device MODEL] DIR")
		flag.PrintDefaults()
	}
	flag.Parse()
	if flag.NArg() != 1 {
		flag.Usage()
		os.Exit(2)
	}
	rs, err := verify(flag.Arg(0), *device)
	if err != nil {
		fmt.Fprintln(os.Stderr, "fwverify:", err)
		os.Exit(2)
	}
	fmt.Print(format(rs))
	if !allOK(rs) {
		os.Exit(1)
	}
}
