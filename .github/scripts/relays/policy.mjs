// Decides which relays Xenia Edge uses from how they do in each day's check.

// Relays in the list that work.
export const TARGET = 8;
// Relays in the list, with those that have problems and wait to be dropped.
export const MAX_LISTED = 12;
// Relays outside the list that are checked daily, ready to join it.
export const TRIALS = 4;
// The checks that decide: a trial has to pass them all with the records it was
// given, and a listed relay has problems once it fails MAX_FAILURES of them,
// until it passes them all again.
export const CHECKS = 7;
export const MAX_FAILURES = 5;
// A dropped relay may be tried again after this, doubled each time.
export const FIRST_WAIT_DAYS = 30;
export const MAX_WAIT_DAYS = 180;

const DAY = 24 * 60 * 60 * 1000;

function addDays(date, days) {
  return new Date(Date.parse(date) + days * DAY).toISOString().slice(0, 10);
}

// The part of a relay's host name that tells who runs it, roughly.
export function domain(url) {
  return new URL(url).hostname.split(".").slice(-2).join(".");
}

export function newState(relays) {
  const state = { relays: {} };
  for (const url of relays) {
    state.relays[url] = { status: "listed", checks: [] };
  }
  return state;
}

export function withStatus(state, status) {
  return Object.keys(state.relays)
      .filter((url) => state.relays[url].status === status);
}

// The relays of |found| to try next, those that were in the list before first.
export function pickCandidates(state, found, date, count) {
  const waited = (url) => {
    const relay = state.relays[url];
    return !relay || (relay.status === "dropped" && relay.retry <= date);
  };
  const was = (url) => (state.relays[url]?.wasListed ? 1 : 0);
  const back = Object.keys(state.relays).filter((url) => was(url));
  const taken = new Set([...withStatus(state, "listed"),
                         ...withStatus(state, "trial")].map(domain));
  const picked = [];
  for (const url of new Set([...back, ...found])) {
    if (picked.length === count) {
      break;
    }
    if (waited(url) && !taken.has(domain(url))) {
      taken.add(domain(url));
      picked.push(url);
    }
  }
  return picked;
}

function drop(relay, date) {
  relay.drops = (relay.drops || 0) + 1;
  relay.retry = addDays(
      date, Math.min(FIRST_WAIT_DAYS * 2 ** (relay.drops - 1), MAX_WAIT_DAYS));
  relay.status = "dropped";
  relay.checks = [];
  delete relay.problemSince;
}

// Takes the |results| of the check on |date|, by relay with {ok, reason,
// operator, kept}, into |state|, |kept| for one that still had the records of
// the last check. Returns what changed as lines of text, or null if so many
// listed relays failed that the check itself is at fault.
export function update(state, results, date) {
  const relays = state.relays;
  const listed = withStatus(state, "listed");
  const failed = listed.filter((url) => !results[url]?.ok);
  if (failed.length * 2 >= listed.length) {
    return null;
  }
  const changes = [];
  for (const [url, result] of Object.entries(results)) {
    const isNew = !relays[url] || relays[url].status === "dropped";
    const relay = relays[url] ??= { checks: [] };
    if (result.operator) {
      relay.operator = result.operator;
    }
    if (isNew) {
      if (result.ok && withStatus(state, "trial").length < TRIALS) {
        relay.status = "trial";
        delete relay.retry;
        changes.push(`Trying ${url}`);
      } else if (result.ok) {
        // No room now, but it may be picked again.
        if (!relay.status) {
          delete relays[url];
        }
        continue;
      } else {
        drop(relay, date);
        continue;
      }
    }
    // Checking again on a day replaces the day's result.
    relay.checks = relay.checks.filter((check) => check.date !== date);
    relay.checks.push(!result.ok ? { date, ok: false, reason: result.reason }
                      : result.kept ? { date, ok: true, kept: true }
                                    : { date, ok: true });
    relay.checks = relay.checks.slice(-CHECKS);
    const failures = relay.checks.filter((check) => !check.ok).length;
    if (relay.status === "trial") {
      if (failures) {
        drop(relay, date);
        changes.push(`Stopped trying ${url}: ${result.reason}`);
      }
    } else if (!relay.problemSince && failures >= MAX_FAILURES) {
      relay.problemSince = date;
      changes.push(`${url} is to be removed: ${result.reason}`);
    } else if (relay.problemSince && !failures) {
      delete relay.problemSince;
      changes.push(`${url} works again`);
    }
  }

  // One a day, so a bad day can't replace much of the list.
  const current = withStatus(state, "listed");
  const problems = current.filter((url) => relays[url].problemSince)
      .sort((a, b) =>
          relays[a].problemSince.localeCompare(relays[b].problemSince));
  if (current.length - problems.length < TARGET) {
    const operators = new Set(
        current.map((url) => relays[url].operator).filter(Boolean));
    const ready = withStatus(state, "trial")
        .filter((url) =>
            relays[url].checks.filter((check) => check.kept).length === CHECKS &&
            !operators.has(relays[url].operator))
        .sort((a, b) => (relays[b].wasListed ? 1 : 0) -
                        (relays[a].wasListed ? 1 : 0));
    if (ready.length) {
      if (current.length >= MAX_LISTED) {
        drop(relays[problems[0]], date);
        changes.push(`Dropped ${problems[0]}`);
      }
      relays[ready[0]].status = "listed";
      relays[ready[0]].wasListed = true;
      changes.push(`Added ${ready[0]}`);
    }
  }
  for (const url of withStatus(state, "listed")) {
    relays[url].wasListed = true;
  }
  return changes;
}
