package mailer

import (
	"context"
	"fmt"
	"log/slog"
)

// LogMailer writes self-hosted authentication OTP codes to structured logs instead of sending email.
type LogMailer struct {
	logger *slog.Logger
}

// NewLogMailer constructs a LogMailer using the supplied logger (defaulting to slog.Default).
func NewLogMailer(logger *slog.Logger) *LogMailer {
	if logger == nil {
		logger = slog.Default()
	}
	return &LogMailer{logger: logger}
}

// SendAuthChallenge validates the recipient address and logs the 6-digit login code.
func (m *LogMailer) SendAuthChallenge(_ context.Context, toEmail, challengeID, code, magicLink string) error {
	cleanTo, err := sanitizeAddress(toEmail)
	if err != nil {
		return fmt.Errorf("invalid recipient email: %w", err)
	}
	cleanCode := stripCRLF(code)
	cleanChallenge := stripCRLF(challengeID)
	_ = stripCRLF(magicLink)

	logger := m.logger
	if logger == nil {
		logger = slog.Default()
	}
	logger.Info("self-hosted auth login code",
		"email", cleanTo,
		"code", cleanCode,
		"challenge_id", cleanChallenge,
	)
	return nil
}
