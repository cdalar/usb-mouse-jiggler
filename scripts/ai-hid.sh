#!/usr/bin/env bash
# scripts/ai-hid.sh <endpoint> [json]
#
# Calls the AI HID firmware's HTTP API, for testing by hand before the MCP
# server exists. The token comes from AI_HID_TOKEN, or else from
# usb_ai_hid/secrets.h; the address from AI_HID_URL (default http://ai-hid.local).
#
#   scripts/ai-hid.sh status
#   scripts/ai-hid.sh keys     '{"keys":["ctrl","alt","t"]}'
#   scripts/ai-hid.sh type     '{"text":"echo hello\n"}'
#   scripts/ai-hid.sh mouse/click '{"x":0.5,"y":0.5}'
#   scripts/ai-hid.sh release

set -euo pipefail
EP="${1:?usage: ai-hid.sh <endpoint> [json]}"
BODY="${2:-}"
URL="${AI_HID_URL:-http://ai-hid.local}"
SECRETS="$(dirname "$0")/../usb_ai_hid/secrets.h"
TOKEN="${AI_HID_TOKEN:-}"
if [ -z "$TOKEN" ] && [ -f "$SECRETS" ]; then
  TOKEN="$(sed -n 's/^#define AI_HID_TOKEN *"\(.*\)"$/\1/p' "$SECRETS")"
fi
[ -n "$TOKEN" ] || { echo "error: set AI_HID_TOKEN or create $SECRETS" >&2; exit 1; }

ARGS=(-sS --max-time 120 -H "Authorization: Bearer $TOKEN")
if [ "$EP" = "status" ]; then
  curl "${ARGS[@]}" "$URL/status"
else
  curl "${ARGS[@]}" -X POST -H "Content-Type: application/json" --data-binary "${BODY:-{\}}" "$URL/$EP"
fi
echo
