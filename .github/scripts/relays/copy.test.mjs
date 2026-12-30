import assert from "node:assert/strict";
import { randomBytes } from "node:crypto";
import { once } from "node:events";
import { after, test } from "node:test";
import { WebSocketServer } from "ws";
import { copyRecords, share } from "./copy.mjs";
import { seconds, sign } from "./probe.mjs";

const TITLE = "ABCD1234";
const now = seconds();
const servers = [];
after(() => servers.forEach((server) => {
  server.clients.forEach((client) => client.terminate());
  server.close();
}));

const tagOf = (event, name) => event.tags.find((tag) => tag[0] === name)?.[1];
const address = (event) => event.kind >= 30000
    ? `${event.kind}:${event.pubkey}:${tagOf(event, "d")}` : event.id;

// A relay that holds |events|, sends at most |page| of them at once and refuses
// what |refuse| gives a reason for.
async function relay(events = [], { page = 500, refuse = () => undefined,
                                    closes = false } = {}) {
  const server = new WebSocketServer({ port: 0, host: "127.0.0.1" });
  servers.push(server);
  await once(server, "listening");
  const held = new Map(events.map((event) => [event.id, event]));
  const got = [];
  server.on("connection", (socket) => socket.on("message", (data) => {
    const [type, name, filter] = JSON.parse(data);
    const reply = (...message) => socket.send(JSON.stringify(message));
    if (type === "REQ" && closes) {
      reply("CLOSED", name, "auth-required: sign in");
    } else if (type === "REQ") {
      [...held.values()].filter((event) =>
          filter.kinds.includes(event.kind) &&
          event.created_at <= (filter.until ?? Infinity) &&
          (!filter["#k"] || filter["#k"].includes(tagOf(event, "k"))))
          .sort((a, b) => b.created_at - a.created_at)
          .slice(0, Math.min(page, filter.limit))
          .forEach((event) => reply("EVENT", name, event));
      reply("EOSE", name);
    } else if (type === "EVENT") {
      const reason = refuse(name);
      got.push(name);
      if (!reason) {
        held.set(name.id, name);
      }
      reply("OK", name.id, !reason, reason ?? "");
    }
  }));
  return {
    url: `ws://127.0.0.1:${server.address().port}`, got, held,
    ids: () => got.map((event) => event.id).sort(),
  };
}

const newKey = () => randomBytes(32);
const score = (over = {}, key = newKey()) => sign(key, {
  created_at: now - 1000, kind: 33537,
  tags: [["d", "00000001"], ["t", TITLE]],
  content: JSON.stringify({ view: "Best", gamertag: "A", columns: [] }),
  ...over,
});
const post = (over = {}, key = newKey()) => sign(key, {
  created_at: now - 1000, kind: 3536,
  tags: [["t", TITLE], ["y", "message"], ["z", "1"]], content: "sealed", ...over,
});
const deletion = (event, key, over = {}) => sign(key, {
  created_at: now - 500, kind: 5,
  tags: [event.kind >= 30000 ? ["a", address(event)] : ["e", event.id],
         ["k", String(event.kind)]],
  content: "", ...over,
});
const ids = (...events) => events.map((event) => event.id).sort();
const copy = (relays, { sources = [], last, dryRun } = {}) => copyRecords(
    relays.map((each) => each.url), sources.map((each) => each.url), last,
    dryRun);

test("Relays get the records they lack", async () => {
  const [a, b, c] = [score(), post(), score({ content: "" })];
  const [one, two, old] = [await relay([a]), await relay([b]), await relay([c])];
  const { results, records } = await copy([one, two], { sources: [old] });
  assert.deepEqual(one.ids(), ids(b, c));
  assert.deepEqual(two.ids(), ids(a, c));
  assert.deepEqual(old.got, []);
  assert.deepEqual(results[one.url],
      { reason: undefined, kept: false, note: "had 1 of 3 records, got 2" });
  assert.deepEqual(records.relays, [one.url, two.url]);
  assert.deepEqual(records.ids, ids(a, b, c).map((id) => id.slice(0, 16)));
  const again = await copy([one, two], { last: records });
  assert.equal(one.got.length, 2);
  assert.deepEqual(again.results[one.url],
      { reason: undefined, kept: true, note: "has 3 of 3 records" });
});

test("Only the newest version of a record is copied", async () => {
  const key = newKey();
  const older = score({ created_at: now - 2000 }, key);
  const newer = score({}, key);
  const same = [score({ content: "" }, key), newer]
      .sort((a, b) => (a.id < b.id ? -1 : 1));
  const [one, two, three] = [await relay([older]), await relay([newer]), await relay(same)];
  await copy([one, two, three]);
  assert.deepEqual(one.ids(), [same[0].id]);
  assert.deepEqual(two.ids(), same[0] === newer ? [] : [same[0].id]);
  assert.deepEqual(three.got, []);
});

test("Deleted records are taken off the relays that still have them", async () => {
  const [key, recordKey] = [newKey(), newKey()];
  const gone = post({}, key);
  const record = (created_at) => sign(recordKey, {
    created_at, kind: 33536, tags: [["d", "deaths"], ["t", TITLE]], content: "00",
  });
  const takenBack = record(now - 1000);
  const back = record(now - 100);
  const [byId, byAddress] = [deletion(gone, key), deletion(takenBack, recordKey)];
  // Only its author can delete a record.
  const kept = post();
  const others = deletion(kept, newKey());
  const standing = score();
  const othersToo = deletion(standing, newKey());
  const [one, two, three] = [await relay([gone, takenBack, kept, standing]),
                             await relay([byId, byAddress, others, othersToo]),
                             await relay()];
  await copy([one, two, three]);
  assert.deepEqual(one.ids(), ids(byId, byAddress));
  assert.deepEqual(two.ids(), ids(kept, standing));
  assert.deepEqual(three.ids(), ids(kept, standing));
  // One made after its deletion is a new one.
  const [four, five] = [await relay([back, byAddress]), await relay()];
  await copy([four, five]);
  assert.deepEqual(five.ids(), ids(back));
  // Also off those that lack nothing.
  const [six, seven] = [await relay([gone, kept]), await relay([byId, kept])];
  await copy([six, seven]);
  assert.deepEqual(six.ids(), ids(byId));
  assert.deepEqual(seven.got, []);
});

test("What isn't a record of Xenia Edge isn't copied", async () => {
  const good = [score(), post({ tags: [["t", TITLE], ["y", "a"],
                                       ["expiration", String(now + 200000)]] })];
  const forged = { ...score(), content: "" };
  const unsigned = { ...score(), sig: score().sig };
  const renamed = { ...score(), pubkey: score().pubkey };
  const bad = [
    forged, unsigned, renamed,
    score({ created_at: now + 5000 }),
    score({ tags: [["d", "1"], ["t", TITLE]] }),
    score({ tags: [["d", "00000001"], ["t", "game"]] }),
    score({ tags: [["d", "00000001"]] }),
    score({ content: "hello" }), score({ content: "null" }),
    score({ content: '{"view":"Best"}' }),
    score({ content: JSON.stringify({ view: "Best", gamertag: "A", columns: [],
                                      more: "x".repeat(70000) }) }),
    post({ tags: [["t", TITLE]] }),
    post({ tags: [["t", TITLE], ["y", "a"], ["expiration", String(now + 600)]] }),
    { ...post(), tags: "none" }, { id: "x" }, null,
  ];
  const [one, two] = [await relay(good), await relay()];
  bad.forEach((event, i) => one.held.set(i, event ?? { kind: 3536, created_at: 1 }));
  await copy([one, two]);
  assert.deepEqual(two.ids(), ids(...good));
});

test("Reads relays that send few records at once", async () => {
  const events = Array.from({ length: 12 }, (_, i) =>
      post({ created_at: now - 100 - (i >> 1) }));
  const [one, two] = [await relay(events, { page: 3 }), await relay()];
  const { results } = await copy([one, two]);
  assert.deepEqual(two.ids(), ids(...events));
  assert.equal(results[one.url].note, "has 12 of 12 records");
  // One second with more than that doesn't hide the ones before.
  const [older, busy] = [post({ created_at: now - 200 }),
                         Array.from({ length: 5 }, () => post())];
  const [three, four] = [await relay([older, ...busy.map((event) =>
                             ({ ...event, created_at: now - 100 }))], { page: 3 }),
                         await relay()];
  await copy([three, four]);
  assert.deepEqual(four.ids(), ids(older));
});

test("A relay that refuses records fails", async () => {
  const events = [score(), post(), post()];
  const reason = "blocked: Country not allowed";
  const [one, two] = [await relay(events), await relay([], { refuse: () => reason })];
  const { results, records } = await copy([one, two]);
  assert.equal(results[two.url].reason, `refused 3 of 3 records: ${reason}`);
  assert.deepEqual(records.relays, [one.url]);
});

test("Refusing what a relay has newer or was told to delete is fine", async () => {
  const events = [score(), post(), post()];
  const reasons = ["replaced: have newer event", "duplicate: have it",
                   "deleted: user requested deletion"];
  const [one, two] = [await relay(events),
                      await relay([], { refuse: () => reasons.pop() })];
  const { results, records } = await copy([one, two]);
  assert.equal(results[two.url].reason, undefined);
  assert.deepEqual(records.relays, [one.url, two.url]);
});

test("Stops sending to a relay that asks for it", async () => {
  const [one, two] = [await relay([post(), post(), post(), post(), post(), post()]),
                      await relay([], { refuse: () => "rate-limited: slow down" })];
  const { results } = await copy([one, two]);
  assert.ok(two.got.length <= 2);
  assert.equal(results[two.url].reason,
               "refused 6 of 6 records: rate-limited: slow down");
});

test("A relay that lost records fails", async () => {
  const events = Array.from({ length: 10 }, () => post());
  const [one, two] = [await relay(events), await relay(events)];
  const { records } = await copy([one, two]);
  two.held.delete(events[3].id);
  // Never copied to any relay, so not lost.
  const late = score({ created_at: now - 90000 });
  one.held.set(late.id, late);
  const { results } = await copy([one, two], { last: records });
  assert.equal(results[one.url].reason, undefined);
  assert.equal(results[one.url].kept, true);
  assert.equal(results[two.url].reason, "lost 1 of 10 records");
  assert.equal(results[two.url].kept, false);
  assert.deepEqual(two.ids(), ids(events[3], late));
  // It can't lose what it wasn't given.
  const { results: fresh } = await copy(
      [one, await relay()], { last: { ...records, relays: [one.url] } });
  assert.deepEqual(Object.values(fresh).map((result) => result.reason),
                   [undefined, undefined]);
});

test("A relay that can't be read gets nothing", async () => {
  const [one, two] = [await relay([post()]), await relay([], { closes: true })];
  const gone = { url: "ws://127.0.0.1:1" };
  const { results, records } = await copy([one, two, gone], { sources: [gone] });
  assert.equal(results[two.url].reason,
               "can't read its records: auth-required: sign in");
  assert.match(results[gone.url].reason, /^can't read its records: .*REFUSED/);
  assert.deepEqual(two.got, []);
  assert.deepEqual(records.relays, [one.url]);
});

test("A dry run copies nothing", async () => {
  const [one, two] = [await relay([post(), score()]), await relay()];
  const { results } = await copy([one, two], { dryRun: true });
  assert.deepEqual(two.got, []);
  assert.deepEqual(results[two.url],
      { reason: undefined, kept: false, note: "has 0 of 2 records, would get 2" });
});

test("Games share what a relay gets in a run", () => {
  const event = (title, created_at) => ({ created_at, tags: [["t", title]] });
  const flood = Array.from({ length: 50 }, (_, i) => event("A", i));
  const few = [event("B", 300), event("B", 200), event("C", 400)];
  const picked = share([...flood, ...few], 10);
  assert.equal(picked.length, 10);
  assert.ok(few.every((each) => picked.includes(each)));
  assert.deepEqual(picked.filter((each) => tagOf(each, "t") === "A")
                       .map((each) => each.created_at), [0, 1, 2, 3, 4, 5, 6]);
  assert.equal(share(few, 10).length, 3);
});
