package billing

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"strings"
	"time"

	"github.com/google/uuid"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
	"github.com/stripe/stripe-go/v81"
	"github.com/stripe/stripe-go/v81/client"
	"github.com/stripe/stripe-go/v81/webhook"
)

const (
	MaxBillingBodyBytes = 4 * 1024
	MaxWebhookBodyBytes = 1 << 20 // 1 MB
	WebhookTolerance    = 300 * time.Second
)

// StripeGateway abstracts Stripe API calls so tests can substitute a mock implementation.
type StripeGateway interface {
	CreateCustomer(ctx context.Context, email string, userID uuid.UUID) (string, error)
	CreateCheckoutSession(ctx context.Context, params *stripe.CheckoutSessionParams) (string, error)
	CreatePortalSession(ctx context.Context, params *stripe.BillingPortalSessionParams) (string, error)
}

// LiveStripeGateway calls the official Stripe v81 client.
type LiveStripeGateway struct {
	api *client.API
}

// NewLiveStripeGateway creates a StripeGateway using the supplied secret key.
func NewLiveStripeGateway(secretKey string) *LiveStripeGateway {
	sc := client.New(secretKey, nil)
	return &LiveStripeGateway{api: sc}
}

func (g *LiveStripeGateway) CreateCustomer(ctx context.Context, email string, userID uuid.UUID) (string, error) {
	params := &stripe.CustomerParams{
		Email: stripe.String(email),
		Metadata: map[string]string{
			"app":     "mailien",
			"user_id": userID.String(),
		},
	}
	params.Context = ctx
	cust, err := g.api.Customers.New(params)
	if err != nil {
		return "", err
	}
	return cust.ID, nil
}

func (g *LiveStripeGateway) CreateCheckoutSession(ctx context.Context, params *stripe.CheckoutSessionParams) (string, error) {
	params.Context = ctx
	sess, err := g.api.CheckoutSessions.New(params)
	if err != nil {
		return "", err
	}
	return sess.URL, nil
}

func (g *LiveStripeGateway) CreatePortalSession(ctx context.Context, params *stripe.BillingPortalSessionParams) (string, error) {
	params.Context = ctx
	sess, err := g.api.BillingPortalSessions.New(params)
	if err != nil {
		return "", err
	}
	return sess.URL, nil
}

// Service implements Checkout, Billing Portal, and Stripe Webhook handlers.
type Service struct {
	store           store.Store
	gateway         StripeGateway
	webhookSecret   string
	priceProMonthly string
	priceProAnnual  string
	portalConfigID  string
	webBaseURL      string
	logger          *slog.Logger
	nowFunc         func() time.Time
}

// Config configures the billing Service.
type Config struct {
	Store           store.Store
	Gateway         StripeGateway
	WebhookSecret   string
	PriceProMonthly string
	PriceProAnnual  string
	PortalConfigID  string
	WebBaseURL      string
	Logger          *slog.Logger
	NowFunc         func() time.Time
}

// NewService constructs a billing Service.
func NewService(cfg Config) (*Service, error) {
	if cfg.Store == nil {
		return nil, errors.New("billing store is required")
	}
	if cfg.Gateway == nil {
		return nil, errors.New("stripe gateway is required")
	}
	nowFn := cfg.NowFunc
	if nowFn == nil {
		nowFn = func() time.Time { return time.Now().UTC() }
	}
	logger := cfg.Logger
	if logger == nil {
		logger = slog.Default()
	}
	return &Service{
		store:           cfg.Store,
		gateway:         cfg.Gateway,
		webhookSecret:   cfg.WebhookSecret,
		priceProMonthly: cfg.PriceProMonthly,
		priceProAnnual:  cfg.PriceProAnnual,
		portalConfigID:  cfg.PortalConfigID,
		webBaseURL:      strings.TrimRight(cfg.WebBaseURL, "/"),
		logger:          logger,
		nowFunc:         nowFn,
	}, nil
}

type checkoutRequest struct {
	Plan string `json:"plan"`
}

// HandleCheckout implements POST /v1/billing/checkout.
func (s *Service) HandleCheckout(w http.ResponseWriter, r *http.Request) {
	userID, ok := httpx.UserIDFromContext(r.Context())
	if !ok {
		httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Authentication required.", 0)
		return
	}

	var req checkoutRequest
	if err := httpx.ReadJSONLimited(w, r, MaxBillingBodyBytes, &req); err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body too large.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
		return
	}

	var priceID string
	switch strings.TrimSpace(req.Plan) {
	case "pro_monthly":
		priceID = s.priceProMonthly
	case "pro_annual":
		priceID = s.priceProAnnual
	default:
		httpx.WriteError(w, http.StatusBadRequest, "invalid_plan", "Plan must be 'pro_monthly' or 'pro_annual'.", 0)
		return
	}

	user, _, err := s.store.GetUserAndSubscription(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrNotFound) || errors.Is(err, store.ErrAccountDeleted) {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Account not active.", 0)
			return
		}
		s.logger.Error("checkout load user failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to load user.", 0)
		return
	}

	var customerID string
	if user.StripeCustomerID != nil && *user.StripeCustomerID != "" {
		customerID = *user.StripeCustomerID
	} else {
		createdID, err := s.gateway.CreateCustomer(r.Context(), user.Email, user.ID)
		if err != nil {
			s.logger.Error("stripe create customer failed", "user_id", userID.String(), "error", err)
			httpx.WriteError(w, http.StatusBadGateway, "billing_unavailable", "Unable to initialize Stripe customer.", 0)
			return
		}
		storedID, err := s.store.SetUserStripeCustomerID(r.Context(), user.ID, createdID)
		if err != nil {
			s.logger.Error("persist stripe customer failed", "user_id", userID.String(), "error", err)
			httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to save Stripe customer.", 0)
			return
		}
		customerID = storedID
	}

	params := &stripe.CheckoutSessionParams{
		Mode:      stripe.String(string(stripe.CheckoutSessionModeSubscription)),
		Customer:  stripe.String(customerID),
		LineItems: []*stripe.CheckoutSessionLineItemParams{{Price: stripe.String(priceID), Quantity: stripe.Int64(1)}},
		AutomaticTax: &stripe.CheckoutSessionAutomaticTaxParams{
			Enabled: stripe.Bool(true),
		},
		CustomerUpdate: &stripe.CheckoutSessionCustomerUpdateParams{
			Address: stripe.String("auto"),
			Name:    stripe.String("auto"),
		},
		TaxIDCollection: &stripe.CheckoutSessionTaxIDCollectionParams{
			Enabled: stripe.Bool(true),
		},
		AllowPromotionCodes: stripe.Bool(true),
		ClientReferenceID:   stripe.String(user.ID.String()),
		Metadata: map[string]string{
			"app":     "mailien",
			"user_id": user.ID.String(),
		},
		SubscriptionData: &stripe.CheckoutSessionSubscriptionDataParams{
			Metadata: map[string]string{
				"app":     "mailien",
				"user_id": user.ID.String(),
			},
			Description: stripe.String("Mailien Pro"),
		},
		SuccessURL: stripe.String(s.webBaseURL + "/billing/success?session_id={CHECKOUT_SESSION_ID}"),
		CancelURL:  stripe.String(s.webBaseURL + "/billing/cancel"),
	}

	checkoutURL, err := s.gateway.CreateCheckoutSession(r.Context(), params)
	if err != nil {
		s.logger.Error("stripe create checkout session failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusBadGateway, "billing_unavailable", "Unable to create Stripe checkout session.", 0)
		return
	}

	httpx.WriteJSON(w, http.StatusOK, map[string]string{
		"checkout_url": checkoutURL,
	})
}

// HandlePortal implements POST /v1/billing/portal.
func (s *Service) HandlePortal(w http.ResponseWriter, r *http.Request) {
	userID, ok := httpx.UserIDFromContext(r.Context())
	if !ok {
		httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Authentication required.", 0)
		return
	}

	if r.Body != nil && r.ContentLength != 0 {
		var body map[string]any
		if err := httpx.ReadJSONLimited(w, r, MaxBillingBodyBytes, &body); err != nil {
			if errors.Is(err, httpx.ErrPayloadTooLarge) {
				httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Request body too large.", 0)
				return
			}
			httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Invalid JSON payload.", 0)
			return
		}
	}

	user, _, err := s.store.GetUserAndSubscription(r.Context(), userID)
	if err != nil {
		if errors.Is(err, store.ErrNotFound) || errors.Is(err, store.ErrAccountDeleted) {
			httpx.WriteError(w, http.StatusUnauthorized, "unauthorized", "Account not active.", 0)
			return
		}
		s.logger.Error("portal load user failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to load user.", 0)
		return
	}

	if user.StripeCustomerID == nil || *user.StripeCustomerID == "" {
		httpx.WriteError(w, http.StatusBadRequest, "no_billing_account", "No active Stripe customer profile for this account.", 0)
		return
	}

	params := &stripe.BillingPortalSessionParams{
		Customer:      stripe.String(*user.StripeCustomerID),
		Configuration: stripe.String(s.portalConfigID),
		ReturnURL:     stripe.String(s.webBaseURL + "/billing/done"),
	}
	portalURL, err := s.gateway.CreatePortalSession(r.Context(), params)
	if err != nil {
		s.logger.Error("stripe create portal session failed", "user_id", userID.String(), "error", err)
		httpx.WriteError(w, http.StatusBadGateway, "billing_unavailable", "Unable to create Stripe billing portal session.", 0)
		return
	}

	httpx.WriteJSON(w, http.StatusOK, map[string]string{
		"portal_url": portalURL,
	})
}

// HandleWebhook implements POST /v1/webhooks/stripe.
func (s *Service) HandleWebhook(w http.ResponseWriter, r *http.Request) {
	rawBody, err := httpx.ReadRawLimited(w, r, MaxWebhookBodyBytes)
	if err != nil {
		if errors.Is(err, httpx.ErrPayloadTooLarge) {
			httpx.WriteError(w, http.StatusRequestEntityTooLarge, "payload_too_large", "Webhook body exceeds 1 MB limit.", 0)
			return
		}
		httpx.WriteError(w, http.StatusBadRequest, "invalid_request", "Failed to read webhook body.", 0)
		return
	}

	sigHeader := r.Header.Get("Stripe-Signature")
	event, err := webhook.ConstructEventWithOptions(rawBody, sigHeader, s.webhookSecret, webhook.ConstructEventOptions{
		Tolerance:                WebhookTolerance,
		IgnoreAPIVersionMismatch: true,
	})
	if err != nil {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_signature", "Invalid Stripe webhook signature.", 0)
		return
	}

	// Shared Stripe account guard: ignore unrelated products before any DB writes.
	scoped, parsedObj, err := s.isMailienEvent(event)
	if err != nil {
		httpx.WriteError(w, http.StatusBadRequest, "invalid_payload", "Malformed Stripe event payload.", 0)
		return
	}
	if !scoped {
		httpx.WriteJSON(w, http.StatusOK, map[string]bool{
			"received": true,
			"ignored":  true,
		})
		return
	}

	now := s.nowFunc()
	duplicate, err := s.store.ApplyStripeWebhookEvent(r.Context(), event.ID, string(event.Type), func(tx store.StripeTx) error {
		return s.applyEventTx(r.Context(), tx, event.ID, string(event.Type), parsedObj, now)
	})
	if err != nil {
		s.logger.Error("apply stripe webhook failed", "event_id", event.ID, "event_type", string(event.Type), "error", err)
		httpx.WriteError(w, http.StatusInternalServerError, "internal_error", "Failed to process webhook event.", 0)
		return
	}

	if duplicate {
		httpx.WriteJSON(w, http.StatusOK, map[string]bool{"received": true})
		return
	}

	httpx.WriteJSON(w, http.StatusOK, map[string]bool{"received": true})
}

func (s *Service) isMailienEvent(event stripe.Event) (bool, any, error) {
	if event.Data == nil {
		return false, nil, nil
	}
	switch event.Type {
	case stripe.EventTypeCheckoutSessionCompleted:
		var cs stripe.CheckoutSession
		if err := json.Unmarshal(event.Data.Raw, &cs); err != nil {
			return false, nil, err
		}
		if cs.Metadata["app"] == "mailien" {
			return true, &cs, nil
		}
		if cs.LineItems != nil {
			for _, li := range cs.LineItems.Data {
				if li.Price != nil && s.isMailienPrice(li.Price.ID) {
					return true, &cs, nil
				}
			}
		}
		return false, nil, nil

	case stripe.EventTypeCustomerSubscriptionCreated,
		stripe.EventTypeCustomerSubscriptionUpdated,
		stripe.EventTypeCustomerSubscriptionDeleted:
		var sub stripe.Subscription
		if err := json.Unmarshal(event.Data.Raw, &sub); err != nil {
			return false, nil, err
		}
		if sub.Metadata["app"] == "mailien" {
			return true, &sub, nil
		}
		if sub.Items != nil {
			for _, item := range sub.Items.Data {
				if item.Price != nil && s.isMailienPrice(item.Price.ID) {
					return true, &sub, nil
				}
				if item.Plan != nil && s.isMailienPrice(item.Plan.ID) {
					return true, &sub, nil
				}
			}
		}
		return false, nil, nil

	case stripe.EventTypeInvoicePaid, stripe.EventTypeInvoicePaymentFailed:
		var inv stripe.Invoice
		if err := json.Unmarshal(event.Data.Raw, &inv); err != nil {
			return false, nil, err
		}
		if inv.Metadata["app"] == "mailien" {
			return true, &inv, nil
		}
		if inv.SubscriptionDetails != nil && inv.SubscriptionDetails.Metadata["app"] == "mailien" {
			return true, &inv, nil
		}
		if inv.Lines != nil {
			for _, line := range inv.Lines.Data {
				if line.Metadata["app"] == "mailien" {
					return true, &inv, nil
				}
				if line.Price != nil && s.isMailienPrice(line.Price.ID) {
					return true, &inv, nil
				}
				if line.Plan != nil && s.isMailienPrice(line.Plan.ID) {
					return true, &inv, nil
				}
			}
		}
		return false, nil, nil

	default:
		return false, nil, nil
	}
}

func (s *Service) applyEventTx(ctx context.Context, tx store.StripeTx, eventID, eventType string, obj any, now time.Time) error {
	switch v := obj.(type) {
	case *stripe.CheckoutSession:
		var customerID, subID string
		if v.Customer != nil {
			customerID = v.Customer.ID
		}
		if v.Subscription != nil {
			subID = v.Subscription.ID
		}
		uid, err := resolveUserID(ctx, tx, v.Metadata["user_id"], v.ClientReferenceID, customerID, subID)
		if err != nil || uid == nil {
			s.logger.Warn("stripe checkout.session.completed user unresolved", "event_id", eventID)
			return err
		}
		if err := tx.LinkCustomerToUser(ctx, *uid, customerID); err != nil {
			return err
		}
		var priceID string
		if v.LineItems != nil && len(v.LineItems.Data) > 0 && v.LineItems.Data[0].Price != nil {
			priceID = v.LineItems.Data[0].Price.ID
		}
		planTier := s.planTierFromPrice(priceID)
		if planTier == "free" {
			planTier = "pro_monthly"
		}
		return tx.ActivateCheckoutSubscription(ctx, *uid, subID, planTier, priceID, now)

	case *stripe.Subscription:
		var customerID string
		if v.Customer != nil {
			customerID = v.Customer.ID
		}
		uid, err := resolveUserID(ctx, tx, v.Metadata["user_id"], "", customerID, v.ID)
		if err != nil || uid == nil {
			s.logger.Warn("stripe subscription event user unresolved", "event_id", eventID, "event_type", eventType)
			return err
		}
		if err := tx.LinkCustomerToUser(ctx, *uid, customerID); err != nil {
			return err
		}

		if eventType == string(stripe.EventTypeCustomerSubscriptionDeleted) {
			return tx.MarkSubscriptionCanceled(ctx, *uid, v.ID, unixToTimePtr(v.CurrentPeriodEnd), now)
		}

		priceID := extractSubscriptionPriceID(v)
		planTier := s.planTierFromPrice(priceID)
		if planTier == "free" && v.Metadata["app"] == "mailien" {
			planTier = "pro_monthly"
		}
		status := normalizeStripeSubStatus(v.Status)
		subID := v.ID
		var pricePtr *string
		if priceID != "" {
			pricePtr = &priceID
		}
		var gracePtr *time.Time
		if status == "past_due" {
			base := now
			if pEnd := unixToTimePtr(v.CurrentPeriodEnd); pEnd != nil && pEnd.After(now) {
				base = *pEnd
			}
			g := base.Add(7 * 24 * time.Hour)
			gracePtr = &g
		}
		return tx.UpsertSubscription(ctx, store.Subscription{
			UserID:               *uid,
			StripeSubscriptionID: &subID,
			StripePriceID:        pricePtr,
			PlanTier:             planTier,
			Status:               status,
			CurrentPeriodStart:   unixToTimePtr(v.CurrentPeriodStart),
			CurrentPeriodEnd:     unixToTimePtr(v.CurrentPeriodEnd),
			CancelAtPeriodEnd:    v.CancelAtPeriodEnd,
			GraceUntil:           gracePtr,
			UpdatedAt:            now,
		})

	case *stripe.Invoice:
		var customerID, subID string
		if v.Customer != nil {
			customerID = v.Customer.ID
		}
		if v.Subscription != nil {
			subID = v.Subscription.ID
		}
		var metaUserID string
		if v.SubscriptionDetails != nil {
			metaUserID = v.SubscriptionDetails.Metadata["user_id"]
		}
		if metaUserID == "" {
			metaUserID = v.Metadata["user_id"]
		}
		uid, err := resolveUserID(ctx, tx, metaUserID, "", customerID, subID)
		if err != nil || uid == nil {
			s.logger.Warn("stripe invoice event user unresolved", "event_id", eventID, "event_type", eventType)
			return err
		}
		if err := tx.LinkCustomerToUser(ctx, *uid, customerID); err != nil {
			return err
		}

		if eventType == string(stripe.EventTypeInvoicePaymentFailed) {
			return tx.MarkPaymentFailed(ctx, *uid, subID, now)
		}
		pStart, pEnd := extractInvoicePeriod(v)
		return tx.MarkInvoicePaid(ctx, *uid, subID, pStart, pEnd, now)

	default:
		return fmt.Errorf("unexpected webhook payload type %T", obj)
	}
}

func (s *Service) isMailienPrice(priceID string) bool {
	if priceID == "" {
		return false
	}
	return priceID == s.priceProMonthly || priceID == s.priceProAnnual
}

func (s *Service) planTierFromPrice(priceID string) string {
	switch priceID {
	case s.priceProMonthly:
		return "pro_monthly"
	case s.priceProAnnual:
		return "pro_annual"
	default:
		return "free"
	}
}

func resolveUserID(ctx context.Context, tx store.StripeTx, metaUserID, clientRefID, customerID, subID string) (*uuid.UUID, error) {
	for _, raw := range []string{metaUserID, clientRefID} {
		if raw != "" {
			if parsed, err := uuid.Parse(strings.TrimSpace(raw)); err == nil && parsed != uuid.Nil {
				return &parsed, nil
			}
		}
	}
	if customerID != "" {
		uid, err := tx.FindUserIDByCustomer(ctx, customerID)
		if err != nil || uid != nil {
			return uid, err
		}
	}
	if subID != "" {
		return tx.FindUserIDBySubscription(ctx, subID)
	}
	return nil, nil
}

func extractSubscriptionPriceID(sub *stripe.Subscription) string {
	if sub == nil || sub.Items == nil {
		return ""
	}
	for _, item := range sub.Items.Data {
		if item.Price != nil && item.Price.ID != "" {
			return item.Price.ID
		}
		if item.Plan != nil && item.Plan.ID != "" {
			return item.Plan.ID
		}
	}
	return ""
}

func extractInvoicePeriod(inv *stripe.Invoice) (*time.Time, *time.Time) {
	if inv == nil {
		return nil, nil
	}
	if inv.Lines != nil {
		for _, line := range inv.Lines.Data {
			if line.Period != nil && line.Period.End > line.Period.Start {
				return unixToTimePtr(line.Period.Start), unixToTimePtr(line.Period.End)
			}
		}
	}
	return unixToTimePtr(inv.PeriodStart), unixToTimePtr(inv.PeriodEnd)
}

func normalizeStripeSubStatus(s stripe.SubscriptionStatus) string {
	switch s {
	case stripe.SubscriptionStatusActive:
		return "active"
	case stripe.SubscriptionStatusTrialing:
		return "trialing"
	case stripe.SubscriptionStatusPastDue:
		return "past_due"
	case stripe.SubscriptionStatusCanceled:
		return "canceled"
	case stripe.SubscriptionStatusUnpaid:
		return "unpaid"
	default:
		return "inactive"
	}
}

func unixToTimePtr(epoch int64) *time.Time {
	if epoch <= 0 {
		return nil
	}
	t := time.Unix(epoch, 0).UTC()
	return &t
}
