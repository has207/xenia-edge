#!/usr/bin/env bash
# Adds the given files to the release for $TAG, creating it on the first call.
set -euo pipefail

if ! gh release view "$TAG" > /dev/null 2>&1; then
  # Commit list since the last release plus a compare link.
  prev_tag=$(gh release list --limit 1 --json tagName --jq '.[0].tagName' 2>/dev/null || echo "")
  prev_sha=""
  if [ -n "$prev_tag" ]; then
    prev_sha=$(git rev-parse "${prev_tag}^{}" 2>/dev/null || git rev-parse "$prev_tag" 2>/dev/null || echo "")
  fi
  notes=$(mktemp)
  {
    echo "### Changes"
    echo ""
    if [ -n "$prev_sha" ]; then
      git log --format="- %s (\`%h\`)" --abbrev=7 "${prev_sha}..${GITHUB_SHA}" --
      echo ""
      echo "**Full changelog**: https://github.com/${GH_REPO}/compare/${prev_tag}...${TAG}"
    else
      git log --format="- %s (\`%h\`)" --abbrev=7 -1 "${GITHUB_SHA}" --
    fi
  } > "$notes"
  # Another platform finishing at the same moment can create it first.
  gh release create "$TAG" --verify-tag -t "xenia_edge $TAG" --notes-file "$notes" ||
    gh release view "$TAG" > /dev/null
fi

gh release upload "$TAG" "$@" --clobber
