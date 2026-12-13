package mailer

import (
	"context"
	"crypto/rand"
	"crypto/tls"
	"encoding/hex"
	"fmt"
	"net"
	"net/mail"
	"net/smtp"
	"strings"
	"time"
)

// Mailer sends transactional authentication emails.
type Mailer interface {
	SendAuthChallenge(ctx context.Context, toEmail, challengeID, code, magicLink string) error
}

// SMTPConfig configures SMTP delivery.
type SMTPConfig struct {
	Host string
	Port int
	User string
	Pass string
	From string
}

// SMTPMailer delivers transactional emails over SMTP with STARTTLS or implicit TLS.
type SMTPMailer struct {
	cfg     SMTPConfig
	fromEnv string
}

// NewSMTPMailer constructs a validated SMTPMailer.
func NewSMTPMailer(cfg SMTPConfig) (*SMTPMailer, error) {
	if strings.TrimSpace(cfg.Host) == "" {
		return nil, fmt.Errorf("smtp host is required")
	}
	if cfg.Port < 1 || cfg.Port > 65535 {
		return nil, fmt.Errorf("smtp port invalid: %d", cfg.Port)
	}
	fromAddr, err := mail.ParseAddress(strings.TrimSpace(cfg.From))
	if err != nil || fromAddr.Address == "" {
		return nil, fmt.Errorf("invalid SMTP_FROM address %q: %w", cfg.From, err)
	}
	return &SMTPMailer{
		cfg:     cfg,
		fromEnv: fromAddr.Address,
	}, nil
}

// SendAuthChallenge emails both the 6-digit OTP and clickable web verification link.
func (m *SMTPMailer) SendAuthChallenge(ctx context.Context, toEmail, challengeID, code, magicLink string) error {
	cleanTo, err := sanitizeAddress(toEmail)
	if err != nil {
		return fmt.Errorf("invalid recipient email: %w", err)
	}
	cleanCode := stripCRLF(code)
	cleanLink := stripCRLF(magicLink)
	cleanChallenge := stripCRLF(challengeID)

	subject := fmt.Sprintf("Your Mailien sign-in code: %s", cleanCode)
	msgID := randomMessageID(m.fromEnv)
	body := fmt.Sprintf(
		"Your Mailien Cloud sign-in code is: %s\r\n\r\n"+
			"Enter this 6-digit code in the Mailien desktop app (valid for 10 minutes).\r\n\r\n"+
			"Or click this verification link:\r\n%s\r\n\r\n"+
			"Challenge ID: %s\r\n"+
			"If you did not request this code, you can safely ignore this email.\r\n",
		cleanCode, cleanLink, cleanChallenge,
	)

	rawMsg := fmt.Sprintf(
		"From: %s\r\n"+
			"To: %s\r\n"+
			"Subject: %s\r\n"+
			"Date: %s\r\n"+
			"Message-ID: %s\r\n"+
			"MIME-Version: 1.0\r\n"+
			"Content-Type: text/plain; charset=UTF-8\r\n"+
			"\r\n%s",
		stripCRLF(m.cfg.From),
		cleanTo,
		subject,
		time.Now().UTC().Format(time.RFC1123Z),
		msgID,
		body,
	)

	return m.sendRaw(ctx, cleanTo, []byte(rawMsg))
}

func (m *SMTPMailer) sendRaw(ctx context.Context, recipient string, msg []byte) error {
	addr := net.JoinHostPort(m.cfg.Host, fmt.Sprintf("%d", m.cfg.Port))
	dialer := &net.Dialer{Timeout: 10 * time.Second}
	tlsCfg := &tls.Config{
		ServerName: m.cfg.Host,
		MinVersion: tls.VersionTLS12,
	}

	var conn net.Conn
	var err error
	if m.cfg.Port == 465 {
		conn, err = tls.DialWithDialer(dialer, "tcp", addr, tlsCfg)
	} else {
		conn, err = dialer.DialContext(ctx, "tcp", addr)
	}
	if err != nil {
		return fmt.Errorf("smtp dial %s: %w", addr, err)
	}

	if deadline, ok := ctx.Deadline(); ok {
		_ = conn.SetDeadline(deadline)
	} else {
		_ = conn.SetDeadline(time.Now().Add(15 * time.Second))
	}

	client, err := smtp.NewClient(conn, m.cfg.Host)
	if err != nil {
		_ = conn.Close()
		return fmt.Errorf("smtp client: %w", err)
	}
	defer client.Close()

	if m.cfg.Port != 465 {
		if ok, _ := client.Extension("STARTTLS"); ok {
			if err := client.StartTLS(tlsCfg); err != nil {
				return fmt.Errorf("smtp starttls: %w", err)
			}
		}
	}

	if m.cfg.User != "" && m.cfg.Pass != "" {
		auth := smtp.PlainAuth("", m.cfg.User, m.cfg.Pass, m.cfg.Host)
		if err := client.Auth(auth); err != nil {
			return fmt.Errorf("smtp auth: %w", err)
		}
	}

	if err := client.Mail(m.fromEnv); err != nil {
		return fmt.Errorf("smtp MAIL FROM: %w", err)
	}
	if err := client.Rcpt(recipient); err != nil {
		return fmt.Errorf("smtp RCPT TO: %w", err)
	}
	w, err := client.Data()
	if err != nil {
		return fmt.Errorf("smtp DATA: %w", err)
	}
	if _, err := w.Write(msg); err != nil {
		_ = w.Close()
		return fmt.Errorf("smtp write body: %w", err)
	}
	if err := w.Close(); err != nil {
		return fmt.Errorf("smtp close DATA: %w", err)
	}
	if err := client.Quit(); err != nil {
		return fmt.Errorf("smtp QUIT: %w", err)
	}
	return nil
}

func sanitizeAddress(raw string) (string, error) {
	if strings.ContainsAny(raw, "\r\n") {
		return "", fmt.Errorf("header injection characters in address")
	}
	addr, err := mail.ParseAddress(strings.TrimSpace(raw))
	if err != nil || addr.Address == "" {
		return "", fmt.Errorf("parse address: %w", err)
	}
	return addr.Address, nil
}

func stripCRLF(s string) string {
	s = strings.ReplaceAll(s, "\r", "")
	return strings.ReplaceAll(s, "\n", "")
}

func randomMessageID(fromAddr string) string {
	var b [12]byte
	_, _ = rand.Read(b[:])
	domain := "mailien.caballus.tech"
	if _, d, ok := strings.Cut(fromAddr, "@"); ok && d != "" {
		domain = d
	}
	return fmt.Sprintf("<%s@%s>", hex.EncodeToString(b[:]), domain)
}
