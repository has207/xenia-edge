import assert from "node:assert/strict";
import { test } from "node:test";
import * as policy from "./policy.mjs";

const url = (n) => `wss://relay.r${n}.com`;
const urls = (from, count) => Array.from({ length: count }, (_, i) => url(from + i));
const day = (n) => new Date(Date.UTC(2027, 0, 1 + n)).toISOString().slice(0, 10);

// Checks what's listed and tried, and |extra|, with |bad| failing and |empty|
// passing without the records.
function check(state, n, bad = [], extra = [], empty = []) {
  const checked = [...policy.withStatus(state, "listed"),
                   ...policy.withStatus(state, "trial"), ...extra];
  return policy.update(state, Object.fromEntries(checked.map((u) =>
      [u, bad.includes(u) ? { ok: false, reason: "down" }
                          : { ok: true, kept: !empty.includes(u) }])),
      day(n));
}
const listed = (state) => policy.withStatus(state, "listed");

test("A working list stays as it is", () => {
  const state = policy.newState(urls(0, 8));
  for (let n = 0; n < 20; ++n) {
    check(state, n, [], n ? [] : urls(20, 4));
  }
  assert.deepEqual(listed(state), urls(0, 8));
  assert.deepEqual(policy.withStatus(state, "trial"), urls(20, 4));
});

test("A relay that keeps failing gets a replacement but stays", () => {
  const state = policy.newState(urls(0, 8));
  check(state, 0, [], urls(20, 4));
  for (let n = 1; n <= 4; ++n) {
    check(state, n, [url(0)]);
  }
  assert.equal(state.relays[url(0)].problemSince, undefined);
  check(state, 5, [url(0)]);
  assert.equal(state.relays[url(0)].problemSince, day(5));
  assert.equal(listed(state).length, 8);
  // The trials passed their seventh check.
  check(state, 6, [url(0)]);
  assert.deepEqual(listed(state), [...urls(0, 8), url(20)]);
});

test("A trial joins once it kept the records through its checks", () => {
  const state = policy.newState(urls(0, 7));
  check(state, 0, [], [url(20)], [url(20)]);
  check(state, 1, [], [], [url(20)]);
  for (let n = 2; n <= 7; ++n) {
    check(state, n);
  }
  assert.equal(state.relays[url(20)].status, "trial");
  check(state, 8);
  assert.equal(state.relays[url(20)].status, "listed");
});

test("A full list drops the relay with the oldest problem", () => {
  const state = policy.newState(urls(0, 12));
  const checks = Array.from({ length: 7 }, (_, n) => (
      { date: day(n), ok: true, kept: true }));
  urls(0, 5).forEach((u, i) => {
    state.relays[u].problemSince = day(4 - i);
    state.relays[u].checks = checks.map((c) => ({ ...c, ok: false }));
  });
  state.relays[url(20)] = { status: "trial", checks };
  check(state, 8, urls(0, 5));
  assert.equal(listed(state).length, 12);
  assert.equal(state.relays[url(4)].status, "dropped");
  assert.equal(state.relays[url(4)].retry, day(38));
  assert.equal(state.relays[url(20)].status, "listed");
});

test("A relay with problems recovers", () => {
  const state = policy.newState(urls(0, 8));
  for (let n = 0; n < 5; ++n) {
    check(state, n, [url(0)]);
  }
  for (let n = 5; n < 11; ++n) {
    check(state, n);
  }
  assert.ok(state.relays[url(0)].problemSince);
  check(state, 11);
  assert.equal(state.relays[url(0)].problemSince, undefined);
});

test("A check most of the list fails doesn't count", () => {
  const state = policy.newState(urls(0, 8));
  const before = structuredClone(state);
  assert.equal(check(state, 0, urls(0, 4), [url(20)]), null);
  assert.deepEqual(state, before);
});

test("A failed trial waits longer each time", () => {
  const state = policy.newState(urls(0, 8));
  check(state, 0, [url(20)], [url(20)]);
  assert.equal(state.relays[url(20)].retry, day(30));
  assert.deepEqual(policy.pickCandidates(state, [url(20)], day(29), 20), []);
  assert.deepEqual(policy.pickCandidates(state, [url(20)], day(30), 20), [url(20)]);
  check(state, 30, [], [url(20)]);
  check(state, 31, [url(20)]);
  assert.equal(state.relays[url(20)].retry, day(91));
});

test("Candidates were in the list first and share no domain", () => {
  const state = policy.newState(urls(0, 8));
  state.relays[url(30)] = { status: "dropped", wasListed: true, drops: 1,
                            retry: day(0), checks: [] };
  assert.deepEqual(
      policy.pickCandidates(state, [url(20), "wss://other.r20.com",
                                    "wss://other.r0.com", url(21)], day(1), 20),
      [url(30), url(20), url(21)]);
});

test("Checking again on a day replaces its result", () => {
  const state = policy.newState(urls(0, 8));
  check(state, 0, [url(0)]);
  check(state, 0);
  assert.deepEqual(state.relays[url(0)].checks,
                   [{ date: day(0), ok: true, kept: true }]);
});
