package mailer

import (
	"bufio"
	"context"
	"fmt"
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
