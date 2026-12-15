#!/bin/bash
#
# ci_acr_login.sh — authenticate Docker to Azure Container Registry from
# Buildkite via Entra ID OIDC using pure curl + jq (no `az` CLI required).
#
# Flow:
#   1. Request a Buildkite OIDC JWT for audience `api://AzureADTokenExchange`.
#   2. Exchange it at Entra ID for an ARM-scoped AAD access token.
#   3. Exchange the AAD access token at `https://<registry>/oauth2/exchange`
#      for an ACR refresh token.
#   4. Pipe the ACR refresh token into `docker login <registry>` using ACR's
#      standard all-zeros refresh-token GUID username (`--password-stdin`).
#
# Callers should isolate credentials in an ephemeral directory:
#   DOCKER_CONFIG=$(mktemp -d)
#   export DOCKER_CONFIG
#   trap 'rm -rf "$DOCKER_CONFIG"' EXIT
#
# Usage:
#   AZURE_CLIENT_ID=<uuid> [AZURE_TENANT_ID=<uuid>] \
#     bin/ci_acr_login.sh [--registry <host>]

set -euo pipefail

registry="mistralaishared.azurecr.io"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --registry)
      [ "$#" -ge 2 ] || { echo "usage: $0 [--registry <host>]" >&2; exit 2; }
      registry="$2"
      shift 2
      ;;
    -h|--help)
      echo "usage: $0 [--registry <host>]"
      exit 0
      ;;
    *)
      echo "usage: $0 [--registry <host>]" >&2
      exit 2
      ;;
  esac
done

tenant_id="${AZURE_TENANT_ID:-4fbc1168-2984-4d17-af19-ac5138c2378e}"
client_id="${AZURE_CLIENT_ID:-}"

uuid_re='^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$'
if [[ ! "$client_id" =~ $uuid_re ]]; then
  echo "ERROR: AZURE_CLIENT_ID must be a valid Entra client UUID (got '${client_id:-<unset>}')" >&2
  exit 1
fi
if [[ ! "$tenant_id" =~ $uuid_re ]]; then
  echo "ERROR: AZURE_TENANT_ID must be a valid Entra tenant UUID (got '$tenant_id')" >&2
  exit 1
fi
if [[ ! "$registry" =~ ^[A-Za-z0-9._-]+$ ]]; then
  echo "ERROR: invalid ACR registry host: '$registry'" >&2
  exit 2
fi

oidc_token=$(buildkite-agent oidc request-token --audience api://AzureADTokenExchange)
if [ -z "$oidc_token" ]; then
  echo "ERROR: buildkite-agent returned an empty OIDC token" >&2
  exit 1
fi

aad_token=$(
  printf 'grant_type=client_credentials&client_id=%s&scope=https%%3A%%2F%%2Fmanagement.azure.com%%2F.default&client_assertion_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Aclient-assertion-type%%3Ajwt-bearer&client_assertion=%s' \
    "$client_id" "$oidc_token" \
    | curl -sf -X POST \
        -H "Content-Type: application/x-www-form-urlencoded" \
        --data-binary @- \
        "https://login.microsoftonline.com/${tenant_id}/oauth2/v2.0/token" \
    | jq -r '.access_token // empty'
)
unset oidc_token
if [ -z "$aad_token" ]; then
  echo "ERROR: failed to obtain Entra access token for tenant $tenant_id" >&2
  exit 1
fi

acr_token=$(
  printf 'grant_type=access_token&service=%s&tenant=%s&access_token=%s' \
    "$registry" "$tenant_id" "$aad_token" \
    | curl -sf -X POST \
        -H "Content-Type: application/x-www-form-urlencoded" \
        --data-binary @- \
        "https://${registry}/oauth2/exchange" \
    | jq -r '.refresh_token // empty'
)
unset aad_token
if [ -z "$acr_token" ]; then
  echo "ERROR: failed to exchange Entra token for ACR refresh token on $registry" >&2
  exit 1
fi

# Azure ACR uses the all-zeros GUID as the literal username when authenticating
# with an OAuth2 refresh token.
acr_user="00000000-0000-0000-0000-000000000000"
printf '%s\n' "$acr_token" \
  | docker login "$registry" -u "$acr_user" --password-stdin
unset acr_token
