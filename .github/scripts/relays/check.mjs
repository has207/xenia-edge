// Checks the relays Xenia Edge uses, replaces those that stopped working and
// copies the records on them to those that lack them.
//   node check.mjs <directory> <first list> [--dry-run]
// The directory holds relays.json, what Xenia Edge reads, and state.json, which
// starts from the first list and which web/relays shows. A dry run writes
// neither and copies nothing.
import { appendFileSync, existsSync, readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { copyRecords } from "./copy.mjs";
import { findRelays } from "./monitors.mjs";
import * as policy from "./policy.mjs";
import { probe } from "./probe.mjs";

// New relays checked in a day to find trials.
const MAX_NEW = 20;
// Days with changes the state keeps.
const MAX_LOG = 60;

const [directory, first] = process.argv.slice(2);
const dryRun = process.argv.includes("--dry-run");
const statePath = join(directory, "state.json");
const read = (path) => JSON.parse(readFileSync(path, "utf8"));
const write = (name, value) => writeFileSync(
    join(directory, name), JSON.stringify(value, null, 2) + "\n");

const state = existsSync(statePath) ? read(statePath)
                                    : policy.newState(read(first).relays);
const date = new Date().toISOString().slice(0, 10);
const known = [...policy.withStatus(state, "listed"),
               ...policy.withStatus(state, "trial")];
// Older versions may still use relays that were in the list.
const formerly = policy.withStatus(state, "dropped")
    .filter((url) => state.relays[url].wasListed);
const copied = await copyRecords(known, formerly, state.records, dryRun);
let candidates = [];
if (policy.withStatus(state, "trial").length < policy.TRIALS) {
  const found = await findRelays();
  console.log(`Monitors report ${found.length} usable relays`);
  candidates = policy.pickCandidates(state, found, date, MAX_NEW);
}
const checked = await Promise.all(
    [...known, ...candidates].map(async (url) => [url, await probe(url)]));
for (const [url, result] of checked) {
  if (candidates.includes(url) && result.ok && !result.general) {
    result.ok = false;
    result.reason = "not for general use";
  }
  const copy = copied.results[url];
  if (copy?.reason) {
    result.ok = false;
    result.reason = [result.reason, copy.reason].filter(Boolean).join("; ");
  }
  if (copy?.note) {
    result.notes.push(copy.note);
  }
  result.kept = copy?.kept;
}
// The first new ones that passed get the free trials, so the busiest.
const results = Object.fromEntries([
  ...checked.slice(0, known.length),
  ...checked.slice(known.length)
      .sort((a, b) => b[1].notesPerHour - a[1].notesPerHour),
]);

const lines = ["| Relay | | Result | Notes |", "|---|---|---|---|"];
const text = (value) => String(value).replace(/[|\r\n<>`]/g, " ");
for (const [url, result] of Object.entries(results)) {
  const before = state.relays[url]?.status;
  lines.push(`| ${url} | ${before === "listed" || before === "trial" ? before : "new"} | ` +
             `${result.ok ? "passed" : text(result.reason)} | ` +
             `${text(result.notes.join(", "))} |`);
}
const time = new Date().toISOString();
const changes = policy.update(state, results, date);
lines.push("");
if (!changes) {
  lines.push("Half the list or more failed, so this check doesn't count.");
} else {
  lines.push(...(changes.length ? changes : ["No changes"])
                 .map((change) => `- ${text(change)}`));
}
// What the next check looks for.
state.records = copied.records;
// What the page shows besides each relay's history.
state.policy = {
  target: policy.TARGET, maxListed: policy.MAX_LISTED, trials: policy.TRIALS,
  checks: policy.CHECKS, maxFailures: policy.MAX_FAILURES,
};
state.run = {
  time,
  counted: changes !== null,
  results: Object.fromEntries(Object.entries(results).map(
      ([url, { ok, reason, notes }]) => [url, { ok, reason, notes }])),
};
if (changes?.length) {
  state.log = [{ time, changes }, ...(state.log || [])].slice(0, MAX_LOG);
}
if (!dryRun) {
  write("state.json", state);
  write("relays.json", { relays: policy.withStatus(state, "listed") });
}
console.log(lines.join("\n"));
if (process.env.GITHUB_STEP_SUMMARY) {
  appendFileSync(process.env.GITHUB_STEP_SUMMARY, lines.join("\n") + "\n");
}
process.exit(0);
