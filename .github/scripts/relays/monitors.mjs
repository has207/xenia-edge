// Finds relays through the monitors that report on them, NIP-66.
import { open } from "./probe.mjs";

const MONITOR_RELAYS = [
  "wss://relay.nostr.watch", "wss://relaypag.es",
  "wss://monitorlizard.nostr1.com",
];
const REPORT_KIND = 30166;
const PAGE = 500;
const MAX_PAGES = 60;
const TIMEOUT_MS = 40000;
// What a relay may require, in its reports' R tags.
const UNWANTED = new Set(["auth", "payment", "writes", "pow"]);
const RELAY_URL = /^wss:\/\/(?=[^/]*[a-z])[a-z0-9-]+(\.[a-z0-9-]+)+(:\d+)?$/;

async function reports(url, since) {
  const events = new Map();
  const deadline = Date.now() + TIMEOUT_MS;
  let ended = () => {};
  let oldest;
  let socket;
  try {
    socket = await open(url, (message) => {
      if (message[0] === "EVENT" && Array.isArray(message[2]?.tags)) {
        events.set(message[2].id, message[2]);
        oldest = Math.min(oldest ?? Infinity, message[2].created_at);
      } else if (["EOSE", "CLOSED", "DISCONNECTED"].includes(message[0])) {
        ended(message[0] === "EOSE");
      }
    });
    for (let page = 0; page < MAX_PAGES && Date.now() < deadline; ++page) {
      const before = events.size;
      const more = await new Promise((resolve) => {
        const timer = setTimeout(() => resolve(false), deadline - Date.now());
        ended = (ok) => {
          clearTimeout(timer);
          resolve(ok);
        };
        socket.send(JSON.stringify(["REQ", "reports", {
          kinds: [REPORT_KIND], since, limit: PAGE,
          ...(oldest === undefined ? {} : { until: oldest }),
        }]));
      });
      if (!more || events.size === before) {
        break;
      }
    }
  } catch (error) {
    console.log(`${url}: ${error.message}`);
  }
  socket?.terminate();
  return events;
}

// The relays anyone may use that monitors reported in the last day, those most
// monitors reach first and otherwise in random order.
export async function findRelays() {
  const since = Math.floor(Date.now() / 1000) - 24 * 60 * 60;
  const found = new Map();
  const all = await Promise.all(
      MONITOR_RELAYS.map((url) => reports(url, since)));
  for (const event of new Map(all.flatMap((events) => [...events])).values()) {
    const values = (name) => event.tags
        .filter((tag) => Array.isArray(tag) && tag[0] === name)
        .map((tag) => tag[1]);
    const url = String(values("d")[0]).toLowerCase().replace(/\/$/, "");
    if (!RELAY_URL.test(url)) {
      continue;
    }
    const relay = found.get(url) || { monitors: new Set(), wanted: true };
    relay.monitors.add(event.pubkey);
    relay.wanted &&= !values("R").some((value) => UNWANTED.has(value));
    found.set(url, relay);
  }
  return [...found].filter(([, relay]) => relay.wanted)
      .map(([url, relay]) => ({
        url, order: relay.monitors.size + Math.random(),
      }))
      .sort((a, b) => b.order - a.order)
      .map((relay) => relay.url);
}
