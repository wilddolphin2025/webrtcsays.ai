// Host unit test for SanitizeRoomNickname (examples/direct/option.cc).
// option.cc pulls in the WebRTC headers, so build this by extracting the
// sanitizer block (from the anonymous namespace holding NextNicknameCodePoint
// through the end of SanitizeRoomNickname) into sanitize_room_nickname_impl.inc:
//   python3 -c 's=open("examples/direct/option.cc",encoding="utf-8").read(); a=s.index("namespace {\n\n// Decodes one UTF-8 code point."); b=s.index("DIRECT_API std::string SanitizeRoomNickname"); b=s.index("\n}\n",b)+3; open("/tmp/sanitize_room_nickname_impl.inc","w",encoding="utf-8").write(s[a:b])'
//   clang++ -std=c++20 -Wall -Wextra -Werror -I/tmp examples/direct/sanitize_room_nickname_test.cc -o /tmp/san_test && /tmp/san_test
#include <cstdint>
#include <cstdio>
#include <string>

#define DIRECT_API
#include "sanitize_room_nickname_impl.inc"

static int failures = 0;
static void ExpectEq(const std::string& got, const std::string& want, const char* what) {
  if (got != want) {
    ++failures;
    std::fprintf(stderr, "FAIL %s: got '%s' (%zu bytes), want '%s' (%zu bytes)\n",
                 what, got.c_str(), got.size(), want.c_str(), want.size());
  } else {
    std::printf("ok   %s\n", what);
  }
}

static std::string Repeat(const std::string& s, int n) {
  std::string out;
  for (int i = 0; i < n; ++i) out += s;
  return out;
}

int main() {
  ExpectEq(SanitizeRoomNickname("Лариса"), "Лариса", "cyrillic Larisa kept");
  ExpectEq(SanitizeRoomNickname("Алексей"), "Алексей", "cyrillic Aleksey kept");
  ExpectEq(SanitizeRoomNickname("小明"), "小明", "chinese kept");
  ExpectEq(SanitizeRoomNickname("GalaxyEtwoE"), "GalaxyEtwoE", "ascii kept");
  ExpectEq(SanitizeRoomNickname("ok_name.1@x-y"), "ok_name.1@x-y", "digits and .@_-");
  ExpectEq(SanitizeRoomNickname("Yuri's iPhone"), "YurisiPhone", "apostrophe and spaces dropped");
  ExpectEq(SanitizeRoomNickname("Лариса 2!"), "Лариса2", "cyrillic with space and bang");
  ExpectEq(SanitizeRoomNickname("Émile"), "Émile", "latin extended kept");
  ExpectEq(SanitizeRoomNickname("@@@"), "@@@", "symbols kept");
  ExpectEq(SanitizeRoomNickname("!!!"), "", "punctuation only -> empty");
  ExpectEq(SanitizeRoomNickname("😀😀"), "", "emoji -> empty");
  ExpectEq(SanitizeRoomNickname(""), "", "empty");
  ExpectEq(SanitizeRoomNickname("×÷"), "", "multiplication/division signs dropped");
  ExpectEq(SanitizeRoomNickname(std::string("ab\xff\xfe") + "Л"), "abЛ", "malformed bytes skipped");
  ExpectEq(SanitizeRoomNickname(std::string("ab\xd0")), "ab", "truncated sequence skipped");
  ExpectEq(SanitizeRoomNickname(Repeat("a", 70)), std::string(64, 'a'), "ascii cap 64");
  ExpectEq(SanitizeRoomNickname(Repeat("龙", 70)), Repeat("龙", 64), "chinese cap 64 code points");
  ExpectEq(SanitizeRoomNickname(Repeat("я", 70)), Repeat("я", 64), "cyrillic cap 64 code points");
  ExpectEq(SanitizeRoomNickname(Repeat("𠀀", 70)), Repeat("𠀀", 64), "supplementary han cap 64");
  if (failures) {
    std::fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  std::printf("sanitize_room_nickname tests passed\n");
  return 0;
}
