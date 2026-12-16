package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/rheckart/mailien/cloud/internal/ai"
	"github.com/rheckart/mailien/cloud/internal/auth"
	"github.com/rheckart/mailien/cloud/internal/billing"
	"github.com/rheckart/mailien/cloud/internal/config"
	"github.com/rheckart/mailien/cloud/internal/httpapi"
	"github.com/rheckart/mailien/cloud/internal/mailer"
	"github.com/rheckart/mailien/cloud/internal/store"
	syncsvc "github.com/rheckart/mailien/cloud/internal/sync"
)

func main() {
	healthcheck := flag.Bool("healthcheck", false, "probe local /healthz endpoint and exit 0/1")
	flag.Parse()

	if *healthcheck {
		os.Exit(runHealthcheck())
	}

	if err := runServer(); err != nil {
		fmt.Fprintf(os.Stderr, "mailien-api fatal: %v\n", err)
		os.Exit(1)
	}
}

func runHealthcheck() int {
	port := strings.TrimSpace(os.Getenv("PORT"))
	if port == "" {
		port = config.DefaultPort
	}
	client := &http.Client{Timeout: 3 * time.Second}
	resp, err := client.Get(fmt.Sprintf("http://127.0.0.1:%s/healthz", port))
	if err != nil {
		return 1
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return 1
	}
	var payload struct {
		OK bool `json:"ok"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&payload); err != nil || !payload.OK {
		return 1
	}
	return 0
}

func runServer() error {
	cfg, err := config.Load()
	if err != nil {
		return fmt.Errorf("load config: %w", err)
	}

	logger := slog.New(slog.NewJSONHandler(os.Stdout, &slog.HandlerOptions{
		Level: cfg.LogLevel,
	}))

	rootCtx, stopSignals := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer stopSignals()

	poolCfg, err := pgxpool.ParseConfig(cfg.DatabaseURL)
	if err != nil {
		return fmt.Errorf("parse DATABASE_URL: %w", err)
	}
	poolCfg.MaxConns = 15
	poolCfg.MinConns = 1
	poolCfg.MaxConnLifetime = 30 * time.Minute
	poolCfg.MaxConnIdleTime = 5 * time.Minute

	pool, err := pgxpool.NewWithConfig(rootCtx, poolCfg)
	if err != nil {
		return fmt.Errorf("connect postgres: %w", err)
	}
	defer pool.Close()

	st := store.NewPostgresStore(pool)

	startupCtx, cancelStartup := context.WithTimeout(rootCtx, 15*time.Second)
	defer cancelStartup()
	if err := st.Ping(startupCtx); err != nil {
		return fmt.Errorf("postgres ping: %w", err)
	}
	if err := st.Migrate(startupCtx); err != nil {
		return fmt.Errorf("run migrations: %w", err)
	}
	logger.Info("database ready and migrations applied")

	var authMailer mailer.Mailer
	if cfg.SMTPMode == config.SMTPModeLog {
		authMailer = mailer.NewLogMailer(logger)
	} else {
		smtpMailer, err := mailer.NewSMTPMailer(mailer.SMTPConfig{
			Host: cfg.SMTPHost,
			Port: cfg.SMTPPort,
			User: cfg.SMTPUser,
			Pass: cfg.SMTPPass,
			From: cfg.SMTPFrom,
		})
		if err != nil {
			return fmt.Errorf("init mailer: %w", err)
		}
		authMailer = smtpMailer
	}

	aiSvc, err := ai.NewService(ai.Config{
		Store:             st,
		SelfHosted:        cfg.SelfHosted,
		GeminiAPIKey:      cfg.GeminiAPIKey,
		GeminiModel:       cfg.GeminiModel,
		GeminiBaseURL:     cfg.GeminiBaseURL,
		OpenRouterAPIKey:  cfg.OpenRouterAPIKey,
		OpenRouterModel:   cfg.OpenRouterModel,
		OpenRouterBaseURL: cfg.OpenRouterBaseURL,
		MonthlyQuota:      cfg.AIMonthlyQuotaPro,
		Logger:            logger,
	})
	if err != nil {
		return fmt.Errorf("init ai service: %w", err)
	}

	authSvc, err := auth.NewService(auth.Config{
		Store:          st,
		Mailer:         authMailer,
		PrivateKey:     cfg.JWTPrivateKey,
		Issuer:         cfg.AppBaseURL,
		WebBaseURL:     cfg.WebBaseURL,
		AIMonthlyQuota: cfg.AIMonthlyQuotaPro,
		SelfHosted:     cfg.SelfHosted,
		AllowedEmails:  cfg.AllowedEmails,
		AIDisabled:     !aiSvc.HasProvider(),
		Logger:         logger,
	})
	if err != nil {
		return fmt.Errorf("init auth service: %w", err)
	}

	var billingSvc *billing.Service
	if !cfg.SelfHosted {
		billingSvc, err = billing.NewService(billing.Config{
			Store:           st,
			Gateway:         billing.NewLiveStripeGateway(cfg.StripeSecretKey),
			WebhookSecret:   cfg.StripeWebhookSecret,
			PriceProMonthly: cfg.StripePriceProMonthly,
			PriceProAnnual:  cfg.StripePriceProAnnual,
			PortalConfigID:  cfg.StripePortalConfigID,
			ManagedPayments: cfg.StripeManagedPayments,
			WebBaseURL:      cfg.WebBaseURL,
			Logger:          logger,
		})
		if err != nil {
			return fmt.Errorf("init billing service: %w", err)
		}
	}

	syncSvc, err := syncsvc.NewService(syncsvc.Config{
		Store:      st,
		SelfHosted: cfg.SelfHosted,
		Logger:     logger,
	})
	if err != nil {
		return fmt.Errorf("init sync service: %w", err)
	}

	router := httpapi.NewRouter(httpapi.Dependencies{
		Store:      st,
		Auth:       authSvc,
		Billing:    billingSvc,
		AI:         aiSvc,
		Sync:       syncSvc,
		SelfHosted: cfg.SelfHosted,
		Logger:     logger,
	})

	srv := &http.Server{
		Addr:              ":" + cfg.Port,
		Handler:           router,
		ReadHeaderTimeout: 5 * time.Second,
		ReadTimeout:       30 * time.Second,
		WriteTimeout:      60 * time.Second,
		IdleTimeout:       120 * time.Second,
	}

	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		runMaintenanceLoop(rootCtx, st, logger)
	}()

	errCh := make(chan error, 1)
	go func() {
		logger.Info("mailien-api listening",
			"port", cfg.Port,
			"app_base_url", cfg.AppBaseURL,
			"self_hosted", cfg.SelfHosted,
			"smtp_mode", cfg.SMTPMode,
			"ai_configured", aiSvc.HasProvider(),
			"jwt_key_autogenerated", cfg.JWTKeyAutoGenerated,
		)
		if err := srv.ListenAndServe(); err != nil && !errors.Is(err, http.ErrServerClosed) {
			errCh <- err
		}
		close(errCh)
	}()

	select {
	case err := <-errCh:
		stopSignals()
		wg.Wait()
		return fmt.Errorf("http server error: %w", err)
	case <-rootCtx.Done():
		logger.Info("shutdown signal received")
	}

	shutdownCtx, cancelShutdown := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancelShutdown()
	if err := srv.Shutdown(shutdownCtx); err != nil {
		logger.Error("http server shutdown error", "error", err)
	}
	wg.Wait()
	logger.Info("mailien-api stopped cleanly")
	return nil
}

func runMaintenanceLoop(ctx context.Context, st store.Store, logger *slog.Logger) {
	hourlyTicker := time.NewTicker(time.Hour)
	dailyTicker := time.NewTicker(24 * time.Hour)
	defer hourlyTicker.Stop()
	defer dailyTicker.Stop()

	runHourly := func() {
		opCtx, cancel := context.WithTimeout(ctx, 30*time.Second)
		defer cancel()
		chDel, cacheDel, err := st.PurgeExpiredChallengesAndCache(opCtx, time.Now().UTC())
		if err != nil {
			logger.Error("hourly maintenance purge failed", "error", err)
			return
		}
		if chDel > 0 || cacheDel > 0 {
			logger.Info("hourly maintenance purge complete", "challenges_deleted", chDel, "verdict_cache_deleted", cacheDel)
		}
	}

	runDaily := func() {
		opCtx, cancel := context.WithTimeout(ctx, 30*time.Second)
		defer cancel()
		evDel, err := st.PurgeOldStripeEvents(opCtx, time.Now().UTC())
		if err != nil {
			logger.Error("daily stripe_events purge failed", "error", err)
			return
		}
		if evDel > 0 {
			logger.Info("daily stripe_events purge complete", "stripe_events_deleted", evDel)
		}
	}

	for {
		select {
		case <-ctx.Done():
			return
		case <-hourlyTicker.C:
			runHourly()
		case <-dailyTicker.C:
			runDaily()
		}
	}
}
