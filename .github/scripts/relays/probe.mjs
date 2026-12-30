// Checks that a relay carries what Xenia Edge sends, at the rate it sends it.
import { createHash, randomBytes } from "node:crypto";
import { schnorr } from "@noble/curves/secp256k1";
import WebSocket from "ws";

// kSessionListingKind and kSignalKind.
const LISTING_KIND = 35360;
const SIGNAL_KIND = 23360;
// Not a title ID, so nothing takes the listings for a session.
const TITLE = "relaycheck";
// When a listing is published, in seconds. Dark Souls changes its settings this
// often.
const LISTING_TIMES = [0, 5, 21, 26, 42];
const SIGNAL_TIMES = [8, 8.3, 8.6, 9];
const STORED_TIME = 32;
const CLOSE_TIME = 47;
const END_TIME = 53;
// A relay for general use has notes of this many authors among its newest.
const NOTE_KIND = 1;
const NOTES = 100;
const MIN_AUTHORS = 10;
// Late listings are as good as lost.
const MAX_DELAY_MS = 5000;
// Sizes of what is sealed in them.
const LISTING_SIZE = 430;
const SIGNAL_SIZE = 1500;

export const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
export const seconds = () => Math.floor(Date.now() / 1000);

// The ID NIP-01 gives |event|.
export function eventId(event) {
  return createHash("sha256").update(JSON.stringify([
    0, event.pubkey, event.created_at, event.kind, event.tags, event.content,
  ])).digest("hex");
}

export function sign(key, event) {
  event.pubkey = Buffer.from(schnorr.getPublicKey(key)).toString("hex");
  event.id = eventId(event);
  event.sig = Buffer.from(schnorr.sign(event.id, key)).toString("hex");
  return event;
}

// Opens |url|, calling |handler| with each message's parsed array.
export function open(url, handler) {
  return new Promise((resolve, reject) => {
    const socket = new WebSocket(url, {
      handshakeTimeout: 10000, maxPayload: 4 << 20,
    });
    let opened = false;
    socket.on("open", () => {
      opened = true;
      resolve(socket);
    });
    socket.on("error", (error) => reject(new Error(error.message)));
    socket.on("close", () => opened && handler(["DISCONNECTED"]));
    socket.on("message", (data) => {
      let message;
      try {
        message = JSON.parse(data);
      } catch {
        return;
      }
      if (Array.isArray(message)) {
        handler(message);
      }
    });
  });
}

function send(socket, message) {
  if (socket.readyState === WebSocket.OPEN) {
    socket.send(JSON.stringify(message));
  }
}

// What the relay says of itself, NIP-11.
async function information(url) {
  try {
    const response = await fetch(url.replace(/^wss/, "https"), {
      headers: { Accept: "application/nostr+json" },
      signal: AbortSignal.timeout(8000),
    });
    const json = await response.json();
    return json && typeof json === "object" ? json : {};
  } catch {
    return {};
  }
}

// Returns {ok, reason, operator, notes, general, notesPerHour}, the last two of
// what others publish on the relay.
export async function probe(url) {
  const info = await information(url);
  const operator = /^[0-9a-f]{64}$/.test(info.pubkey) ? info.pubkey : undefined;
  const notes = [];
  const authors = new Set();
  let noteCount = 0;
  let oldestNote = Infinity;
  const result = (reason) => ({
    ok: !reason, reason, operator, notes,
    general: authors.size >= MIN_AUTHORS,
    notesPerHour: noteCount &&
        Math.round(noteCount * 3600 / Math.max(1, seconds() - oldestNote)),
  });
  const limits = info.limitation || {};
  for (const limit of ["auth_required", "payment_required"]) {
    if (limits[limit] === true) {
      return result(limit.replace("_", " "));
    }
  }

  const key = randomBytes(32);
  const room = randomBytes(16).toString("hex");
  const session = randomBytes(8).toString("hex");
  const sent = new Map();
  const arrived = new Map();
  const rejections = new Set();
  // The newest listing the relay had stored when asked, by subscription.
  const stored = { during: undefined, after: undefined };
  let disconnects = 0;
  let closed;
  let ending = false;

  const disconnected = () => {
    if (!ending) {
      ++disconnects;
    }
  };
  let publisher, reader;
  try {
    [publisher, reader] = await Promise.all([
      open(url, (message) => {
        if (message[0] === "DISCONNECTED") {
          disconnected();
        } else if (message[0] === "OK" && message[2] === false) {
          rejections.add(String(message[3]).slice(0, 100));
        }
      }),
      open(url, (message) => {
        const [type, name, event] = message;
        if (type === "DISCONNECTED") {
          disconnected();
        } else if (type === "CLOSED" && name === "live") {
          closed = String(event).slice(0, 100);
        } else if (type === "EVENT" && name === "old") {
          if (event?.tags?.some((tag) => tag[0] === "expiration" &&
                                         Number(tag[1]) < seconds() - 60)) {
            notes.push("keeps expired listings");
          }
        } else if (type === "EVENT" && name === "notes") {
          authors.add(event?.pubkey);
          ++noteCount;
          oldestNote = Math.min(oldestNote, event?.created_at);
        } else if (type === "EOSE" && name === "notes") {
          send(reader, ["CLOSE", "notes"]);
        } else if (type === "EVENT" && sent.has(event?.id)) {
          if (name === "live") {
            if (!arrived.has(event.id)) {
              arrived.set(event.id, Date.now() - sent.get(event.id).time);
            }
          } else if (!stored[name] ||
                     event.created_at > stored[name].created_at) {
            stored[name] = event;
          }
        }
      }),
    ]);
  } catch (error) {
    return result(`can't connect: ${error.message}`.slice(0, 120));
  }

  const publish = (kind, tags, content, created_at = seconds()) => {
    const event = sign(key, { created_at, kind, tags, content });
    sent.set(event.id, { time: Date.now(), kind, open: content !== "" });
    send(publisher, ["EVENT", event]);
  };
  const listing = (open) => publish(LISTING_KIND, [
    ["d", session], ["t", TITLE],
    ...(open ? [["slots", "0", "0", "0", "0"]] : []),
    ["expiration", String(seconds() + 180)],
  ], open ? randomBytes(LISTING_SIZE).toString("base64") : "");
  const listings = { kinds: [LISTING_KIND], "#t": [TITLE] };

  send(reader, ["REQ", "live", { ...listings, since: seconds() - 90 },
                { kinds: [SIGNAL_KIND], "#x": [room] }]);
  send(reader, ["REQ", "old",
                { kinds: [LISTING_KIND], until: seconds() - 3600, limit: 1 }]);
  send(reader, ["REQ", "notes", {
    kinds: [NOTE_KIND], since: seconds() - 24 * 60 * 60, limit: NOTES,
  }]);
  await sleep(1000);

  const search = (name) =>
      send(reader, ["REQ", name, { ...listings, since: seconds() - 90 }]);
  const steps = [
    ...LISTING_TIMES.map((time) => [time, () => listing(true)]),
    ...SIGNAL_TIMES.map((time) => [time, () => publish(
        SIGNAL_KIND, [["x", room]],
        randomBytes(SIGNAL_SIZE).toString("base64"))]),
    [STORED_TIME, () => search("during")],
    [CLOSE_TIME, () => listing(false)],
    [CLOSE_TIME + 3, () => search("after")],
    [END_TIME, () => {}],
  ].sort((a, b) => a[0] - b[0]);
  const start = Date.now();
  for (const [time, step] of steps) {
    await sleep(Math.max(0, start + time * 1000 - Date.now()));
    step();
  }
  ending = true;
  publisher.terminate();
  reader.terminate();

  const missing = (matches) => [...sent].filter(([id, event]) =>
      matches(event) && !(arrived.get(id) <= MAX_DELAY_MS)).length;
  const lostListings =
      missing((event) => event.kind === LISTING_KIND && event.open);
  const lostSignals = missing((event) => event.kind === SIGNAL_KIND);
  const lostClose =
      missing((event) => event.kind === LISTING_KIND && !event.open);
  const reasons = [];
  if (rejections.size) {
    reasons.push(`rejected: ${[...rejections].join(", ")}`);
  }
  if (closed !== undefined) {
    reasons.push(`closed the subscription: ${closed}`);
  }
  if (disconnects) {
    reasons.push("disconnected");
  }
  if (lostListings) {
    reasons.push(`lost ${lostListings} of ${LISTING_TIMES.length} listings`);
  }
  if (lostSignals) {
    reasons.push(`lost ${lostSignals} of ${SIGNAL_TIMES.length} signals`);
  }
  if (lostClose) {
    reasons.push("lost the close");
  }
  if (!stored.during) {
    reasons.push("doesn't store listings");
  }
  // Having nothing left is fine.
  if (stored.after && stored.after.content !== "") {
    reasons.push("still offers the closed listing");
  }
  notes.push(`${noteCount && result().notesPerHour} notes/h, ` +
             `${authors.size} authors`);
  const delays = [...arrived.values()].sort((a, b) => a - b);
  if (delays.length) {
    notes.push(`${delays[delays.length >> 1]} ms`);
  }
  return result(reasons.join("; "));
}
