package mailer

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"net"
	"strconv"
	"strings"
	"testing"
)

func TestSMTPMailer_SendAuthChallenge(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer ln.Close()

	var captured strings.Builder
	done := make(chan struct{})
	go func() {
		defer close(done)
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		r := bufio.NewReader(conn)
		_, _ = fmt.Fprint(conn, "220 localhost ESMTP\r\n")
		inData := false
		for {
			line, err := r.ReadString('\n')
			if err != nil {
				return
			}
			if inData {
				if line == ".\r\n" {
					inData = false
					_, _ = fmt.Fprint(conn, "250 OK\r\n")
					continue
				}
				captured.WriteString(line)
				continue
			}
			upper := strings.ToUpper(strings.TrimSpace(line))
			switch {
			case strings.HasPrefix(upper, "EHLO"), strings.HasPrefix(upper, "HELO"):
				_, _ = fmt.Fprint(conn, "250-localhost\r\n250 AUTH PLAIN\r\n")
			case strings.HasPrefix(upper, "AUTH"):
				_, _ = fmt.Fprint(conn, "235 Authentication succeeded\r\n")
			case strings.HasPrefix(upper, "MAIL FROM:"):
				_, _ = fmt.Fprint(conn, "250 OK\r\n")
			case strings.HasPrefix(upper, "RCPT TO:"):
				_, _ = fmt.Fprint(conn, "250 OK\r\n")
			case upper == "DATA":
				inData = true
				_, _ = fmt.Fprint(conn, "354 End data with <CR><LF>.<CR><LF>\r\n")
			case upper == "QUIT":
				_, _ = fmt.Fprint(conn, "221 Bye\r\n")
				return
			default:
				_, _ = fmt.Fprint(conn, "250 OK\r\n")
			}
		}
	}()

	host, portStr, _ := net.SplitHostPort(ln.Addr().String())
	port, _ := strconv.Atoi(portStr)
	m, err := NewSMTPMailer(SMTPConfig{
		Host: host,
		Port: port,
		User: "resend",
		Pass: "re_test",
		From: "Mailien <auth@mailien.caballus.tech>",
	})
	if err != nil {
		t.Fatalf("NewSMTPMailer: %v", err)
	}

	link := "https://mailien.caballus.tech/auth/verify?challenge_id=chg-1&token=tok-1"
	if err := m.SendAuthChallenge(context.Background(), "user@example.com", "chg-1", "482913", link); err != nil {
		t.Fatalf("SendAuthChallenge: %v", err)
	}
	<-done

	body := captured.String()
	if !strings.Contains(body, "482913") {
		t.Fatalf("expected OTP code in email body, got:\n%s", body)
	}
	if !strings.Contains(body, link) {
		t.Fatalf("expected magic link in email body, got:\n%s", body)
	}
	if !strings.Contains(body, "From: Mailien <auth@mailien.caballus.tech>") {
		t.Fatalf("expected From header in email, got:\n%s", body)
	}
}

func TestSMTPMailer_UnauthenticatedRelay(t *testing.T) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer ln.Close()

	var captured strings.Builder
	done := make(chan struct{})
	go func() {
		defer close(done)
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		defer conn.Close()
		r := bufio.NewReader(conn)
		_, _ = fmt.Fprint(conn, "220 localhost ESMTP\r\n")
		inData := false
		for {
			line, err := r.ReadString('\n')
			if err != nil {
				return
			}
			if inData {
				if line == ".\r\n" {
					inData = false
					_, _ = fmt.Fprint(conn, "250 OK\r\n")
					continue
				}
				captured.WriteString(line)
				continue
			}
			upper := strings.ToUpper(strings.TrimSpace(line))
			switch {
			case strings.HasPrefix(upper, "AUTH"):
				_, _ = fmt.Fprint(conn, "503 AUTH not supported\r\n")
			case upper == "DATA":
				inData = true
				_, _ = fmt.Fprint(conn, "354 End data with <CR><LF>.<CR><LF>\r\n")
			case upper == "QUIT":
				_, _ = fmt.Fprint(conn, "221 Bye\r\n")
				return
			default:
				_, _ = fmt.Fprint(conn, "250 OK\r\n")
			}
		}
	}()

	host, portStr, _ := net.SplitHostPort(ln.Addr().String())
	port, _ := strconv.Atoi(portStr)
	m, err := NewSMTPMailer(SMTPConfig{
		Host: host,
		Port: port,
		From: "Mailien <noreply@example.com>",
	})
	if err != nil {
		t.Fatalf("NewSMTPMailer without User/Pass: %v", err)
	}
	if err := m.SendAuthChallenge(context.Background(), "user@example.com", "chg-relay", "123456", "http://localhost:8080/auth/verify"); err != nil {
		t.Fatalf("SendAuthChallenge without auth: %v", err)
	}
	<-done
	if !strings.Contains(captured.String(), "123456") {
		t.Fatalf("expected OTP in unauthenticated relay body, got:\n%s", captured.String())
	}
}

func TestLogMailer_SendAuthChallenge(t *testing.T) {
	var buf bytes.Buffer
	logger := slog.New(slog.NewJSONHandler(&buf, nil))
	m := NewLogMailer(logger)

	if err := m.SendAuthChallenge(context.Background(), "Alice <alice@example.com>", "chg-123\r\n", "654321\n", "http://localhost:8080/auth/verify?token=abc"); err != nil {
		t.Fatalf("SendAuthChallenge: %v", err)
	}

	var entry struct {
		Msg         string `json:"msg"`
		Email       string `json:"email"`
		Code        string `json:"code"`
		ChallengeID string `json:"challenge_id"`
	}
	if err := json.Unmarshal(buf.Bytes(), &entry); err != nil {
		t.Fatalf("decode log json: %v (raw=%s)", err, buf.String())
	}
	if entry.Msg != "self-hosted auth login code" || entry.Email != "alice@example.com" || entry.Code != "654321" || entry.ChallengeID != "chg-123" {
		t.Fatalf("unexpected log entry: %+v", entry)
	}

	if err := m.SendAuthChallenge(context.Background(), "alice@example.com\r\nBcc:evil@example.com", "chg-1", "111111", "http://localhost"); err == nil {
		t.Fatal("expected error for CRLF in recipient email")
	}
}
