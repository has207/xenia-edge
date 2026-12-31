/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/net/nostr/websocket.h"

#include <algorithm>
#include <charconv>
#include <locale>
#include <sstream>

#include "xenia/net/nostr/event.h"
#include "xenia/net/xnet_secure.h"

#include "third_party/date/include/date/date.h"
#include "third_party/mbedtls/include/mbedtls/sha1.h"

namespace xe::net::nostr::websocket {
namespace {

char Lower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

std::string Lowercase(std::string_view text) {
  std::string lower(text);
  std::transform(lower.begin(), lower.end(), lower.begin(), Lower);
  return lower;
}

bool EqualsIgnoringCase(std::string_view a, std::string_view b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(),
                    [](char x, char y) { return Lower(x) == Lower(y); });
}

std::string_view Trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

bool ValidHost(std::string_view host) {
  return !host.empty() && std::all_of(host.begin(), host.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '.';
  });
}

// Anything that can't break the request line.
bool ValidPath(std::string_view path) {
  return std::all_of(path.begin(), path.end(),
                     [](char c) { return c > ' ' && c < 0x7F; });
}

}  // namespace

std::optional<Url> ParseUrl(std::string_view text) {
  const size_t scheme_end = text.find("://");
  if (scheme_end == std::string_view::npos) {
    return std::nullopt;
  }
  Url url;
  const std::string scheme = Lowercase(text.substr(0, scheme_end));
  if (scheme == "wss") {
    url.secure = true;
    url.port = 443;
  } else if (scheme == "ws") {
    url.secure = false;
    url.port = 80;
  } else {
    return std::nullopt;
  }
  std::string_view rest = text.substr(scheme_end + 3);
  rest = rest.substr(0, rest.find('#'));
  const size_t path_start = rest.find_first_of("/?");
  std::string_view authority = rest.substr(0, path_start);
  if (path_start != std::string_view::npos) {
    const std::string_view path = rest.substr(path_start);
    url.path = path.front() == '?' ? "/" + std::string(path) : path;
  }
  if (const size_t colon = authority.rfind(':');
      colon != std::string_view::npos) {
    const std::string_view digits = authority.substr(colon + 1);
    uint32_t port = 0;
    const auto [end, error] =
        std::from_chars(digits.data(), digits.data() + digits.size(), port);
    if (digits.empty() || error != std::errc() ||
        end != digits.data() + digits.size() || !port || port > 0xFFFF) {
      return std::nullopt;
    }
    url.port = uint16_t(port);
    authority = authority.substr(0, colon);
  }
  url.host = Lowercase(authority);
  if (!ValidHost(url.host) || !ValidPath(url.path)) {
    return std::nullopt;
  }
  return url;
}

std::string MakeKey() {
  std::array<uint8_t, 16> nonce;
  Random(nonce);
  return ToBase64(nonce);
}

std::string AcceptFor(std::string_view key) {
  const std::string text =
      std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  std::array<uint8_t, 20> digest;
  mbedtls_sha1(reinterpret_cast<const unsigned char*>(text.data()), text.size(),
               digest.data());
  return ToBase64(digest);
}

std::string HandshakeRequest(const Url& url, std::string_view key) {
  std::string host = url.host;
  if (url.port != (url.secure ? 443 : 80)) {
    host += ":" + std::to_string(url.port);
  }
  return "GET " + url.path + " HTTP/1.1\r\nHost: " + host +
         "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
         "Sec-WebSocket-Key: " +
         std::string(key) + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
}

bool CheckHandshakeResponse(std::string_view head, std::string_view key) {
  size_t line_end = head.find("\r\n");
  if (line_end == std::string_view::npos ||
      !head.substr(0, line_end).starts_with("HTTP/1.1 101")) {
    return false;
  }
  bool upgrade = false, connection = false, accept = false;
  while (true) {
    const size_t start = line_end + 2;
    line_end = head.find("\r\n", start);
    if (line_end == std::string_view::npos || line_end == start) {
      break;
    }
    const std::string_view line = head.substr(start, line_end - start);
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      return false;
    }
    const std::string name = Lowercase(Trim(line.substr(0, colon)));
    const std::string_view value = Trim(line.substr(colon + 1));
    if (name == "upgrade") {
      upgrade = EqualsIgnoringCase(value, "websocket");
    } else if (name == "connection") {
      std::string_view tokens = value;
      while (!tokens.empty()) {
        const size_t comma = tokens.find(',');
        connection |=
            EqualsIgnoringCase(Trim(tokens.substr(0, comma)), "upgrade");
        tokens = comma == std::string_view::npos ? std::string_view()
                                                 : tokens.substr(comma + 1);
      }
    } else if (name == "sec-websocket-accept") {
      accept = value == AcceptFor(key);
    } else if (name == "sec-websocket-extensions" ||
               name == "sec-websocket-protocol") {
      // Neither was asked for.
      return false;
    }
  }
  return upgrade && connection && accept;
}

std::optional<int64_t> ResponseDate(std::string_view head) {
  size_t line_end = head.find("\r\n");
  while (line_end != std::string_view::npos) {
    const size_t start = line_end + 2;
    line_end = head.find("\r\n", start);
    const std::string_view line = head.substr(start, line_end - start);
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos ||
        !EqualsIgnoringCase(Trim(line.substr(0, colon)), "date")) {
      continue;
    }
    std::istringstream value{std::string(Trim(line.substr(colon + 1)))};
    value.imbue(std::locale::classic());
    date::sys_seconds time;
    date::from_stream(value, "%a, %d %b %Y %T GMT", time);
    if (value.fail()) {
      return std::nullopt;
    }
    return time.time_since_epoch().count();
  }
  return std::nullopt;
}

std::vector<uint8_t> EncodeFrame(Opcode opcode,
                                 std::span<const uint8_t> payload,
                                 const std::array<uint8_t, 4>& mask) {
  std::vector<uint8_t> frame;
  frame.reserve(payload.size() + 14);
  frame.push_back(0x80 | uint8_t(opcode));
  const uint64_t size = payload.size();
  if (size < 126) {
    frame.push_back(0x80 | uint8_t(size));
  } else if (size <= 0xFFFF) {
    frame.push_back(0x80 | 126);
    frame.push_back(uint8_t(size >> 8));
    frame.push_back(uint8_t(size));
  } else {
    frame.push_back(0x80 | 127);
    for (int shift = 56; shift >= 0; shift -= 8) {
      frame.push_back(uint8_t(size >> shift));
    }
  }
  frame.insert(frame.end(), mask.begin(), mask.end());
  for (size_t i = 0; i < payload.size(); ++i) {
    frame.push_back(payload[i] ^ mask[i % 4]);
  }
  return frame;
}

bool FrameReader::Read(std::span<const uint8_t> bytes,
                       std::vector<Message>& messages) {
  pending_.insert(pending_.end(), bytes.begin(), bytes.end());
  size_t offset = 0;
  while (pending_.size() - offset >= 2) {
    const uint8_t* frame = pending_.data() + offset;
    const size_t available = pending_.size() - offset;
    const bool fin = frame[0] & 0x80;
    const auto opcode = Opcode(frame[0] & 0x0F);
    // No extensions were negotiated and servers never mask.
    if ((frame[0] & 0x70) || (frame[1] & 0x80)) {
      return false;
    }
    switch (opcode) {
      case Opcode::kContinuation:
      case Opcode::kText:
      case Opcode::kBinary:
      case Opcode::kClose:
      case Opcode::kPing:
      case Opcode::kPong:
        break;
      default:
        return false;
    }
    uint64_t length = frame[1] & 0x7F;
    size_t header = 2;
    if (length == 126) {
      if (available < 4) {
        break;
      }
      length = uint64_t(frame[2]) << 8 | frame[3];
      header = 4;
    } else if (length == 127) {
      if (available < 10) {
        break;
      }
      length = 0;
      for (size_t i = 2; i < 10; ++i) {
        length = length << 8 | frame[i];
      }
      header = 10;
    }
    const bool control = uint8_t(opcode) & 0x8;
    if (control && (!fin || length > 125)) {
      return false;
    }
    const uint64_t buffered =
        opcode == Opcode::kContinuation ? fragments_.size() : 0;
    if (length > max_message_ - buffered) {
      return false;
    }
    if (available - header < length) {
      break;
    }
    const std::string_view payload(
        reinterpret_cast<const char*>(frame + header), size_t(length));
    offset += header + size_t(length);
    if (control) {
      messages.push_back({opcode, std::string(payload)});
    } else if (opcode == Opcode::kContinuation) {
      if (!fragmented_) {
        return false;
      }
      fragments_ += payload;
      if (fin) {
        messages.push_back({*fragmented_, std::move(fragments_)});
        fragments_.clear();
        fragmented_.reset();
      }
    } else {
      if (fragmented_) {
        return false;
      }
      if (fin) {
        messages.push_back({opcode, std::string(payload)});
      } else {
        fragmented_ = opcode;
        fragments_ = payload;
      }
    }
  }
  pending_.erase(pending_.begin(), pending_.begin() + offset);
  return true;
}

}  // namespace xe::net::nostr::websocket
