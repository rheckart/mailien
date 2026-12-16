package billing

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/google/uuid"
	"github.com/rheckart/mailien/cloud/internal/httpx"
	"github.com/rheckart/mailien/cloud/internal/store"
	"github.com/stripe/stripe-go/v87"
	"github.com/stripe/stripe-go/v87/webhook"
)

type mockStripeGateway struct {
	customerCalls int
	lastCheckout  *stripe.CheckoutSessionParams
	lastPortal    *stripe.BillingPortalSessionParams
}

func (g *mockStripeGateway) CreateCustomer(_ context.Context, _ string, _ uuid.UUID) (string, error) {
	g.customerCalls++
	return "cus_test_123", nil
}

func (g *mockStripeGateway) CreateCheckoutSession(_ context.Context, params *stripe.CheckoutSessionParams) (string, error) {
	g.lastCheckout = params
	return "https://checkout.stripe.com/c/pay/cs_test_123", nil
}

func (g *mockStripeGateway) CreatePortalSession(_ context.Context, params *stripe.BillingPortalSessionParams) (string, error) {
	g.lastPortal = params
	return "https://billing.stripe.com/p/session/bps_test_123", nil
}

func TestEntitlementHelpers(t *testing.T) {
	now := time.Date(2026, 12, 13, 12, 0, 0, 0, time.UTC)

	freeSub := store.Subscription{PlanTier: "free", Status: "inactive"}
	if CanUseAI(freeSub, now) || CanWriteSync(freeSub, now) || CanReadSync(freeSub, now) {
		t.Fatal("free/inactive should have no entitlements")
	}

	activeSub := store.Subscription{PlanTier: "pro_monthly", Status: "active"}
	if !CanUseAI(activeSub, now) || !CanWriteSync(activeSub, now) || !CanReadSync(activeSub, now) {
		t.Fatal("active should have all entitlements")
	}

	graceValid := now.Add(3 * 24 * time.Hour)
	pastDueGrace := store.Subscription{PlanTier: "pro_monthly", Status: "past_due", GraceUntil: &graceValid, UpdatedAt: now}
	if !CanUseAI(pastDueGrace, now) || !CanWriteSync(pastDueGrace, now) || !CanReadSync(pastDueGrace, now) {
		t.Fatal("past_due within 7-day grace should have all entitlements")
	}

	graceExpired := now.Add(-24 * time.Hour)
	pastDueExpired := store.Subscription{PlanTier: "pro_monthly", Status: "past_due", GraceUntil: &graceExpired, UpdatedAt: graceExpired}
	if CanUseAI(pastDueExpired, now) || CanWriteSync(pastDueExpired, now) || !CanReadSync(pastDueExpired, now) {
		t.Fatal("expired past_due within 30d window should allow read-only sync only")
	}

	canceledRecent := store.Subscription{PlanTier: "pro_monthly", Status: "canceled", UpdatedAt: now.Add(-15 * 24 * time.Hour)}
	if CanUseAI(canceledRecent, now) || CanWriteSync(canceledRecent, now) || !CanReadSync(canceledRecent, now) {
		t.Fatal("canceled within 30d should allow read-only sync")
	}

	canceledOld := store.Subscription{PlanTier: "pro_monthly", Status: "canceled", UpdatedAt: now.Add(-31 * 24 * time.Hour)}
	if CanUseAI(canceledOld, now) || CanWriteSync(canceledOld, now) || CanReadSync(canceledOld, now) {
		t.Fatal("canceled after 30d should revoke read sync too")
	}

	uid := uuid.New()
	shSub := SelfHostedSubscription(uid)
	if shSub.UserID != uid || shSub.PlanTier != "self_hosted" || shSub.Status != "active" {
		t.Fatalf("unexpected SelfHostedSubscription: %+v", shSub)
	}
	if !CanUseAI(shSub, now) || !CanWriteSync(shSub, now) || !CanReadSync(shSub, now) {
		t.Fatal("self_hosted active subscription should have all entitlements")
	}
}

func TestCheckoutPortalAndWebhooks(t *testing.T) {
	now := time.Date(2026, 12, 13, 12, 0, 0, 0, time.UTC)
	ms := store.NewMemoryStore()
	user := ms.SeedUser("pro@example.com", nil)
	gw := &mockStripeGateway{}
	whSecret := "whsec_test_secret_12345"

	svc, err := NewService(Config{
		Store:           ms,
		Gateway:         gw,
		WebhookSecret:   whSecret,
		PriceProMonthly: "price_monthly_test",
		PriceProAnnual:  "price_annual_test",
		PortalConfigID:  "bpc_mailien_test",
		ManagedPayments: true,
		WebBaseURL:      "https://mailien.caballus.tech",
		NowFunc:         func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService: %v", err)
	}

	// 1. Checkout creates customer + passes Managed Payments params (without restricted AutomaticTax/TaxID/CustomerUpdate)
	req := httptest.NewRequest(http.MethodPost, "/v1/billing/checkout", strings.NewReader(`{"plan":"pro_annual"}`))
	req = req.WithContext(httpx.WithUserID(req.Context(), user.ID))
	rec := httptest.NewRecorder()
	svc.HandleCheckout(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("checkout expected 200, got %d: %s", rec.Code, rec.Body.String())
	}
	if gw.customerCalls != 1 || gw.lastCheckout == nil {
		t.Fatalf("expected 1 customer creation and checkout params")
	}
	if gw.lastCheckout.Metadata["app"] != "mailien" || gw.lastCheckout.Metadata["user_id"] != user.ID.String() {
		t.Fatalf("unexpected checkout metadata: %+v", gw.lastCheckout.Metadata)
	}
	if gw.lastCheckout.ManagedPayments == nil || gw.lastCheckout.ManagedPayments.Enabled == nil || !*gw.lastCheckout.ManagedPayments.Enabled {
		t.Fatal("expected ManagedPayments enabled when ManagedPayments=true")
	}
	if gw.lastCheckout.AutomaticTax != nil || gw.lastCheckout.TaxIDCollection != nil || gw.lastCheckout.CustomerUpdate != nil {
		t.Fatalf("expected AutomaticTax/TaxIDCollection/CustomerUpdate omitted when ManagedPayments=true, got tax=%+v tid=%+v upd=%+v",
			gw.lastCheckout.AutomaticTax, gw.lastCheckout.TaxIDCollection, gw.lastCheckout.CustomerUpdate)
	}
	if *gw.lastCheckout.LineItems[0].Price != "price_annual_test" {
		t.Fatalf("expected annual price, got %q", *gw.lastCheckout.LineItems[0].Price)
	}
	if *gw.lastCheckout.SuccessURL != "https://mailien.caballus.tech/billing/success?session_id={CHECKOUT_SESSION_ID}" {
		t.Fatalf("unexpected success url: %q", *gw.lastCheckout.SuccessURL)
	}

	// Non-Managed-Payments mode sets ManagedPayments=false + AutomaticTax + TaxIDCollection + CustomerUpdate
	svcDirect, err := NewService(Config{
		Store:           ms,
		Gateway:         gw,
		WebhookSecret:   whSecret,
		PriceProMonthly: "price_monthly_test",
		PriceProAnnual:  "price_annual_test",
		PortalConfigID:  "bpc_mailien_test",
		ManagedPayments: false,
		WebBaseURL:      "https://mailien.caballus.tech",
		NowFunc:         func() time.Time { return now },
	})
	if err != nil {
		t.Fatalf("NewService direct: %v", err)
	}
	req = httptest.NewRequest(http.MethodPost, "/v1/billing/checkout", strings.NewReader(`{"plan":"pro_monthly"}`))
	req = req.WithContext(httpx.WithUserID(req.Context(), user.ID))
	rec = httptest.NewRecorder()
	svcDirect.HandleCheckout(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("direct checkout expected 200, got %d: %s", rec.Code, rec.Body.String())
	}
	if gw.lastCheckout.ManagedPayments == nil || gw.lastCheckout.ManagedPayments.Enabled == nil || *gw.lastCheckout.ManagedPayments.Enabled {
		t.Fatal("expected ManagedPayments explicitly disabled when ManagedPayments=false")
	}
	if gw.lastCheckout.AutomaticTax == nil || !*gw.lastCheckout.AutomaticTax.Enabled ||
		gw.lastCheckout.TaxIDCollection == nil || !*gw.lastCheckout.TaxIDCollection.Enabled ||
		gw.lastCheckout.CustomerUpdate == nil {
		t.Fatal("expected Stripe Tax, tax_id_collection, and customer_update enabled when ManagedPayments=false")
	}

	// Second checkout reuses existing stripe_customer_id
	req = httptest.NewRequest(http.MethodPost, "/v1/billing/checkout", strings.NewReader(`{"plan":"pro_monthly"}`))
	req = req.WithContext(httpx.WithUserID(req.Context(), user.ID))
	rec = httptest.NewRecorder()
	svc.HandleCheckout(rec, req)
	if rec.Code != http.StatusOK || gw.customerCalls != 1 {
		t.Fatalf("expected customer reuse (calls=%d code=%d)", gw.customerCalls, rec.Code)
	}

	// 2. Portal uses strict STRIPE_PORTAL_CONFIG_ID
	req = httptest.NewRequest(http.MethodPost, "/v1/billing/portal", strings.NewReader(`{}`))
	req = req.WithContext(httpx.WithUserID(req.Context(), user.ID))
	rec = httptest.NewRecorder()
	svc.HandlePortal(rec, req)
	if rec.Code != http.StatusOK {
		t.Fatalf("portal expected 200, got %d: %s", rec.Code, rec.Body.String())
	}
	if *gw.lastPortal.Configuration != "bpc_mailien_test" || *gw.lastPortal.ReturnURL != "https://mailien.caballus.tech/billing/done" {
		t.Fatalf("unexpected portal params: %+v", gw.lastPortal)
	}

	// 3. Invalid Stripe webhook signature returns 400
	req = httptest.NewRequest(http.MethodPost, "/v1/webhooks/stripe", strings.NewReader(`{"id":"evt_bad"}`))
	req.Header.Set("Stripe-Signature", "t=123,v1=deadbeef")
	rec = httptest.NewRecorder()
	svc.HandleWebhook(rec, req)
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("expected 400 invalid signature, got %d", rec.Code)
	}

	// 4. Unrelated product on shared Stripe account returns ignored:true without DB write
	unrelatedPayload, _ := json.Marshal(map[string]any{
		"id":          "evt_other_app_1",
		"type":        "customer.subscription.created",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "sub_other_app",
				"customer": "cus_other_app",
				"status":   "active",
				"metadata": map[string]string{"app": "caballus"},
				"items": map[string]any{
					"data": []map[string]any{{"price": map[string]any{"id": "price_unrelated"}}},
				},
			},
		},
	})
	rec = postSignedWebhook(t, svc, whSecret, unrelatedPayload)
	if rec.Code != http.StatusOK || !strings.Contains(rec.Body.String(), `"ignored":true`) {
		t.Fatalf("expected ignored:true for unrelated Stripe event, got %d: %s", rec.Code, rec.Body.String())
	}

	// 5. Checkout completed + subscription created + invoice.payment_failed + invoice.paid + deleted
	checkoutEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_cs_1",
		"type":        "checkout.session.completed",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":                  "cs_1",
				"customer":            "cus_test_123",
				"subscription":        "sub_mailien_1",
				"client_reference_id": user.ID.String(),
				"metadata":            map[string]string{"app": "mailien", "user_id": user.ID.String()},
			},
		},
	})
	rec = postSignedWebhook(t, svc, whSecret, checkoutEvt)
	if rec.Code != http.StatusOK || strings.Contains(rec.Body.String(), `"ignored":true`) {
		t.Fatalf("expected checkout.session.completed processed, got %d: %s", rec.Code, rec.Body.String())
	}
	// Duplicate delivery is idempotent
	rec = postSignedWebhook(t, svc, whSecret, checkoutEvt)
	if rec.Code != http.StatusOK {
		t.Fatalf("expected duplicate 200, got %d", rec.Code)
	}

	periodEnd := now.Add(30 * 24 * time.Hour).Unix()
	subEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_sub_1",
		"type":        "customer.subscription.created",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "sub_mailien_1",
				"customer": "cus_test_123",
				"status":   "active",
				"metadata": map[string]string{"app": "mailien", "user_id": user.ID.String()},
				"items": map[string]any{
					"data": []map[string]any{{
						"current_period_start": now.Unix(),
						"current_period_end":   periodEnd,
						"price":                map[string]any{"id": "price_annual_test"},
					}},
				},
			},
		},
	})
	rec = postSignedWebhook(t, svc, whSecret, subEvt)
	if rec.Code != http.StatusOK {
		t.Fatalf("subscription created failed: %d", rec.Code)
	}
	_, sub, err := ms.GetUserAndSubscription(context.Background(), user.ID)
	if err != nil || sub.PlanTier != "pro_annual" || sub.Status != "active" || sub.CurrentPeriodEnd == nil || sub.CurrentPeriodEnd.Unix() != periodEnd {
		t.Fatalf("unexpected subscription state: %+v err=%v", sub, err)
	}

	// invoice.payment_failed -> past_due + 7d grace
	failEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_inv_fail_1",
		"type":        "invoice.payment_failed",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "in_fail_1",
				"customer": "cus_test_123",
				"parent": map[string]any{
					"type": "subscription_details",
					"subscription_details": map[string]any{
						"subscription": "sub_mailien_1",
						"metadata":     map[string]string{"app": "mailien", "user_id": user.ID.String()},
					},
				},
			},
		},
	})
	rec = postSignedWebhook(t, svc, whSecret, failEvt)
	if rec.Code != http.StatusOK {
		t.Fatalf("invoice.payment_failed returned %d", rec.Code)
	}
	_, sub, _ = ms.GetUserAndSubscription(context.Background(), user.ID)
	if sub.Status != "past_due" || sub.GraceUntil == nil {
		t.Fatalf("expected past_due with grace_until, got %+v", sub)
	}
	if !CanUseAI(sub, now.Add(5*24*time.Hour)) {
		t.Fatal("expected AI usable during 7-day grace")
	}

	// invoice.paid -> active + grace_until cleared
	paidEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_inv_paid_1",
		"type":        "invoice.paid",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "in_paid_1",
				"customer": "cus_test_123",
				"parent": map[string]any{
					"type": "subscription_details",
					"subscription_details": map[string]any{
						"subscription": "sub_mailien_1",
					},
				},
				"lines": map[string]any{
					"data": []map[string]any{{
						"pricing": map[string]any{
							"type": "price_details",
							"price_details": map[string]any{
								"price": "price_annual_test",
							},
						},
						"period": map[string]any{"start": now.Unix(), "end": periodEnd},
					}},
				},
			},
		},
	})
	rec = postSignedWebhook(t, svc, whSecret, paidEvt)
	if rec.Code != http.StatusOK {
		t.Fatalf("invoice.paid returned %d", rec.Code)
	}
	_, sub, _ = ms.GetUserAndSubscription(context.Background(), user.ID)
	if sub.Status != "active" || sub.GraceUntil != nil {
		t.Fatalf("expected active with cleared grace_until, got %+v", sub)
	}

	// customer.subscription.deleted -> canceled
	delEvt, _ := json.Marshal(map[string]any{
		"id":          "evt_sub_del_1",
		"type":        "customer.subscription.deleted",
		"object":      "event",
		"api_version": stripe.APIVersion,
		"data": map[string]any{
			"object": map[string]any{
				"id":       "sub_mailien_1",
				"customer": "cus_test_123",
				"status":   "canceled",
				"metadata": map[string]string{"app": "mailien"},
				"items": map[string]any{
					"data": []map[string]any{{
						"current_period_end": periodEnd,
					}},
				},
			},
		},
	})
	rec = postSignedWebhook(t, svc, whSecret, delEvt)
	if rec.Code != http.StatusOK {
		t.Fatalf("subscription.deleted returned %d", rec.Code)
	}
	_, sub, _ = ms.GetUserAndSubscription(context.Background(), user.ID)
	if sub.Status != "canceled" || sub.GraceUntil != nil {
		t.Fatalf("expected canceled, got %+v", sub)
	}
}

func postSignedWebhook(t *testing.T, svc *Service, secret string, payload []byte) *httptest.ResponseRecorder {
	t.Helper()
	signed := webhook.GenerateTestSignedPayload(&webhook.UnsignedPayload{
		Payload: payload,
		Secret:  secret,
	})
	req := httptest.NewRequest(http.MethodPost, "/v1/webhooks/stripe", strings.NewReader(string(signed.Payload)))
	req.Header.Set("Stripe-Signature", signed.Header)
	rec := httptest.NewRecorder()
	svc.HandleWebhook(rec, req)
	return rec
}
