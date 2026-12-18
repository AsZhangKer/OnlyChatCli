//go:build mistcraft_nolog

package main

// The release build has no diagnostic writer. Protocol events are unaffected.
func logf(string, string, string, ...any) {}
