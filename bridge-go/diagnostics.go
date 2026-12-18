//go:build !mistcraft_nolog

package main

import (
	"fmt"
	"os"
	"sync"
	"time"
)

var logMu sync.Mutex

// logf writes diagnostics to stderr, separate from stdout's NDJSON events.
func logf(level, tag, format string, args ...any) {
	logMu.Lock()
	defer logMu.Unlock()
	fmt.Fprintf(os.Stderr, "[%s] [%-5s] [%s] %s\n", time.Now().Format("2006-01-02 15:04:05.000"), level, tag, fmt.Sprintf(format, args...))
}
