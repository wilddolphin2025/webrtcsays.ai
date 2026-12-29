// Standalone: clang++ -std=c++17 -I. ice_config_test.cc -o /tmp/ice_config_test && /tmp/ice_config_test
#include <cstdio>
#include <string>
#include "ice_config.h"

static int g_fail = 0;
static void Expect(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++g_fail;
}

int main() {
  using namespace direct_ice;
  // Server list today: all three transports, nothing added.
  const std::string full =
      "turn:cb.example.us:3478?transport=udp;u;p;turn:cb.example.us:3478?transport=tcp;u;p;"
      "turns:cb.example.us:5349?transport=tcp;u;p";
  Expect(EnsureTurnTransports(full) == full, "complete list unchanged");
  // UDP only -> TCP 3478 and TLS 5349 fallbacks appended with the same credentials.
  const std::string udp = EnsureTurnTransports("turn:cb.example.us:3478;u;p");
  auto c = CountServers({}, udp);
  Expect(c.turn_udp == 1 && c.turn_tcp == 1 && c.turn_tls == 1, "udp-only gains tcp and tls");
  Expect(udp.find("turns:cb.example.us:5349?transport=tcp;u;p") != std::string::npos, "tls uri + creds");
  // TLS only -> UDP and TCP appended.
  c = CountServers({}, EnsureTurnTransports("turns:cb.example.us:5349?transport=tcp;u;p"));
  Expect(c.turn_udp == 1 && c.turn_tcp == 1 && c.turn_tls == 1, "tls-only gains udp and tcp");
  // Two hosts each get all three.
  c = CountServers({}, EnsureTurnTransports("turn:a.example:3478;u;p;turn:b.example:3478;v;q"));
  Expect(c.turn_udp == 2 && c.turn_tcp == 2 && c.turn_tls == 2, "two hosts");
  Expect(EnsureTurnTransports("") == "", "empty stays empty");
  Expect(ParseTurns("turn:a:1;u").empty(), "incomplete triple dropped");
  // STUN always present.
  Expect(EffectiveStunUrls({}).size() == 1 && EffectiveStunUrls({})[0] == DefaultStunUrl(), "default stun");
  Expect(EffectiveStunUrls({"stun:x.example:3478"})[0] == "stun:x.example:3478", "given stun kept");
  // The STUN list never names a third-party (google) host, default included.
  Expect(std::string(DefaultStunUrl()) == "stun:cb.wilddolphin.us:3478", "default stun is our own server");
  for (const auto& u : EffectiveStunUrls({})) {
    Expect(u.find("google") == std::string::npos && u.find("19302") == std::string::npos, "no google stun in default list");
  }
  Expect(CountServers({"stun:x:1"}, full).total() == 4, "count total");
  Expect(TransportOf("turn:h:3478") == TurnTransport::kUdp, "no transport = udp");
  Expect(HostOf("turns:cb.example.us:5349?transport=tcp") == "cb.example.us", "host of");
  Expect(CandidateType("candidate:1 1 udp 2122260223 10.8.0.2 5000 typ host generation 0") == "host", "typ host");
  Expect(CandidateType("candidate:2 1 udp 41885439 186.0.0.1 49152 typ relay raddr 0.0.0.0 rport 0") == "relay", "typ relay");
  Expect(CandidateType("garbage") == "?", "typ missing");
  std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
  return g_fail ? 1 : 0;
}
