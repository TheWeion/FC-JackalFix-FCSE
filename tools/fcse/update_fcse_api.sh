#!/usr/bin/env bash
# Vendors fcse_api.h from the newest FCSE release (tags fcse-X.Y.Z in jbebe/farcry-sdk). The plugin
# refuses any loader whose FCSE_API_VERSION differs, so it follows released FCSE, not its main branch.
set -euo pipefail
cd "$(dirname "$0")/../.."

tag=$(git ls-remote --tags --refs https://github.com/jbebe/farcry-sdk.git 'refs/tags/fcse-*' \
      | sed 's#.*refs/tags/##' | sort -V | tail -1)
[ -n "$tag" ] || { echo "no fcse-* tag found" >&2; exit 1; }

tmp=$(mktemp)
# Retried: raw.githubusercontent.com answers 503 now and then.
curl -fsSL --retry 5 --retry-all-errors --retry-delay 15 "https://raw.githubusercontent.com/jbebe/farcry-sdk/$tag/tools/FCSE/include/fcse_api.h" -o "$tmp"
grep -q '#define FCSE_API_VERSION' "$tmp" || { echo "downloaded header has no FCSE_API_VERSION" >&2; exit 1; }

{
  echo "// Vendored verbatim from FCSE's tools/FCSE/include/fcse_api.h at tag $tag."
  echo "// Re-run tools/fcse/update_fcse_api.sh rather than editing here; the loader and the plugin must agree exactly."
  echo
  cat "$tmp"
} > external/fcse/fcse_api.h
rm -f "$tmp"
echo "$tag"
