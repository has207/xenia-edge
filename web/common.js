"use strict";
// What the pages that read Xenia Edge's Nostr relays share.

// The relays Xenia Edge publishes to, its network_nostr_relays default.
const RELAYS = [
  "wss://nos.lol", "wss://nostr.mom", "wss://offchain.pub",
  "wss://nostr.bitcoiner.social", "wss://relay.nostr.net", "wss://yabu.me",
  "wss://relay.ditto.pub", "wss://relay.snort.social",
];
// The title names and cover art Xenia Edge's game library uses. x360db keeps
// each game's art under its primary title ID.
const TITLE_NAMES =
    "https://raw.githubusercontent.com/xenia-manager/x360db/main/games.json";
const COVER_ART = [
  "https://xenia-manager.github.io/x360db/titles/{id}/artwork/boxart.jpg",
  "https://raw.githubusercontent.com/xenia-manager/x360db/main/titles/{id}/artwork/boxart.jpg",
];
// Events dated further ahead than this are ignored.
const AHEAD_SECONDS = 60;
// What the title servers built into Xenia Edge post, RelayStore's kPostKind.
const POST_KIND = 3536;
// Labels (NIP-32) the posts that show their author still plays, as
// RelayStore's kPlaying.
const PLAYING = "playing";
// Such posts last this long at most, as RelayStore's kLongestPlaying.
const LONGEST_PLAYING = 10 * 60;

// Relays answer a request with at most a page of events, the older ones asked
// for with the next.
const PAGE = 500;
const MAX_PAGES = 40;

const names = {};
// Title ID to the primary one x360db files the game under.
const primaries = {};
// Kept across renders so the art isn't fetched again.
const covers = new Map();
const sockets = new Map();
// The relays that sent all they hold of what read() asked for.
const loaded = new Set();

const now = () => Date.now() / 1000;

function tag(event, name) {
  return event.tags.find((t) => Array.isArray(t) && t[0] === name);
}

// Until when |event|, a title server's post, shows its author still plays,
// undefined for one that doesn't.
function playingUntil(event) {
  const expiration = tag(event, "expiration")?.[1];
  if (tag(event, "l")?.[1] !== PLAYING || !Number.isInteger(event.created_at) ||
      !/^[0-9]{1,15}$/.test(expiration ?? "")) {
    return undefined;
  }
  const until = Number(expiration);
  return until <= event.created_at + LONGEST_PLAYING ? until : undefined;
}

// |text| cut to |length| characters.
function clip(text, length) {
  const characters = Array.from(text);
  return characters.length > length
      ? characters.slice(0, length - 1).join("") + "…" : text;
}

function cell(row, text, className) {
  const td = row.insertCell();
  td.textContent = text;
  if (className) {
    td.className = className;
  }
  return td;
}

// A table headed by |columns| of [text, className].
function table(columns, className) {
  const element = document.createElement("table");
  if (className) {
    element.className = className;
  }
  const head = element.createTHead().insertRow();
  for (const [text, columnClass] of columns) {
    const th = document.createElement("th");
    th.textContent = text;
    if (columnClass) {
      th.className = columnClass;
    }
    head.append(th);
  }
  return element;
}

// How long it's been since |since|, to the minute.
function duration(since) {
  const minutes = Math.max(0, Math.floor((now() - since) / 60));
  const hours = Math.floor(minutes / 60);
  if (!hours) {
    return `${minutes} min`;
  }
  return hours < 24 ? `${hours} h ${minutes % 60} min`
                    : `${Math.floor(hours / 24)} d ${hours % 24} h`;
}

const plural = (count, word) => `${count} ${word}${count === 1 ? "" : "s"}`;
const ago = (time) => now() - time < 60 ? "just now" : `${duration(time)} ago`;

function stat(value, label) {
  const element = document.createElement("div");
  element.className = "stat";
  const b = document.createElement("b");
  b.textContent = value;
  const span = document.createElement("span");
  span.textContent = label;
  element.append(b, span);
  return element;
}

function empty(text) {
  const element = document.createElement("div");
  element.className = "empty";
  element.textContent = text;
  return element;
}

// The title's cover art, falling back through COVER_ART, or a blank box.
function cover(id) {
  let img = covers.get(id);
  if (!img) {
    img = document.createElement("img");
    img.className = "cover";
    img.alt = "";
    img.loading = "lazy";
    covers.set(id, img);
  }
  const primary = primaries[id];
  if (primary && !img.dataset.source) {
    let source = 0;
    img.dataset.source = String(source);
    img.onerror = () => {
      if (++source < COVER_ART.length) {
        img.src = COVER_ART[source].replace("{id}", primary);
      } else {
        img.removeAttribute("src");
        img.onerror = null;
      }
    };
    img.src = COVER_ART[0].replace("{id}", primary);
  }
  return img;
}

// Fills |names| and |primaries|, then calls |loaded|.
function loadTitles(loaded) {
  fetch(TITLE_NAMES)
      .then((response) => (response.ok ? response.json() : []))
      .then((games) => {
        for (const game of games) {
          const title = (game.title || "").trim();
          if (typeof game.id !== "string" || game.id.length !== 8) {
            continue;
          }
          const primary = game.id.toUpperCase();
          for (const id of [game.id, ...(game.alternative_id || [])]) {
            if (typeof id === "string" && id.length === 8) {
              if (title) {
                names[id.toUpperCase()] ??= title;
              }
              primaries[id.toUpperCase()] ??= primary;
            }
          }
        }
        loaded();
      })
      .catch(() => {});
}

// Keeps a socket open to |url|, opening it again a while after it closes.
// |handlers| has open(socket), message(data) with each relay message parsed,
// and close().
function connect(url, handlers, delay = 1000) {
  const socket = new WebSocket(url);
  sockets.set(url, socket);
  socket.onopen = () => handlers.open(socket);
  socket.onmessage = (message) => {
    let data;
    try {
      data = JSON.parse(message.data);
    } catch {
      return;
    }
    if (Array.isArray(data)) {
      // Back to the shortest wait once the relay answers, not when it only
      // takes the socket.
      if (data[0] === "EVENT" || data[0] === "EOSE") {
        delay = 1000;
      }
      handlers.message(data);
    }
  };
  socket.onclose = () => {
    handlers.close();
    setTimeout(() => connect(url, handlers, Math.min(delay * 2, 60000)), delay);
  };
}

const isEvent = (event) =>
    !!event && Array.isArray(event.tags) && typeof event.id === "string" &&
    typeof event.pubkey === "string" && typeof event.content === "string" &&
    Number.isInteger(event.created_at) &&
    event.created_at <= now() + AHEAD_SECONDS;

// Reads all that the relays hold of |filters|, which has a filter for each
// request by its name, and what they get from then on. |handlers| has
// received(event, url), changed() when |loaded| or a connection does, and
// maybe closed(url). Gives a function that reads other filters instead over the
// same connections, named unlike the ones before.
function read(filters, handlers) {
  const starts = RELAYS.map((url) => {
    // What the relay is still sending pages of.
    const pages = new Map();
    // Asks for what |name| reads up to |until|, all when undefined.
    const request = (socket, name, until) => {
      const page = pages.get(name) || { number: 0, seen: new Set() };
      pages.set(name, { number: page.number + 1, seen: page.seen, until,
                        fresh: false, oldest: Infinity });
      const filter = { ...filters[name], limit: PAGE };
      if (until !== undefined) {
        filter.until = until;
      }
      socket.send(JSON.stringify(["REQ", name, filter]));
    };
    const finish = (name) => {
      pages.delete(name);
      if (!pages.size) {
        loaded.add(url);
      }
      handlers.changed();
    };
    const start = (socket) => {
      const since = Math.floor(now());
      socket.send(JSON.stringify(["REQ", "live", ...Object.values(filters)
          .map((filter) => ({ ...filter, since }))]));
      for (const name of Object.keys(filters)) {
        request(socket, name);
      }
      handlers.changed();
    };
    connect(url, {
      open: start,
      message([type, name, event]) {
        const page = pages.get(name);
        if (type === "EVENT") {
          if (page && Number.isInteger(event?.created_at)) {
            page.oldest = Math.min(page.oldest, event.created_at);
            if (!page.seen.has(event.id)) {
              page.seen.add(event.id);
              page.fresh = true;
            }
          }
          if (isEvent(event)) {
            handlers.received(event, url);
          }
        } else if (type === "EOSE" && page) {
          // A page that brought anything may have more behind it, even of its
          // oldest second. Without anything new it met more of that second than
          // it holds, so the next leaves it out.
          const until = page.oldest - (page.fresh ? 0 : 1);
          if (Number.isFinite(until) && until !== page.until &&
              page.number < MAX_PAGES) {
            request(sockets.get(url), name, until);
          } else {
            sockets.get(url).send(JSON.stringify(["CLOSE", name]));
            finish(name);
          }
        } else if (type === "CLOSED" && page) {
          finish(name);
        }
      },
      close() {
        pages.clear();
        loaded.delete(url);
        handlers.closed?.(url);
        handlers.changed();
      },
    });
    return () => {
      const socket = sockets.get(url);
      // One that isn't open starts with them once it is.
      if (socket.readyState === WebSocket.OPEN) {
        for (const name of pages.keys()) {
          socket.send(JSON.stringify(["CLOSE", name]));
        }
        pages.clear();
        loaded.delete(url);
        start(socket);
      }
    };
  });
  return (others) => {
    filters = others;
    starts.forEach((start) => start());
  };
}

// Whether read() still waits for a relay.
const loading = () => RELAYS.some((url) =>
    !loaded.has(url) && sockets.get(url)?.readyState !== WebSocket.CLOSED);

function connectedText() {
  const open = RELAYS.filter(
      (url) => sockets.get(url)?.readyState === WebSocket.OPEN).length;
  return `Connected to ${open} of ${RELAYS.length} relays` +
         (loading() ? ", still reading what they hold." : ".");
}

// |render| once on the next frame, however often it's asked for.
function scheduler(render) {
  let pending = false;
  return () => {
    if (!pending) {
      pending = true;
      requestAnimationFrame(() => {
        pending = false;
        render();
      });
    }
  };
}
