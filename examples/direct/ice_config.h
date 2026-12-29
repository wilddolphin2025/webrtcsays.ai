/*
 *  (c) 2026, wilddolphin2025
 *  For WebRTCsays.ai project
 */
// ICE server list rules shared by every DirectApplication PeerConnection.
// Header-only and std-only so it is unit-tested without WebRTC
// (ice_config_test.cc). Never logs or returns credentials in diagnostics.
#ifndef EXAMPLES_DIRECT_ICE_CONFIG_H_
#define EXAMPLES_DIRECT_ICE_CONFIG_H_

#include <string>
#include <vector>

namespace direct_ice {

// Used when no --stun is configured, so srflx candidates are always gathered.
// CetaCall's own STUN (coturn on cb.wilddolphin.us answers Binding on 3478);
// no third-party STUN server.
inline const char* DefaultStunUrl() { return "stun:cb.wilddolphin.us:3478"; }

struct TurnEntry {
  std::string uri;
  std::string user;
  std::string pass;
};

inline std::vector<std::string> SplitSemicolons(const std::string& s) {
  std::vector<std::string> out;
  size_t start = 0;
  while (true) {
    const size_t p = s.find(';', start);
    out.push_back(s.substr(start, p == std::string::npos ? std::string::npos : p - start));
    if (p == std::string::npos) break;
    start = p + 1;
  }
  return out;
}

// "uri;user;pass;uri2;user2;pass2" -> entries. Incomplete trailing triples are dropped.
inline std::vector<TurnEntry> ParseTurns(const std::string& turns) {
  std::vector<TurnEntry> out;
  if (turns.empty()) return out;
  const std::vector<std::string> parts = SplitSemicolons(turns);
  for (size_t i = 0; i + 2 < parts.size(); i += 3) {
    if (parts[i].empty()) continue;
    out.push_back({parts[i], parts[i + 1], parts[i + 2]});
  }
  return out;
}

inline std::string JoinTurns(const std::vector<TurnEntry>& entries) {
  std::string out;
  for (const auto& e : entries) {
    if (!out.empty()) out += ";";
    out += e.uri + ";" + e.user + ";" + e.pass;
  }
  return out;
}

enum class TurnTransport { kUdp, kTcp, kTls, kUnknown };

// turn:host:3478 (no transport) is UDP; turns: is TLS over TCP.
inline TurnTransport TransportOf(const std::string& uri) {
  if (uri.rfind("turns:", 0) == 0) return TurnTransport::kTls;
  if (uri.rfind("turn:", 0) != 0) return TurnTransport::kUnknown;
  const size_t q = uri.find("transport=");
  if (q == std::string::npos) return TurnTransport::kUdp;
  const std::string t = uri.substr(q + 10);
  if (t.rfind("tcp", 0) == 0) return TurnTransport::kTcp;
  if (t.rfind("udp", 0) == 0) return TurnTransport::kUdp;
  return TurnTransport::kUnknown;
}

// Host part of turn:/turns:/stun: URIs ("" if malformed or an IPv6 literal).
inline std::string HostOf(const std::string& uri) {
  const size_t colon = uri.find(':');
  if (colon == std::string::npos) return {};
  std::string rest = uri.substr(colon + 1);
  if (rest.rfind("//", 0) == 0) rest = rest.substr(2);
  if (!rest.empty() && rest[0] == '[') return {};
  const size_t end = rest.find_first_of(":?");
  return rest.substr(0, end);
}

// Every TURN host gets UDP 3478, TCP 3478 and TLS 5349 transports (same
// credentials), because many VPNs and routers block or mangle UDP. The relay
// allocation itself stays UDP (the server refuses TCP relay). Existing order
// is kept; missing transports are appended after that host's entries.
inline std::string EnsureTurnTransports(const std::string& turns) {
  const std::vector<TurnEntry> in = ParseTurns(turns);
  if (in.empty()) return turns;
  std::vector<std::string> hosts;
  for (const auto& e : in) {
    const std::string h = HostOf(e.uri);
    if (h.empty()) continue;
    bool seen = false;
    for (const auto& x : hosts) seen = seen || x == h;
    if (!seen) hosts.push_back(h);
  }
  std::vector<TurnEntry> out = in;
  for (const auto& h : hosts) {
    bool udp = false, tcp = false, tls = false;
    const TurnEntry* creds = nullptr;
    for (const auto& e : in) {
      if (HostOf(e.uri) != h) continue;
      if (!creds) creds = &e;
      switch (TransportOf(e.uri)) {
        case TurnTransport::kUdp: udp = true; break;
        case TurnTransport::kTcp: tcp = true; break;
        case TurnTransport::kTls: tls = true; break;
        default: break;
      }
    }
    if (!creds) continue;
    if (!udp) out.push_back({"turn:" + h + ":3478?transport=udp", creds->user, creds->pass});
    if (!tcp) out.push_back({"turn:" + h + ":3478?transport=tcp", creds->user, creds->pass});
    if (!tls) out.push_back({"turns:" + h + ":5349?transport=tcp", creds->user, creds->pass});
  }
  return JoinTurns(out);
}

// STUN is always configured: the given list, or the default when it is empty.
inline std::vector<std::string> EffectiveStunUrls(const std::vector<std::string>& stun) {
  if (!stun.empty()) return stun;
  return {DefaultStunUrl()};
}

struct ServerCounts {
  int stun = 0;
  int turn_udp = 0;
  int turn_tcp = 0;
  int turn_tls = 0;
  int total() const { return stun + turn_udp + turn_tcp + turn_tls; }
};

inline ServerCounts CountServers(const std::vector<std::string>& stun, const std::string& turns) {
  ServerCounts c;
  c.stun = static_cast<int>(stun.size());
  for (const auto& e : ParseTurns(turns)) {
    switch (TransportOf(e.uri)) {
      case TurnTransport::kUdp: ++c.turn_udp; break;
      case TurnTransport::kTcp: ++c.turn_tcp; break;
      case TurnTransport::kTls: ++c.turn_tls; break;
      default: break;
    }
  }
  return c;
}

// "candidate:... typ srflx raddr ..." -> "srflx" ("?" when absent).
inline std::string CandidateType(const std::string& line) {
  const size_t p = line.find(" typ ");
  if (p == std::string::npos) return "?";
  const size_t s = p + 5;
  const size_t e = line.find(' ', s);
  return line.substr(s, e == std::string::npos ? std::string::npos : e - s);
}

}  // namespace direct_ice

#endif  // EXAMPLES_DIRECT_ICE_CONFIG_H_
