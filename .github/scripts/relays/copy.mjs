// Copies the records Xenia Edge stores on relays to those that lack them, so
// none are lost as the list changes, and tells which relays keep them.
import { schnorr } from "@noble/curves/secp256k1";
import { eventId, open, seconds, sleep } from "./probe.mjs";

// kPostKind, kRecordKind, kStandingKind and kDeletionKind.
const POST_KIND = 3536;
const RECORD_KIND = 33536;
const STANDING_KIND = 33537;
const DELETION_KIND = 5;
const KINDS = [POST_KIND, RECORD_KIND, STANDING_KIND];
const TITLE_ID = /^[0-9A-F]{8}$/;
// Most relays refuse larger ones.
const MAX_SIZE = 64 << 10;
// Records dated further ahead than this are ignored, in seconds.
const MAX_AHEAD = 60;
// Those that expire sooner aren't worth copying, in seconds.
const MIN_LEFT = 24 * 60 * 60;

// How many a relay gets in a run, and how often.
const MAX_COPIES = 1000;
const INTERVAL_MS = 200;
const PAGE = 500;
const MAX_READ_MS = 120000;
const ANSWER_MS = 15000;
// The part of the records a relay may lose or refuse.
const TOLERATED = 0.05;
// The records of a run that the next one looks for, by the start of their IDs.
const SAMPLE = 500;
const ID_LENGTH = 16;
// Why relays refuse what they have no use for.
const NOT_NEEDED = /^(duplicate|replaced|deleted):/;

const tag = (event, name) => event.tags.find((t) => t[0] === name)?.[1];
const isReplaceable = (event) => event.kind >= 30000 && event.kind < 40000;
const address = (event) =>
    `${event.kind}:${event.pubkey}:${tag(event, "d") ?? ""}`;

function isGenuine(event) {
  try {
    return event.tags.every((t) => Array.isArray(t) &&
                                   t.every((s) => typeof s === "string")) &&
           Number.isInteger(event.created_at) &&
           Buffer.byteLength(JSON.stringify(event)) <= MAX_SIZE &&
           eventId(event) === event.id &&
           schnorr.verify(event.sig, event.id, event.pubkey);
  } catch {
    return false;
  }
}

function isStanding(content) {
  // An empty one resets the player.
  if (!content) {
    return true;
  }
  try {
    const { view, gamertag, columns } = JSON.parse(content);
    return typeof view === "string" && typeof gamertag === "string" &&
           Array.isArray(columns);
  } catch {
    return false;
  }
}

// Whether |event| is a record to copy at |time|.
function isRecord(event, time) {
  const expiration = tag(event, "expiration");
  if (!KINDS.includes(event.kind) || !TITLE_ID.test(tag(event, "t")) ||
      event.created_at > time + MAX_AHEAD ||
      (expiration !== undefined && !(Number(expiration) > time + MIN_LEFT))) {
    return false;
  }
  switch (event.kind) {
    case POST_KIND:
      return !!tag(event, "y");
    case RECORD_KIND:
      return !!tag(event, "d");
    default:
      return TITLE_ID.test(tag(event, "d")) && isStanding(event.content);
  }
}

// Opens |url| to ask for a page of events at a time or publish some.
async function connect(url) {
  // What waits for an answer, by subscription or event ID.
  const waiting = new Map();
  let count = 0;
  const settle = (name, error) => {
    const { timer, events, resolve, reject } = waiting.get(name);
    clearTimeout(timer);
    waiting.delete(name);
    if (error === undefined) {
      resolve(events);
    } else {
      reject(new Error(error));
    }
  };
  const socket = await open(url, ([type, name, ...rest]) => {
    if (type === "DISCONNECTED") {
      [...waiting.keys()].forEach((each) => settle(each, "disconnected"));
    } else if (!waiting.has(name)) {
      return;
    } else if (type === "EVENT") {
      waiting.get(name).events.push(rest[0]);
    } else if (type === "EOSE") {
      socket.send(JSON.stringify(["CLOSE", name]));
      settle(name);
    } else if (type === "CLOSED") {
      settle(name, String(rest[0]));
    } else if (type === "OK") {
      settle(name, rest[0] === true || NOT_NEEDED.test(rest[1])
                       ? undefined : String(rest[1]));
    }
  });
  const send = (name, message) => new Promise((resolve, reject) => {
    waiting.set(name, {
      events: [], resolve, reject,
      timer: setTimeout(() => settle(name, "no answer"), ANSWER_MS),
    });
    if (socket.readyState === socket.OPEN) {
      socket.send(JSON.stringify(message));
    } else {
      settle(name, "disconnected");
    }
  });
  return {
    request(filter) {
      const name = String(++count);
      return send(name, ["REQ", name, { ...filter, limit: PAGE }]);
    },
    publish: (event) => send(event.id, ["EVENT", event]),
    close: () => socket.terminate(),
  };
}

// Reads what |url| holds into |events|, by ID. Gives the IDs of all it sent
// and the error that kept it from sending the rest, if any.
async function read(url, events) {
  const ids = new Set();
  const deadline = Date.now() + MAX_READ_MS;
  let relay;
  try {
    relay = await connect(url);
    for (const filter of [{ kinds: KINDS },
                          { kinds: [DELETION_KIND], "#k": KINDS.map(String) }]) {
      for (let until;;) {
        const page = (await relay.request(
            until === undefined ? filter : { ...filter, until }))
            .filter((event) => typeof event?.id === "string" &&
                               Number.isInteger(event.created_at));
        let fresh = false;
        let oldest = Infinity;
        for (const event of page) {
          fresh ||= !ids.has(event.id);
          oldest = Math.min(oldest, event.created_at);
          ids.add(event.id);
          if (!events.has(event.id) && isGenuine(event)) {
            events.set(event.id, event);
          }
        }
        // More may be left of the oldest second, unless there was nothing new.
        const next = oldest - (fresh ? 0 : 1);
        if (!page.length || next === until) {
          break;
        }
        if (Date.now() > deadline) {
          throw new Error("too slow");
        }
        until = next;
      }
    }
    return { ids };
  } catch (error) {
    return { ids, error: error.message };
  } finally {
    relay?.close();
  }
}

// Finds the deletion among |events| of a given one, if any.
function deletions(events) {
  const found = new Map();
  for (const event of events) {
    if (event.kind !== DELETION_KIND) {
      continue;
    }
    for (const [name, value] of event.tags) {
      // Only an author can delete their records.
      const key = name === "e" ? `${event.pubkey}:${value}`
          : name === "a" && value?.split(":")[1] === event.pubkey ? value
          : undefined;
      if (key && !(found.get(key)?.created_at >= event.created_at)) {
        found.set(key, event);
      }
    }
  }
  return (event) => {
    const byAddress = isReplaceable(event) && found.get(address(event));
    return found.get(`${event.pubkey}:${event.id}`) ??
           (byAddress && byAddress.created_at >= event.created_at ? byAddress
                                                                  : undefined);
  };
}

// The newest version of each record among |events| that isn't deleted.
function current(events, deletionOf) {
  const time = seconds();
  const newest = new Map();
  for (const event of events) {
    if (!isRecord(event, time) || deletionOf(event)) {
      continue;
    }
    const key = isReplaceable(event) ? address(event) : event.id;
    const kept = newest.get(key);
    // NIP-01 keeps the newest, then the lowest ID.
    if (!kept || event.created_at > kept.created_at ||
        (event.created_at === kept.created_at && event.id < kept.id)) {
      newest.set(key, event);
    }
  }
  return [...newest.values()];
}

// Up to |limit| of |records|, shared evenly between titles and the oldest
// first, so that flooding one doesn't hold up the others.
export function share(records, limit) {
  const titles = [...Map.groupBy(
      records.toSorted((a, b) => a.created_at - b.created_at),
      (event) => tag(event, "t")).values()];
  const picked = [];
  const count = Math.min(limit, records.length);
  for (let i = 0; picked.length < count; ++i) {
    for (const title of titles) {
      if (i < title.length && picked.length < count) {
        picked.push(title[i]);
      }
    }
  }
  return picked;
}

// Sends |events| to |url|. Gives why it didn't take some, by their IDs.
async function publish(url, events) {
  const refused = new Map();
  if (!events.length) {
    return refused;
  }
  let stopped;
  try {
    const relay = await connect(url);
    const answers = [];
    for (const event of events) {
      if (stopped) {
        refused.set(event.id, stopped);
        continue;
      }
      answers.push(relay.publish(event).catch(({ message }) => {
        refused.set(event.id, message);
        if (/^(rate-limited|disconnected)/.test(message)) {
          stopped = message;
        }
      }));
      await sleep(INTERVAL_MS);
    }
    await Promise.all(answers);
    relay.close();
  } catch (error) {
    events.forEach(({ id }) => refused.set(id, error.message));
  }
  return refused;
}

function mostCommon(values) {
  const counts = new Map();
  values.forEach((value) => counts.set(value, (counts.get(value) ?? 0) + 1));
  return [...counts].sort((a, b) => b[1] - a[1])[0]?.[0];
}

// Copies the records on |urls| and |sources| to those of |urls| that lack them,
// which a dry run only counts. |last| is what the run before gave as records.
// Gives {reason, kept, note} for each of |urls|: why it fails if it does,
// whether it still has what it held after that run, and what to tell.
export async function copyRecords(urls, sources, last, dryRun) {
  const events = new Map();
  const relays = new Map(await Promise.all(
      [...new Set([...urls, ...sources])]
          .map(async (url) => [url, await read(url, events)])));
  const deletionOf = deletions(events.values());
  const records = current(events.values(), deletionOf);
  const sample = new Set(last?.ids);
  const before = records.filter(({ id }) => sample.has(id.slice(0, ID_LENGTH)));
  const full = [];

  const results = Object.fromEntries(await Promise.all(urls.map(async (url) => {
    const { ids, error } = relays.get(url);
    if (error) {
      return [url, { reason: `can't read its records: ${error}`, kept: false }];
    }
    const reasons = [];
    const known = before.length > 0 && !!last.relays.includes(url);
    const lost = before.filter(({ id }) => !ids.has(id)).length;
    const lostMany = known && lost > before.length * TOLERATED;
    if (lostMany) {
      reasons.push(`lost ${lost} of ${before.length} records`);
    }

    const missing = records.filter(({ id }) => !ids.has(id));
    const copies = share(missing, MAX_COPIES);
    const held = `${records.length - missing.length} of ${records.length} records`;
    let note = `has ${held}`;
    if (dryRun && copies.length) {
      note += `, would get ${copies.length}`;
    }
    if (!dryRun) {
      // Those of what the relay should have deleted go first.
      const overdue = new Set([...ids].map((id) => events.get(id))
          .map((event) => event && deletionOf(event))
          .filter((event) => event && !ids.has(event.id)));
      const refused = await publish(
          url, [...[...overdue].slice(0, MAX_COPIES), ...copies]);
      const refusals = copies.map(({ id }) => refused.get(id))
          .filter((reason) => reason !== undefined);
      if (copies.length) {
        note = `had ${held}, got ${copies.length - refusals.length}`;
      }
      if (refusals.length > records.length * TOLERATED) {
        reasons.push(`refused ${refusals.length} of ${copies.length} ` +
                     `records: ${mostCommon(refusals)}`);
      } else if (copies.length === missing.length) {
        full.push(url);
      }
    }
    return [url, {
      reason: reasons.join("; ") || undefined, kept: known && !lostMany, note,
    }];
  })));
  return {
    results,
    records: {
      ids: records.map(({ id }) => id.slice(0, ID_LENGTH)).sort()
          .slice(0, SAMPLE),
      relays: urls.filter((url) => full.includes(url)),
    },
  };
}
