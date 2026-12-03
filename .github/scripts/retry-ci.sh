#!/usr/bin/env bash
# Re-runs the given failed CI run when its failed jobs all either never got a
# runner, timed out in Setup or hit the intermittent Slang error.
set -euo pipefail

run=$1

# Jobs that never got a runner retry right away this many times, then wait
# an hour before each retry.
IMMEDIATE_ATTEMPTS=3
BACKOFF=$((60 * 60))
# Past this many attempts Setup timeouts and the Slang error are treated as
# real failures.
FAILED_ATTEMPTS=5
GIVE_UP_AFTER=$((24 * 60 * 60))

# Prints the run's attempt if it failed, is the newest run of its branch and
# started less than a day ago, or nothing otherwise.
retryable_attempt() {
  local attempt conclusion created branch event workflow newest
  IFS=$'\t' read -r attempt conclusion created branch event workflow < <(
    gh api "repos/$GH_REPO/actions/runs/$run" --jq \
      '[.run_attempt, .conclusion // "none", .created_at, .head_branch, .event, .workflow_id] | @tsv')
  if [ "$conclusion" != failure ]; then
    echo "$run: attempt $attempt ended as $conclusion" >&2
    return 0
  fi
  newest=$(gh api "repos/$GH_REPO/actions/workflows/$workflow/runs?branch=$branch&event=$event&per_page=1" \
    --jq '.workflow_runs[0].id')
  if [ "$newest" != "$run" ]; then
    echo "$run: a newer run of $branch exists" >&2
    return 0
  fi
  if (( $(date +%s) - $(date -d "$created" +%s) > GIVE_UP_AFTER )); then
    echo "$run: started over a day ago" >&2
    return 0
  fi
  echo "$attempt"
}

# Prints "unscheduled", "setup-timeout" and "slang" as they apply to the latest
# attempt of a run, or nothing if a job failed for another reason.
retry_reason() {
  local run=$1 attempt=$2 unscheduled="" timeout="" slang="" id conclusion notes
  while IFS=$'\t' read -r id conclusion; do
    notes=$(gh api "repos/$GH_REPO/check-runs/$id/annotations" --jq '.[].message' || true)
    if [ "$conclusion" = cancelled ] &&
        grep -F 'was not acquired by Runner' <<< "$notes" > /dev/null; then
      unscheduled=unscheduled
    elif [ "$conclusion" = failure ] &&
        grep -F "The action 'Setup' has timed out" <<< "$notes" > /dev/null; then
      timeout=setup-timeout
    # curl, since gh refuses to print logs with escape sequences.
    elif [ "$conclusion" = failure ] &&
        curl -sSfL -H "Authorization: Bearer $GH_TOKEN" \
          "https://api.github.com/repos/$GH_REPO/actions/jobs/$id/logs" |
        grep -F "invalid suffix '' on integer literal" > /dev/null; then
      slang=slang
    else
      return 0
    fi
  done < <(gh api "repos/$GH_REPO/actions/runs/$run/attempts/$attempt/jobs?per_page=100" \
    --jq '.jobs[] | select(.conclusion != "success" and .conclusion != "skipped") | [.id, .conclusion] | @tsv')
  echo $unscheduled $timeout $slang
}

attempt=$(retryable_attempt)
[ -n "$attempt" ] || exit 0
reason=$(retry_reason "$run" "$attempt")
if [ -z "$reason" ]; then
  echo "$run: a job failed for another reason"
  exit 0
fi
if [[ $reason == *slang* || $reason == *setup-timeout* ]] && (( attempt >= FAILED_ATTEMPTS )); then
  echo "$run: failed $attempt attempts, treated as a real failure"
  exit 0
fi
if [[ $reason == *unscheduled* ]] && (( attempt >= IMMEDIATE_ATTEMPTS )); then
  echo "$run: unscheduled again, waiting an hour"
  sleep "$BACKOFF"
  if [ "$(retryable_attempt)" != "$attempt" ]; then
    echo "$run: changed while waiting"
    exit 0
  fi
fi
echo "$run: re-running attempt $attempt ($reason)"
gh run rerun "$run" --failed
