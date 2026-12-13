package main

import (
	"context"
	"log/slog"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"github.com/rheckart/mailien/cloud/internal/store"
)

func TestRunHealthcheck(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/healthz" {
			w.WriteHeader(http.StatusOK)
			_, _ = w.Write([]byte(`{"ok":true}`))
			return
		}
		w.WriteHeader(http.StatusNotFound)
	}))
	defer srv.Close()

	u, err := url.Parse(srv.URL)
	if err != nil {
		t.Fatalf("parse url: %v", err)
	}
	parts := strings.Split(u.Host, ":")
	if len(parts) != 2 {
		t.Fatalf("unexpected host %q", u.Host)
	}
	t.Setenv("PORT", parts[1])
	if code := runHealthcheck(); code != 0 {
		t.Fatalf("expected exit 0 from healthy server, got %d", code)
	}

	srv.Close()
	if code := runHealthcheck(); code != 1 {
		t.Fatalf("expected exit 1 when server is closed, got %d", code)
	}
}

func TestRunMaintenanceLoop_ExitsOnCancel(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		runMaintenanceLoop(ctx, store.NewMemoryStore(), slog.Default())
		close(done)
	}()
	cancel()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatal("maintenance loop did not stop on context cancel")
	}
}
