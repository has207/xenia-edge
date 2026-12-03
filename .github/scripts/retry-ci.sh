#!/usr/bin/env bash
# Re-runs failed CI runs whose failed jobs all either never got a runner, timed
# out in Setup or hit the intermittent Slang error. Given a run id it checks
# that run as it ends, without one it sweeps the failed runs of the last day.
set -euo pipefail

# Jobs that never got a runner retry right away this many times, then wait for
# the hourly sweep.
IMMEDIATE_ATTEMPTS=3
# Past this many attempts Setup timeouts and the Slang error are treated as
# real failures.
FAILED_ATTEMPTS=5
GIVE_UP_AFTER=$((24 * 60 * 60))
# The sweep leaves runs that ended more recently than this to their own check.
SWEEP_AFTER=$((30 * 60))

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

retry() {
  local run=$1 sweep=$2 attempt conclusion created updated branch event workflow
  local newest reason now
  IFS=$'\t' read -r attempt conclusion created updated branch event workflow < <(
    gh api "repos/$GH_REPO/actions/runs/$run" --jq \
      '[.run_attempt, .conclusion // "none", .created_at, .updated_at, .head_branch, .event, .workflow_id] | @tsv')
  [ "$conclusion" = failure ] || return 0
  newest=$(gh api "repos/$GH_REPO/actions/workflows/$workflow/runs?branch=$branch&event=$event&per_page=1" \
    --jq '.workflow_runs[0].id')
  if [ "$newest" != "$run" ]; then
    echo "$run: a newer run of $branch exists"
    return
  fi
  now=$(date +%s)
  if (( now - $(date -d "$created" +%s) > GIVE_UP_AFTER )); then
    echo "$run: started over a day ago"
    return
  fi
  if [ -n "$sweep" ] && (( now - $(date -d "$updated" +%s) < SWEEP_AFTER )); then
    echo "$run: ended too recently for the sweep"
    return
  fi
  reason=$(retry_reason "$run" "$attempt")
  if [ -z "$reason" ]; then
    echo "$run: a job failed for another reason"
    return
  fi
  if [[ $reason == *slang* || $reason == *setup-timeout* ]] && (( attempt >= FAILED_ATTEMPTS )); then
    echo "$run: failed $attempt attempts, treated as a real failure"
    return
  fi
  if [ -z "$sweep" ] && [[ $reason == *unscheduled* ]] && (( attempt >= IMMEDIATE_ATTEMPTS )); then
    echo "$run: unscheduled again, left for the hourly sweep"
    return
  fi
  echo "$run: re-running attempt $attempt ($reason)"
  gh run rerun "$run" --failed || echo "::warning::Could not re-run $run"
}

if [ $# -gt 0 ]; then
  retry "$1" ""
else
  since=$(date -u -d "@$(( $(date +%s) - GIVE_UP_AFTER ))" +%Y-%m-%dT%H:%M:%SZ)
  for run in $(gh api "repos/$GH_REPO/actions/workflows/CI.yml/runs?status=failure&created=%3E%3D$since&per_page=100" \
      --jq '.workflow_runs[].id'); do
    retry "$run" sweep
  done
fi
