#!/usr/bin/env bash
set -euo pipefail

: "${STRIPE_SECRET_KEY:?STRIPE_SECRET_KEY must be set}"
: "${STRIPE_PRODUCT_ID:?STRIPE_PRODUCT_ID must be set (prod_...)}"
: "${STRIPE_PRICE_PRO_MONTHLY:?STRIPE_PRICE_PRO_MONTHLY must be set (price_...)}"
: "${STRIPE_PRICE_PRO_ANNUAL:?STRIPE_PRICE_PRO_ANNUAL must be set (price_...)}"

WEB_BASE_URL="${WEB_BASE_URL:-https://mailien.caballus.tech}"
RETURN_URL="${WEB_BASE_URL%/}/billing/done"

RESPONSE="$(curl -sS --fail-with-body -X POST https://api.stripe.com/v1/billing_portal/configurations \
  -u "${STRIPE_SECRET_KEY}:" \
  -d "business_profile[headline]=Manage your Mailien Pro subscription" \
  -d "default_return_url=${RETURN_URL}" \
  -d "features[customer_update][enabled]=true" \
  -d "features[customer_update][allowed_updates][]=email" \
  -d "features[customer_update][allowed_updates][]=address" \
  -d "features[customer_update][allowed_updates][]=tax_id" \
  -d "features[invoice_history][enabled]=true" \
  -d "features[payment_method_update][enabled]=true" \
  -d "features[subscription_cancel][enabled]=true" \
  -d "features[subscription_cancel][mode]=at_period_end" \
  -d "features[subscription_update][enabled]=true" \
  -d "features[subscription_update][default_allowed_updates][]=price" \
  -d "features[subscription_update][proration_behavior]=create_prorations" \
  -d "features[subscription_update][products][0][product]=${STRIPE_PRODUCT_ID}" \
  -d "features[subscription_update][products][0][prices][]=${STRIPE_PRICE_PRO_MONTHLY}" \
  -d "features[subscription_update][products][0][prices][]=${STRIPE_PRICE_PRO_ANNUAL}" \
  -d "metadata[app]=mailien")"

echo "$RESPONSE"
if command -v jq >/dev/null 2>&1; then
  PORTAL_ID="$(echo "$RESPONSE" | jq -r '.id')"
  echo ""
  echo "Set in /opt/mailien-cloud/.env:"
  echo "STRIPE_PORTAL_CONFIG_ID=${PORTAL_ID}"
fi
