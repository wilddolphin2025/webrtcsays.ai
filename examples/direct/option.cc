/*
 *  (c) 2025, wilddolphin2025
 *  For WebRTCsays.ai project
 *  https://github.com/wilddolphin2025
 *
 *  Use of this source code is governed by a BSD-style license
 *  that can be found in the LICENSE file in the root of the source
 *  tree. An additional intellectual property rights grant can be found
 *  in the file PATENTS.  All contributing project authors may
 *  be found in the AUTHORS file in the root of the source tree.
 */

#include <fstream>     // For file operations
#include <cerrno>      // For errno used with strtol
#include <cctype>

#include "api/jsep.h"
#include "rtc_base/logging.h"
#include "rtc_base/ref_counted_object.h"
#include "rtc_base/rtc_certificate_generator.h"
#include "rtc_base/system/rtc_export.h"
#include "rtc_base/crypto_random.h"

#include <json/json.h> // Use jsoncpp header
#include <algorithm>
#include <unordered_set>
#include <random>
#include <sstream>
#include <iomanip>

// Utility to remove surrounding single or double quotes from a string.
static std::string stripQuotes(const std::string& s) {
    if (s.size() >= 2) {
        if ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\'')) {
            return s.substr(1, s.size() - 2);
        }
    }
    return s;
}

#include "direct.h"
#include "option.h"

// Function to parse IP address and port from a string in the format "IP:PORT"
bool ParseIpAndPort(const std::string& ip_port, std::string& ip, int& port);
// String split
std::vector<std::string> stringSplit(std::string input, std::string delimiter);

// Helper function to expand ${HOME} in paths
namespace {
std::string expandHomePath(const std::string& path) {
    if (path.rfind("${HOME}", 0) == 0) { // Check if path starts with ${HOME}
        const char* home_dir = std::getenv("HOME");
        if (home_dir) {
            std::string expanded_path = home_dir;
            // Append the rest of the path, handling the optional separator
            if (path.length() > 7 && (path[7] == '/' || path[7] == '\\')) {
                expanded_path += path.substr(7); // Skip ${HOME} and the separator
            } else if (path.length() > 7) { 
                 expanded_path += "/"; // Add separator if missing
                 expanded_path += path.substr(7); // Skip ${HOME}
            } else { 
                 // Path was just "${HOME}", nothing to append
            }
            RTC_LOG(LS_INFO) << "Expanded path: " << expanded_path;
            return expanded_path;
        } else {
            RTC_LOG(LS_WARNING) << "HOME environment variable not set, cannot expand path: " << path;
            return path; // Return original path if HOME is not set
        }
    } 
    return path; // Return original path if it doesn't start with ${HOME}
}
} // namespace

// Function to parse IP address and port from a string in the format "IP:PORT"
bool DIRECT_API ParseIpAndPort(const std::string& ip_port, std::string& ip, int& port) {
  size_t colon_pos = ip_port.find(':');
  if (colon_pos == std::string::npos) {
    RTC_LOG(LS_ERROR) << "Invalid IP:PORT format: " << ip_port;
    return false;
  }

  ip = ip_port.substr(0, colon_pos);
  std::string port_str = ip_port.substr(colon_pos + 1);
  
  // Use strtol for exception-safe conversion
  const char* start_ptr = port_str.c_str();
  char* end_ptr = nullptr;
  errno = 0; // Reset errno
  long port_val = strtol(start_ptr, &end_ptr, 10);

  // Check for conversion errors and that the whole string was consumed
  if (errno != 0 || end_ptr == start_ptr || *end_ptr != '\0') {
    RTC_LOG(LS_ERROR) << "Invalid port string: " << port_str;
    return false;
  }

  // Check port range
  if (port_val < 0 || port_val > 65535) {
    RTC_LOG(LS_ERROR) << "Invalid port range: " << port_val;
    return false;
  }

  port = static_cast<int>(port_val); // Assign the valid port
  return true;
}

bool IsNumericHost(const std::string& host) {
  if (host.empty()) return false;
  in_addr ipv4;
  if (inet_pton(AF_INET, host.c_str(), &ipv4) == 1) return true;
  in6_addr ipv6;
  if (inet_pton(AF_INET6, host.c_str(), &ipv6) == 1) return true;
  return false;
}

std::string UrlEncode(const std::string& in) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  out.reserve(in.size() * 3);
  for (unsigned char c : in) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 15]);
    }
  }
  return out;
}

bool ParseSignalUrl(const std::string& url, SignalEndpoint& out, std::string& error) {
  std::string rest;
  bool ssl = false;
  if (url.rfind("wss://", 0) == 0) {
    ssl = true;
    rest = url.substr(6);
  } else if (url.rfind("ws://", 0) == 0) {
    rest = url.substr(5);
  } else {
    error = "signal URL must start with wss:// or ws://";
    return false;
  }
  const auto slash = rest.find('/');
  const std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
  std::string path = slash == std::string::npos ? "/" : rest.substr(slash);
  if (path.empty()) path = "/";
  if (hostport.empty() || hostport.front() == '[') {
    error = "signal URL host must be a hostname, not an IP address";
    return false;
  }
  std::string host = hostport;
  int port = ssl ? 443 : 80;
  const auto colon = hostport.rfind(':');
  if (colon != std::string::npos) {
    host = hostport.substr(0, colon);
    const std::string port_str = hostport.substr(colon + 1);
    char* end = nullptr;
    errno = 0;
    const long parsed = strtol(port_str.c_str(), &end, 10);
    if (errno != 0 || end == port_str.c_str() || *end != '\0' || parsed <= 0 || parsed > 65535) {
      error = "signal URL has an invalid port";
      return false;
    }
    port = static_cast<int>(parsed);
  }
  if (host.empty() || IsNumericHost(host)) {
    error = "signal URL host must be a hostname, not an IP address";
    return false;
  }
  out.ssl = ssl;
  out.host = host;
  out.port = port;
  out.path = path;
  return true;
}

bool IceUrlUsesHostname(const std::string& url, std::string& error) {
  const auto scheme = url.find(':');
  if (scheme == std::string::npos || scheme == 0) {
    error = "ICE URL must look like stun:host:port or turns:host:port";
    return false;
  }
  const std::string scheme_name = url.substr(0, scheme);
  if (scheme_name != "stun" && scheme_name != "stuns" && scheme_name != "turn" &&
      scheme_name != "turns") {
    error = "ICE URL scheme must be stun, stuns, turn, or turns";
    return false;
  }
  std::string rest = url.substr(scheme + 1);
  if (rest.rfind("//", 0) == 0) rest = rest.substr(2);
  const auto cut = rest.find_first_of("/?");
  if (cut != std::string::npos) rest = rest.substr(0, cut);
  const auto at = rest.rfind('@');
  if (at != std::string::npos) rest = rest.substr(at + 1);
  std::string host;
  if (!rest.empty() && rest.front() == '[') {
    error = "ICE server must use a hostname, not an IP address";
    return false;
  }
  const auto colons = std::count(rest.begin(), rest.end(), ':');
  if (colons > 1) {
    host = rest;
  } else if (colons == 1) {
    host = rest.substr(0, rest.find(':'));
  } else {
    host = rest;
  }
  if (host.empty() || IsNumericHost(host)) {
    error = "ICE server must use a hostname, not an IP address (" + url + ")";
    return false;
  }
  return true;
}

std::string LoadSignalToken(const Options& opts, std::string& error) {
  error.clear();
  std::string token;
  if (!opts.token_file.empty()) {
    std::ifstream in(opts.token_file);
    if (!in) {
      error = "cannot read token file";
      return "";
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    token = ss.str();
  } else if (!opts.token_env.empty()) {
    if (const char* env = std::getenv(opts.token_env.c_str())) token = env;
  }
  while (!token.empty() && (token.back() == '\n' || token.back() == '\r' || token.back() == ' ' ||
                            token.back() == '\t')) {
    token.pop_back();
  }
  size_t start = 0;
  while (start < token.size() && (token[start] == ' ' || token[start] == '\t')) ++start;
  if (start > 0) token.erase(0, start);
  if (!opts.token_file.empty() && token.empty()) {
    error = "token file is empty";
    return "";
  }
  return token;
}

std::string AppendTokenQuery(std::string path, const std::string& token) {
  if (token.empty() || path.find("token=") != std::string::npos) return path;
  path += (path.find('?') == std::string::npos) ? '?' : '&';
  path += "token=";
  path += UrlEncode(token);
  return path;
}

namespace {
bool LoadTurnsFile(const std::string& path, std::string& turns_out, std::string& error) {
  std::ifstream in(path);
  if (!in) {
    error = "cannot read turns file";
    return false;
  }
  std::stringstream buffer;
  buffer << in.rdbuf();
  Json::Value root;
  Json::CharReaderBuilder builder;
  std::string json_error;
  const std::string text = buffer.str();
  std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
  if (!reader->parse(text.data(), text.data() + text.size(), &root, &json_error)) {
    error = "turns file is not valid JSON";
    return false;
  }
  if (!root.isObject() || !root["urls"].isArray() || !root["username"].isString() ||
      !root["credential"].isString()) {
    error = "turns file must contain urls, username, and credential";
    return false;
  }
  const std::string username = root["username"].asString();
  const std::string credential = root["credential"].asString();
  if (username.empty() || credential.empty() || username.find(';') != std::string::npos ||
      credential.find(';') != std::string::npos) {
    error = "turns file credentials are empty or contain a separator";
    return false;
  }
  std::string joined;
  for (const auto& item : root["urls"]) {
    if (!item.isString()) {
      error = "turns file urls must be strings";
      return false;
    }
    const std::string url = item.asString();
    std::string ice_error;
    if (!IceUrlUsesHostname(url, ice_error)) {
      error = ice_error;
      return false;
    }
    if (!joined.empty()) joined += ";";
    joined += url + ";" + username + ";" + credential;
  }
  if (joined.empty()) {
    error = "turns file has no urls";
    return false;
  }
  turns_out = joined;
  return true;
}
}  // namespace

// Basic split that honours quotes – only used for cmd-line string variant.
std::vector<std::string> stringSplit(std::string input, std::string delimiter)
{
    if (delimiter != " ") {
        // retain old simple behaviour for non-space delimiter callers.
        std::vector<std::string> tokens;
        size_t pos = 0;
        std::string token;
        while((pos = input.find(delimiter)) != std::string::npos){
            token = input.substr(0, pos);
            tokens.push_back(token);
            input.erase(0, pos + delimiter.size());
        }
        tokens.push_back(input);
        return tokens;
    }

    std::vector<std::string> tokens;
    std::string current;
    bool in_quotes = false;
    for (size_t i = 0; i < input.size(); ++i) {
        char c = input[i];
        if (c == '"') {
            in_quotes = !in_quotes;
            continue; // drop the quote char itself
        }
        if (c == ' ' && !in_quotes) {
            if (!current.empty()) {
                tokens.push_back(current);
                current.clear();
            }
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty()) tokens.push_back(current);
    return tokens;
}

DIRECT_API Options parseOptions(const char* argString) {
  std::vector<std::string> args = stringSplit(argString, " ");
  return parseOptions(args);
}

// Function to parse command line string to above options
Options parseOptions(const std::vector<std::string>& args) {
  Options opts;
  bool encryption_set = false;
  bool encryption_off = false;
  // Initialize defaults (ensure all relevant defaults are set here)
  opts.encryption = false;
  opts.whisper = false;
  opts.llama = false; // Initialize llama default
  opts.video = false; // Assuming default is false
  opts.mode = ""; 
  opts.webrtc_cert_path = "cert.pem";
  opts.webrtc_key_path = "key.pem";
  opts.webrtc_speech_initial_playout_wav = "play.wav";
  opts.help = false;
  // Restore original help string
  opts.help_string =
      "Usage:\n"
      "directcall [options] address [options]\n\n"
      "Options:\n"
      "  --config <path>                  Load options from JSON config file.\n"
      "                                     Command-line options override config file.\n"
      "  --mode <caller|callee>             Set operation mode (default: caller)\n"
      "  --encryption, --no-encryption      Enable/disable encryption (default: disabled)\n"
      "  --whisper, --no-whisper            Enable/disable whisper (default: no-whisper)\n"
      "  --video, --no-video                Enable/disable video (default: disabled)\n" // Added video help
      "  --whisper_model=<path>             Path to whisper model\n"
      "  --llama_model=<path>               Path to llama model\n"
      "  --llava_mmproj=<path>              Path to llava mmproj model\n"
      "  --llama_llava_yuv=<path>;<width>x<height>  Path to llava yuv model, width, height\n"
      "  --webrtc_cert_path=<path>          Path to WebRTC certificate (default: 'cert.pem')\n"
      "  --webrtc_key_path=<path>           Path to WebRTC key (default: 'key.pem')\n"
      "  --turns=<ip,username,password>     Secured turn server address, e.g. \n"
      "   'turns:global.relay.metered.ca:443?transport=tcp,<username>,<password>'\n"
      "  --vpn=<interface_name>             Specify VPN interface name\n" // Added VPN help
      "  --camera=<device_name>             Specify camera device name\n"
      "  --talking_face=<image_path>        Avatar image for animated AI face\n"
      "  --bonjour_name=<name>              Specify bonjour name\n" // Added bonjour name resolution
      "  --user_name=<name>                 Your user name for registration\n"
      "  --target_name=<name>               Target user name to call (caller mode)\n"
      "  --room_name=<name>                 Room name to join (default: room1)\n"
      "  --websocket_signaling, --no-websocket_signaling  Enable/disable raw WebSocket signaling endpoint (default: enabled)\n"
      "  --websocket_port=<port>            Raw WebSocket signaling port (default: 3457)\n"
      "  --call_setup_timeout_ms=<ms>       Abort a call not connected within this time (default: 45000)\n"
      "  --media_grace_ms=<ms>              Hang up after media stays disconnected this long (default: 10000)\n"
      "  --hangup_ack_timeout_ms=<ms>       Wait this long for 200 OK after BYE (default: 2000)\n"
      "  --tts_voice=<clip>                 Personalized TTS voice: reference clip in POCKET_TTS_VOICES_DIR\n"
      "  --signal-url=wss://host:443/path   Signaling WebSocket (hostname, explicit port and path)\n"
      "  --token-file=<path>                Bearer token file (or env DIRECT_SIGNAL_TOKEN). Never logged.\n"
      "  --token-query                      Also put the token in the WebSocket path. Default is the Authorization header only.\n"
      "  --turns-file=<json>                TURN urls and credentials from a file. The file is not logged.\n"
      "  --token-env=<name>                 Env var that holds the bearer token (default DIRECT_SIGNAL_TOKEN)\n"
      "  --ca-file=<pem>                    CA bundle used to verify the signaling TLS certificate\n"
      "  --stun=stun:host:port              STUN server (repeatable, hostnames only)\n"
      "  --codec=h264|vp8|vp9               Force a video codec (default: H.264, then VP8, then VP9)\n"
      "  --res=WIDTHxHEIGHT                 Send resolution (default 1920x1080 when video is on)\n"
      "  --fps=30                           Send frame rate, 1..60 (default 30)\n"
      "  --video-source=pattern|camera|screen  pattern if no camera; screen falls back to pattern\n"
      "  --audio=dummy                      Use a fake audio device (no Pulse/PipeWire)\n"
      "  --audio=file                       Headless clocked test device: mic = --inject-wav, playout discarded\n"
      "  --audio-codec=opus|cetacall     Opus is the default. cetacall is macOS-only.\n"
      "  --opus-bitrate=<bps>               Opus maxaveragebitrate (6000..510000)\n"
      "  --opus-ptime=<ms>                 Opus frame size 20, 40, or 60\n"
      "  --opus-dtx / --no-opus-dtx        Opus discontinuous transmission\n"
      "  --record-dir=<path>                Write input/output WAVs and stats for a quality run\n"
      "  --voice-swap-udp=<port>            Send decoded far-end audio to 127.0.0.1:<port> (voice-swap sidecar)\n"
      "  --voice-swap-return-udp=<port>     Encode translated 48 kHz PCM from 127.0.0.1:<port> instead of the mic\n"
      "  --voice-swap-mic-udp=<port>        Send the processed mic (encoder input) to 127.0.0.1:<port>\n"
      "  --no-voice-swap-mute               With --voice-swap-udp, still play the original voice locally\n"
      "  --voice-swap=<voice>               Caller: ask the callee to hear us in <voice> (female, male, or a Piper id;\n"
      "                                     sent in the SDP offer). Callee: auto (default, follow the caller), off,\n"
      "                                     or a voice that overrides the caller\n"
      "  --voice-swap-voices=<a,b>          Callee: voices the sidecar has (advertised in the SDP answer; others fall back to me)\n"
      "  --voice-swap-script=<s:v,...>      Caller: switch voice <s> seconds into the call (SDP re-offer), e.g. 4:male,8:me\n"
      "  --inject-wav=<path>                Send this 16-bit PCM WAV instead of the microphone\n"
      "  --cetacall-model-dir=<path>          Fetched Core ML models (default scripts/cetacall/models)\n"
      "  --cetacall-manifest=<path>           cetacall.json from the model fetch\n"
      "  --cetacall-ctx=<frames>              Left-context frames (0 = manifest)\n"
      "  --cetacall-new=<frames>              New frames per Core ML call (0 = manifest)\n"
      "  --cetacall-decode=ane|cpu|all        Core ML compute units\n"
      "  --cetacall-pack=tight|u16           tight (default) is 17 bytes/frame, no header; u16 is 28\n"
      "  --cetacall-frames-per-packet=<n>    1-4 codec frames (80-320 ms) in each RTP packet\n"
      "  --cetacall-dtx / --no-cetacall-dtx    Send nothing during silence (default off)\n"
      "  --srtp-tag32 / --no-srtp-tag32    4-byte SRTP auth tag (AES_CM_128_HMAC_SHA1_32); default on for cetacall\n"
      "  --audio-rtcp-ms=<ms>              Audio RTCP report interval (default 10000 cetacall, 5000 otherwise)\n"
      "  --rtp-extensions / --no-rtp-extensions  Audio RTP header extensions (default off for cetacall)\n"
      "  --jitter-max-ms=<ms>              Jitter buffer cap: low-latency mode (default 80 for cetacall;\n"
      "                                    0 = stock NetEq, unlimited). NetEq adapts below the cap.\n"
      "  --jitter-fast-accelerate / --no-jitter-fast-accelerate  Drain buffer spikes quickly (default on when capped)\n"
      "  --aec=on|off|vpio|aec3            Echo cancel, NS, AGC (default on: macOS Voice\n"
      "                                    Processing I/O; aec3 = HAL + WebRTC AEC3)\n"
      "  --quality=offline|factory|aec     Codec or NetEq loop, or echo-canceller loop; no call\n"
      "  --impair-loss=<0-100>             Drop that percent of packets, no sudo\n"
      "  --impair-jitter-ms=<ms>           Delay packets by 0, half, then full\n"
      "  --cetacall-encoder=auto|int8|fp16|fp32  Core ML step encoder (default auto: fp32 if built, else int8)\n"
      "  --cetacall-encoder-compute=cpu|ane|all  Encoder compute units (default cpu; ANE fp16 corrupts codes)\n"
      "  --stats=<seconds>                  Log a GetStats JSON line on this interval\n"
      "  --stats-jsonl=<path>               Append raw W3C GetStats objects per interval + at call end\n"
      "                                     (default <record-dir>/webrtc_stats.jsonl)\n"
      "  --duration=<seconds>               Hang up and exit after this many seconds\n"
      "  --help                             Show this help message\n\n"
      "Examples (callee called first, encryption is recommended):\n"
      "  directcall --config settings.json\n"
      "  directcall --config settings.json --mode=callee --no-encryption\n"
      "  directcall --mode=callee --user_name=alice --room_name=meeting1 192.168.88.225:3456 --no-encryption\n"
      "  directcall --mode=callee --user_name=bob --room_name=meeting1 192.168.88.225:3456 --encryption --whisper"
      " --whisper_model=/path/to/model.bin --llama_model=/path/to/llama.gguf\n"
      "  directcall --mode=caller --user_name=charlie --target_name=alice --room_name=room101 192.168.88.225:3456 --encryption\n"
      ;

  // Set of known options (with and without =)
  const std::unordered_set<std::string> known_options = {
    "--config", "--mode", "--encryption", "--no-encryption", "--whisper", "--no-whisper",
    "--video", "--no-video", "--whisper_model", "--llama_model", "--llava_mmproj",
    "--webrtc_cert_path", "--webrtc_key_path", "--webrtc_speech_initial_playout_wav",
    "--llama_llava_yuv", "--turns", "--vpn", "--camera", "--bonjour_name",
    "--user_name", "--target_name", "--room_name",
    "--websocket_signaling", "--no-websocket_signaling", "--websocket_port",
    "--call_setup_timeout_ms", "--media_grace_ms", "--hangup_ack_timeout_ms", "--tts_voice",
    "--signal-url", "--signal_url", "--token-file", "--token_file",
    "--token-query", "--no-token-query", "--turns-file", "--turns_file", "--force-turn-relay", "--force_turn_relay",
    "--token-env", "--token_env", "--ca-file", "--ca_file", "--stun",
    "--codec", "--res", "--fps", "--video-source", "--video_source",
    "--audio", "--stats", "--stats-jsonl", "--stats_jsonl", "--duration",
    "--audio-codec", "--audio_codec", "--opus-bitrate", "--opus_bitrate",
    "--record-dir", "--record_dir", "--inject-wav", "--inject_wav",
    "--voice-swap-udp", "--voice_swap_udp",
    "--voice-swap-return-udp", "--voice_swap_return_udp",
    "--voice-swap-mic-udp", "--voice_swap_mic_udp",
    "--voice-swap-mute", "--no-voice-swap-mute",
    "--voice-swap", "--voice_swap", "--voice-swap-voices", "--voice_swap_voices",
    "--voice-swap-script", "--voice_swap_script",
    "--cetacall-model-dir", "--cetacall_model_dir", "--cetacall-manifest", "--cetacall_manifest",
    "--cetacall-ctx", "--cetacall_ctx", "--cetacall-new", "--cetacall_new",
    "--cetacall-decode", "--cetacall_decode",
    "--cetacall-pack", "--cetacall_pack", "--cetacall-frames-per-packet", "--cetacall_frames_per_packet",
    "--aec", "--cetacall-encoder", "--cetacall_encoder", "--cetacall-encoder-compute", "--cetacall_encoder_compute",
    "--quality", "--impair-loss", "--impair_loss", "--impair-jitter-ms", "--impair_jitter_ms",
    "--opus-ptime", "--opus_ptime", "--opus-dtx", "--no-opus-dtx",
    "--cetacall-dtx", "--no-cetacall-dtx", "--srtp-tag32", "--no-srtp-tag32",
    "--rtp-extensions", "--no-rtp-extensions", "--audio-rtcp-ms", "--audio_rtcp_ms",
    "--jitter-max-ms", "--jitter_max_ms", "--jitter-fast-accelerate", "--no-jitter-fast-accelerate",
    "--help"
  };

  // --- First pass: check for --config --- 
  for (size_t i = 0; i < args.size(); ++i) { // Use size_t for indexing vector
    const std::string& arg = args[i]; // Get argument by reference
    if (arg == "--config" && i + 1 < args.size()) {
      opts.config_path = args[i + 1];
      break; // Found config, stop first pass
    } else if (arg.find("--config=") == 0) {
      opts.config_path = arg.substr(9);
      break; // Found config, stop first pass
    } else if (arg == "--help") {
      opts.help = true;
      return opts;
    }
  }
  
  // --- Load from config file if specified ---
  // --- Re-enable JSON loading ---
  if (!opts.config_path.empty()) {
    // Use C-style file I/O to avoid potential std::ifstream issues
    FILE* fp = fopen(opts.config_path.c_str(), "rb");
    if (fp) {
      RTC_LOG(LS_VERBOSE) << "JSON C-IO: Config file opened successfully.";
      std::string contents;
      fseek(fp, 0, SEEK_END);
      contents.resize(ftell(fp));
      rewind(fp);
      size_t bytes_read = fread(&contents[0], 1, contents.size(), fp);
      fclose(fp);
      if(bytes_read == contents.size())
        RTC_LOG(LS_VERBOSE) << "JSON C-IO: Read " << contents.size() << " bytes.";

      Json::Value config_json;
      Json::CharReaderBuilder reader_builder;
      std::string errs;
      std::unique_ptr<Json::CharReader> reader(reader_builder.newCharReader());
      bool parsingSuccessful = reader->parse(
          contents.data(), contents.data() + contents.size(), 
          &config_json, &errs);
      RTC_LOG(LS_VERBOSE) << "JSON C-IO: Parsing result: " << (parsingSuccessful ? "Success" : "Failure"); // Log parse result

      if (parsingSuccessful) {
        RTC_LOG(LS_VERBOSE) << "JSON C-IO: Parsing succeeded. Checking members..."; // Log before member checks

        // Explicitly parse each option without macros
        // Strings
        if (config_json.isMember("mode") && config_json["mode"].isString()) {
             RTC_LOG(LS_INFO) << "Config mode: " << config_json["mode"].asString(); // Log value
             opts.mode = config_json["mode"].asString(); // Direct assignment (Uncommented)
        }
        if (config_json.isMember("whisper_model") && config_json["whisper_model"].isString()) {
             RTC_LOG(LS_INFO) << "JSON: Found whisper_model: " << config_json["whisper_model"].asString(); // Log value
             opts.whisper_model = expandHomePath(config_json["whisper_model"].asString());
        }
        if (config_json.isMember("llama_model") && config_json["llama_model"].isString()) {
             RTC_LOG(LS_INFO) << "Config llama_model: " << config_json["llama_model"].asString(); // Log value
             opts.llama_model = expandHomePath(config_json["llama_model"].asString());
        }
        if (config_json.isMember("llava_mmproj") && config_json["llava_mmproj"].isString()) {
             RTC_LOG(LS_INFO) << "Config llava_mmproj: " << config_json["llava_mmproj"].asString(); // Log value
             opts.llava_mmproj = expandHomePath(config_json["llava_mmproj"].asString());
        }
        if (config_json.isMember("webrtc_cert_path") && config_json["webrtc_cert_path"].isString()) {
             RTC_LOG(LS_INFO) << "Config webrtc_cert_path: " << config_json["webrtc_cert_path"].asString(); // Log value
             opts.webrtc_cert_path = expandHomePath(config_json["webrtc_cert_path"].asString());
             RTC_LOG(LS_INFO) << "Expanded webrtc_cert_path: " << opts.webrtc_cert_path;
        }
        if (config_json.isMember("webrtc_key_path") && config_json["webrtc_key_path"].isString()) {
             RTC_LOG(LS_INFO) << "Config webrtc_key_path: " << config_json["webrtc_key_path"].asString(); // Log value
             opts.webrtc_key_path = expandHomePath(config_json["webrtc_key_path"].asString());
             RTC_LOG(LS_INFO) << "Expanded webrtc_key_path: " << opts.webrtc_key_path;
        }
        if (config_json.isMember("webrtc_speech_initial_playout_wav") && config_json["webrtc_speech_initial_playout_wav"].isString()) {
             RTC_LOG(LS_INFO) << "Config initial playout_wav: " << config_json["webrtc_speech_initial_playout_wav"].asString(); // Log value
             opts.webrtc_speech_initial_playout_wav = expandHomePath(config_json["webrtc_speech_initial_playout_wav"].asString());
        }
        if (config_json.isMember("llama_llava_yuv") && config_json["llama_llava_yuv"].isString()) {
             RTC_LOG(LS_INFO) << "Config llama_llava_yuv: " << config_json["llama_llava_yuv"].asString(); // Log value
             std::vector<std::string> yuv_dimensions = stringSplit(config_json["llama_llava_yuv"].asString(), ";");
             opts.llama_llava_yuv = expandHomePath(yuv_dimensions[0]);
             std::vector<std::string> yuv_width_height = stringSplit(yuv_dimensions[1], "x");
             opts.llama_llava_yuv_width = std::stoi(yuv_width_height[0]);
             opts.llama_llava_yuv_height = std::stoi(yuv_width_height[1]);
        }
        if (config_json.isMember("address") && config_json["address"].isString()) {
             RTC_LOG(LS_INFO) << "Config address: " << config_json["address"].asString(); // Log value
             opts.address = config_json["address"].asString();
        }
        if (config_json.isMember("audio_codec") && config_json["audio_codec"].isString()) {
             opts.audio_codec = config_json["audio_codec"].asString();
        }
        if (config_json.isMember("opus_bitrate") && config_json["opus_bitrate"].isInt()) {
             opts.opus_bitrate_bps = config_json["opus_bitrate"].asInt();
        }
        if (config_json.isMember("record_dir") && config_json["record_dir"].isString()) {
             opts.record_dir = expandHomePath(config_json["record_dir"].asString());
        }
        if (config_json.isMember("inject_wav") && config_json["inject_wav"].isString()) {
             opts.inject_wav = expandHomePath(config_json["inject_wav"].asString());
        }
        if (config_json.isMember("cetacall_model_dir") && config_json["cetacall_model_dir"].isString()) {
             opts.cetacall_model_dir = expandHomePath(config_json["cetacall_model_dir"].asString());
        }
        if (config_json.isMember("cetacall_manifest") && config_json["cetacall_manifest"].isString()) {
             opts.cetacall_manifest = expandHomePath(config_json["cetacall_manifest"].asString());
        }
        if (config_json.isMember("cetacall_ctx") && config_json["cetacall_ctx"].isInt()) {
             opts.cetacall_ctx = config_json["cetacall_ctx"].asInt();
        }
        if (config_json.isMember("cetacall_new") && config_json["cetacall_new"].isInt()) {
             opts.cetacall_new = config_json["cetacall_new"].asInt();
        }
        if (config_json.isMember("cetacall_decode") && config_json["cetacall_decode"].isString()) {
             opts.cetacall_decode = config_json["cetacall_decode"].asString();
        }
        if (config_json.isMember("cetacall_pack") && config_json["cetacall_pack"].isString()) {
             opts.cetacall_pack = config_json["cetacall_pack"].asString();
        }
        if (config_json.isMember("cetacall_frames_per_packet") && config_json["cetacall_frames_per_packet"].isInt()) {
             opts.cetacall_frames_per_packet = config_json["cetacall_frames_per_packet"].asInt();
        }
        if (config_json.isMember("jitter_max_ms") && config_json["jitter_max_ms"].isInt()) {
             opts.jitter_max_ms = config_json["jitter_max_ms"].asInt();
        }
        if (config_json.isMember("opus_ptime") && config_json["opus_ptime"].isInt()) {
             opts.opus_ptime_ms = config_json["opus_ptime"].asInt();
        }
        if (config_json.isMember("opus_dtx") && config_json["opus_dtx"].isBool()) {
             opts.opus_dtx = config_json["opus_dtx"].asBool();
        }
        if (config_json.isMember("turns")) {
            const Json::Value& t = config_json["turns"];
            if (t.isString()) {
                // Simple string "turn:host:port,user,pass"
                RTC_LOG(LS_INFO) << "Config has turns params (string)";
                opts.turns = t.asString();
            } else if (t.isArray()) {
                if (t.size() >= 3 && t[0].isString()) {
                    std::string joined;
                    for (Json::ArrayIndex i = 0; i < t.size(); ++i) {
                        if (!t[i].isString()) continue;
                        if (!joined.empty()) joined += ";";
                        joined += t[i].asString();
                    }
                    opts.turns = joined;
                    RTC_LOG(LS_INFO) << "Config TURN list loaded, credentials not shown";
                } else if (t.size() > 0 && t[0].isArray()) {
                    std::string joined;
                    for (Json::ArrayIndex j = 0; j < t.size(); ++j) {
                        const Json::Value& entry = t[j];
                        if (!entry.isArray() || entry.size() < 3) continue;
                        for (Json::ArrayIndex k = 0; k < entry.size(); ++k) {
                            if (!entry[k].isString()) continue;
                            if (!joined.empty()) joined += ";";
                            joined += entry[k].asString();
                        }
                    }
                    if (!joined.empty()) {
                        opts.turns = joined;
                        RTC_LOG(LS_INFO) << "Config TURN entries loaded, credentials not shown";
                    }
                } else {
                    RTC_LOG(LS_WARNING) << "`turns` array has unexpected structure; ignored.";
                }
            } else {
                RTC_LOG(LS_WARNING) << "`turns` is neither string nor array – ignored";
            }
        }
        if (config_json.isMember("vpn") && config_json["vpn"].isString()) {
             RTC_LOG(LS_INFO) << "Config vpn: " << config_json["vpn"].asString(); // Log value
             opts.vpn = config_json["vpn"].asString();
        }
        if (config_json.isMember("camera") && config_json["camera"].isString()) {
             RTC_LOG(LS_INFO) << "Config camera: " << config_json["camera"].asString();
             opts.camera = config_json["camera"].asString();
        }
        if (config_json.isMember("talking_face") && config_json["talking_face"].isString()) {
             opts.talking_face = expandHomePath(config_json["talking_face"].asString());
             opts.video = true;
        }
        if (config_json.isMember("bonjour_name") && config_json["bonjour_name"].isString()) {
             RTC_LOG(LS_INFO) << "Config bonjour_name: " << config_json["bonjour_name"].asString();
             opts.bonjour_name = config_json["bonjour_name"].asString();
        }
        if (config_json.isMember("user_name") && config_json["user_name"].isString()) {
             RTC_LOG(LS_INFO) << "Config user_name: " << config_json["user_name"].asString();
             opts.user_name = config_json["user_name"].asString();
        }
        if (config_json.isMember("target_name") && config_json["target_name"].isString()) {
             RTC_LOG(LS_INFO) << "Config target_name: " << config_json["target_name"].asString();
             opts.target_name = config_json["target_name"].asString();
        }
        if (config_json.isMember("room_name") && config_json["room_name"].isString()) {
             RTC_LOG(LS_INFO) << "Config room_name: " << config_json["room_name"].asString();
             opts.room_name = config_json["room_name"].asString();
        }
        if (config_json.isMember("language") && config_json["language"].isString()) {
             RTC_LOG(LS_INFO) << "Config language: " << config_json["language"].asString();
             opts.language = config_json["language"].asString();
        }
        if (config_json.isMember("whispers")) {
            const Json::Value& w = config_json["whispers"];

            if (w.isArray()) {                       // simple  ["foo","bar"]
                for (const auto& v : w) {
                    if (v.isString()) opts.whispers.push_back(v.asString());
                }
            } else if (w.isObject()) {               // i18n  { "en":[...], "zh":[...] }
                for (const auto& lang : w.getMemberNames()) {
                    const Json::Value& arr = w[lang];
                    if (!arr.isArray()) continue;
                    for (const auto& v : arr) {
                        if (v.isString()) opts.whispers.push_back(v.asString());
                    }
                }
            } else {
                RTC_LOG(LS_WARNING) << "`whispers` is neither array nor object – ignored";
            }
        }
        // Thread counts (0 = auto)
        if (config_json.isMember("whisper_threads") && config_json["whisper_threads"].isInt()) {
             opts.whisper_threads = config_json["whisper_threads"].asInt();
             RTC_LOG(LS_INFO) << "Config whisper_threads: " << opts.whisper_threads;
        }
        if (config_json.isMember("llama_threads") && config_json["llama_threads"].isInt()) {
             opts.llama_threads = config_json["llama_threads"].asInt();
             RTC_LOG(LS_INFO) << "Config llama_threads: " << opts.llama_threads;
        }
        if (config_json.isMember("tts_threads") && config_json["tts_threads"].isInt()) {
             opts.tts_threads = config_json["tts_threads"].asInt();
             RTC_LOG(LS_INFO) << "Config tts_threads: " << opts.tts_threads;
        }
        // Booleans
        if (config_json.isMember("encryption") && config_json["encryption"].isBool()) {
             RTC_LOG(LS_INFO) << "Config encryption: " << config_json["encryption"].asBool(); // Log value
             opts.encryption = config_json["encryption"].asBool();
        }
        if (config_json.isMember("whisper") && config_json["whisper"].isBool()) {
             RTC_LOG(LS_INFO) << "Config whisper: " << config_json["whisper"].asBool(); // Log value
             opts.whisper = config_json["whisper"].asBool();
        }
        if (config_json.isMember("llama") && config_json["llama"].isBool()) {
             RTC_LOG(LS_INFO) << "Config llama: " << config_json["llama"].asBool(); // Log value
             opts.llama = config_json["llama"].asBool();
        }
        if (config_json.isMember("video") && config_json["video"].isBool()) {
             RTC_LOG(LS_INFO) << "Config video: " << config_json["video"].asBool(); // Log value
             opts.video = config_json["video"].asBool();
        }
        if (config_json.isMember("websocket_signaling") && config_json["websocket_signaling"].isBool()) {
             RTC_LOG(LS_INFO) << "Config websocket_signaling: " << config_json["websocket_signaling"].asBool();
             opts.websocket_signaling = config_json["websocket_signaling"].asBool();
        }
        if (config_json.isMember("websocket_port") && config_json["websocket_port"].isInt()) {
             RTC_LOG(LS_INFO) << "Config websocket_port: " << config_json["websocket_port"].asInt();
             opts.websocket_port = config_json["websocket_port"].asInt();
        }
        for (auto [key, field] : {std::pair{"call_setup_timeout_ms", &opts.call_setup_timeout_ms},
                                  std::pair{"media_grace_ms", &opts.media_grace_ms},
                                  std::pair{"hangup_ack_timeout_ms", &opts.hangup_ack_timeout_ms}}) {
          if (config_json.isMember(key) && config_json[key].isInt()) {
            *field = config_json[key].asInt();
            RTC_LOG(LS_INFO) << "Config " << key << ": " << *field;
          }
        }

        if (config_json.isMember("tts_voice") && config_json["tts_voice"].isString()) {
          opts.tts_voice = config_json["tts_voice"].asString();
        }

        RTC_LOG(LS_INFO) << "Loaded options from config file: " << opts.config_path;
      } else {
        RTC_LOG(LS_ERROR) << "Failed to parse config file " << opts.config_path << " from buffer: " << errs;
      }
    } else {
      RTC_LOG(LS_WARNING) << "Could not open config file with fopen: " << opts.config_path;
    }
  }
  // End of JSON loading

  // Helper function to check if string is an address
  auto isAddress = [](const std::string& str) {
    // Allow simple port numbers like ":3478"
    if (str.length() > 1 && str[0] == ':') {
        const char* start_ptr = str.c_str() + 1;
        char* end_ptr = nullptr;
        errno = 0; // Reset errno before calling strtol
        long port_val = strtol(start_ptr, &end_ptr, 10);
        // Check for conversion errors (errno != 0), 
        // ensure the whole string was consumed (*end_ptr == '\0'),
        // and check if the port is in the valid range.
        if (errno == 0 && end_ptr != start_ptr && *end_ptr == '\0' && port_val >= 0 && port_val <= 65535) {
            return true; // Looks like a valid port number
        } else {
            return false; // Conversion failed or invalid port range
        }
    }
    // Check for standard IP:PORT or hostname:PORT
    size_t colon_pos = str.find(':');
    return colon_pos != std::string::npos && colon_pos > 0 && colon_pos < str.length() - 1;
  };

  // --- Second pass: parse command-line arguments (overriding config) ---
  for (size_t i = 0; i < args.size(); ++i) { // Use size_t for indexing vector
    const std::string& arg = args[i]; // Get argument by reference

    // Skip the --config argument itself in the second pass
    if (arg == "--config" && i + 1 < args.size()) {
      i++; // Skip the path value as well
      continue;
    } else if (arg.find("--config=") == 0) {
      continue;
    }

    // Handle parameters with values
    if (arg.find("--mode=") == 0) {
      opts.mode = arg.substr(7);
    } else if (arg.find("--whisper_model=") == 0) {
      opts.whisper_model = arg.substr(16);  // Length of "--whisper_model="
    } else if (arg.find("--llama_model=") == 0) {
      opts.llama_model = arg.substr(14);  // Length of "--llama_model="
    } else if (arg.find("--llava_mmproj=") == 0) {
      opts.llava_mmproj = arg.substr(14);  // Length of "--llava_mmproj="
    } else if (arg.find("--webrtc_cert_path=") == 0) {
      opts.webrtc_cert_path = arg.substr(19);
    } else if (arg.find("--webrtc_key_path=") == 0) {
      opts.webrtc_key_path = arg.substr(18);
    } else if (arg.find("--webrtc_speech_initial_playout_wav=") == 0) {
      opts.webrtc_speech_initial_playout_wav = arg.substr(36);
    } else if (arg.find("--llama_llava_yuv=") == 0) {
      opts.llama_llava_yuv = arg.substr(16);
    } else if (arg.find("--turns=") == 0) {
      opts.turns = arg.substr(8);
      // Remove single quotes if present
      opts.turns.erase(remove(opts.turns.begin(), opts.turns.end(), '\''), opts.turns.end());
    } else if (arg.find("--vpn=") == 0) { 
        opts.vpn = arg.substr(6);
    } else if (arg.find("--camera=") == 0) {
        opts.camera = stripQuotes(arg.substr(9));
    } else if (arg.find("--talking_face=") == 0) {
        opts.talking_face = expandHomePath(stripQuotes(arg.substr(15)));
        opts.video = true;
    } else if (arg.find("--bonjour_name=") == 0) {
        opts.bonjour_name = arg.substr(15);
    } else if (arg.find("--user_name=") == 0) {
        opts.user_name = arg.substr(12);
    } else if (arg.find("--target_name=") == 0) {
        opts.target_name = arg.substr(14);
    } else if (arg.find("--room_name=") == 0) {
        opts.room_name = arg.substr(12);
    } else if (arg.find("--websocket_port=") == 0) {
        opts.websocket_port = std::stoi(arg.substr(17));
    } else if (arg.find("--call_setup_timeout_ms=") == 0) {
        opts.call_setup_timeout_ms = std::stoi(arg.substr(24));
    } else if (arg.find("--media_grace_ms=") == 0) {
        opts.media_grace_ms = std::stoi(arg.substr(17));
    } else if (arg.find("--hangup_ack_timeout_ms=") == 0) {
        opts.hangup_ack_timeout_ms = std::stoi(arg.substr(24));
    } else if (arg.find("--tts_voice=") == 0) {
        opts.tts_voice = arg.substr(12);
    } else if (arg.find("--signal-url=") == 0 || arg.find("--signal_url=") == 0) {
        const auto eq = arg.find('=');
        opts.signal_url = stripQuotes(arg.substr(eq + 1));
    } else if (arg.find("--token-file=") == 0 || arg.find("--token_file=") == 0) {
        const auto eq = arg.find('=');
        opts.token_file = stripQuotes(arg.substr(eq + 1));
    } else if (arg == "--token-query") {
        opts.token_in_query = true;
    } else if (arg == "--no-token-query") {
        opts.token_in_query = false;
    } else if (arg == "--force-turn-relay" || arg == "--force_turn_relay") {
        opts.force_turn_relay = true;
    } else if (arg.find("--turns-file=") == 0 || arg.find("--turns_file=") == 0) {
        const auto eq = arg.find('=');
        opts.turns_file = stripQuotes(arg.substr(eq + 1));
    } else if (arg.find("--token-env=") == 0 || arg.find("--token_env=") == 0) {
        const auto eq = arg.find('=');
        opts.token_env = stripQuotes(arg.substr(eq + 1));
    } else if (arg.find("--ca-file=") == 0 || arg.find("--ca_file=") == 0) {
        const auto eq = arg.find('=');
        opts.ca_file = stripQuotes(arg.substr(eq + 1));
    } else if (arg.find("--stun=") == 0) {
        std::string spec = stripQuotes(arg.substr(7));
        std::stringstream stun_ss(spec);
        std::string one;
        while (std::getline(stun_ss, one, ',')) {
            if (!one.empty()) opts.stun_urls.push_back(one);
        }
    } else if (arg.find("--codec=") == 0) {
        opts.video_codec = arg.substr(8);
        opts.video = true;
    } else if (arg.find("--res=") == 0) {
        std::string spec = arg.substr(6);
        auto x = spec.find('x');
        if (x == std::string::npos) x = spec.find('X');
        if (x != std::string::npos) {
            opts.video_width = std::atoi(spec.substr(0, x).c_str());
            opts.video_height = std::atoi(spec.substr(x + 1).c_str());
            opts.video = true;
        }
    } else if (arg.find("--fps=") == 0) {
        opts.video_fps = std::atoi(arg.substr(6).c_str());
        opts.video = true;
    } else if (arg.find("--video-source=") == 0 || arg.find("--video_source=") == 0) {
        const auto eq = arg.find('=');
        opts.video_source = arg.substr(eq + 1);
        opts.video = true;
    } else if (arg.find("--audio-codec=") == 0 || arg.find("--audio_codec=") == 0) {
        const auto eq = arg.find('=');
        opts.audio_codec = arg.substr(eq + 1);
    } else if (arg.find("--opus-bitrate=") == 0 || arg.find("--opus_bitrate=") == 0) {
        const auto eq = arg.find('=');
        opts.opus_bitrate_bps = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg.find("--opus-ptime=") == 0 || arg.find("--opus_ptime=") == 0) {
        const auto eq = arg.find('=');
        opts.opus_ptime_ms = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg == "--cetacall-dtx" || arg == "--cetacall-dtx") {
        opts.cetacall_dtx = true;
    } else if (arg == "--no-cetacall-dtx" || arg == "--no-cetacall-dtx") {
        opts.cetacall_dtx = false;
    } else if (arg == "--srtp-tag32" || arg == "--srtp_tag32") {
        opts.srtp_tag32 = 1;
    } else if (arg == "--no-srtp-tag32" || arg == "--no-srtp_tag32") {
        opts.srtp_tag32 = 0;
    } else if (arg.find("--jitter-max-ms=") == 0 || arg.find("--jitter_max_ms=") == 0) {
        opts.jitter_max_ms = std::atoi(arg.substr(arg.find('=') + 1).c_str());
    } else if (arg == "--jitter-fast-accelerate" || arg == "--jitter_fast_accelerate") {
        opts.jitter_fast_accelerate = 1;
    } else if (arg == "--no-jitter-fast-accelerate" || arg == "--no-jitter_fast_accelerate") {
        opts.jitter_fast_accelerate = 0;
    } else if (arg.find("--audio-rtcp-ms=") == 0 || arg.find("--audio_rtcp_ms=") == 0) {
        opts.audio_rtcp_ms = std::atoi(arg.substr(arg.find('=') + 1).c_str());
    } else if (arg == "--rtp-extensions" || arg == "--rtp_extensions") {
        opts.rtp_header_extensions = 1;
    } else if (arg == "--no-rtp-extensions" || arg == "--no-rtp_extensions") {
        opts.rtp_header_extensions = 0;
    } else if (arg == "--opus-dtx" || arg == "--opus_dtx") {
        opts.opus_dtx = true;
    } else if (arg == "--no-opus-dtx" || arg == "--no-opus_dtx") {
        opts.opus_dtx = false;
    } else if (arg.find("--record-dir=") == 0 || arg.find("--record_dir=") == 0) {
        const auto eq = arg.find('=');
        opts.record_dir = arg.substr(eq + 1);
    } else if (arg.find("--voice-swap-udp=") == 0 || arg.find("--voice_swap_udp=") == 0) {
        opts.voice_swap_udp = std::atoi(arg.substr(arg.find('=') + 1).c_str());
    } else if (arg.find("--voice-swap-return-udp=") == 0 ||
               arg.find("--voice_swap_return_udp=") == 0) {
        opts.voice_swap_return_udp = std::atoi(arg.substr(arg.find('=') + 1).c_str());
    } else if (arg.find("--voice-swap-mic-udp=") == 0 || arg.find("--voice_swap_mic_udp=") == 0) {
        opts.voice_swap_mic_udp = std::atoi(arg.substr(arg.find('=') + 1).c_str());
    } else if (arg.find("--voice-swap-script=") == 0 || arg.find("--voice_swap_script=") == 0) {
        opts.voice_swap_script = arg.substr(arg.find('=') + 1);
    } else if (arg.find("--voice-swap-voices=") == 0 || arg.find("--voice_swap_voices=") == 0) {
        opts.voice_swap_voices = arg.substr(arg.find('=') + 1);
    } else if (arg.find("--voice-swap=") == 0 || arg.find("--voice_swap=") == 0) {
        opts.voice_swap = arg.substr(arg.find('=') + 1);
    } else if (arg == "--voice-swap-mute") {
        opts.voice_swap_mute = true;
    } else if (arg == "--no-voice-swap-mute") {
        opts.voice_swap_mute = false;
    } else if (arg.find("--inject-wav=") == 0 || arg.find("--inject_wav=") == 0) {
        const auto eq = arg.find('=');
        opts.inject_wav = arg.substr(eq + 1);
    } else if (arg.find("--cetacall-model-dir=") == 0 || arg.find("--cetacall-model-dir=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_model_dir = arg.substr(eq + 1);
    } else if (arg.find("--cetacall-manifest=") == 0 || arg.find("--cetacall-manifest=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_manifest = arg.substr(eq + 1);
    } else if (arg.find("--cetacall-ctx=") == 0 || arg.find("--cetacall-ctx=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_ctx = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg.find("--cetacall-new=") == 0 || arg.find("--cetacall-new=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_new = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg.find("--cetacall-decode=") == 0 || arg.find("--cetacall-decode=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_decode = arg.substr(eq + 1);
    } else if (arg.find("--cetacall-encoder-compute=") == 0 || arg.find("--cetacall_encoder_compute=") == 0) {
        opts.cetacall_encoder_compute = arg.substr(arg.find('=') + 1);
    } else if (arg.find("--cetacall-encoder=") == 0 || arg.find("--cetacall_encoder=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_encoder = arg.substr(eq + 1);
    } else if (arg.find("--quality=") == 0) {
        opts.quality = arg.substr(10);
    } else if (arg.find("--impair-loss=") == 0 || arg.find("--impair_loss=") == 0) {
        const auto eq = arg.find('=');
        opts.impair_loss_pct = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg.find("--impair-jitter-ms=") == 0 || arg.find("--impair_jitter_ms=") == 0) {
        const auto eq = arg.find('=');
        opts.impair_jitter_ms = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg.find("--aec=") == 0) {
        const std::string value = arg.substr(6);
        if (value == "on" || value == "1" || value == "true") opts.aec = true;
        else if (value == "off" || value == "0" || value == "false") opts.aec = false;
        else if (value == "vpio" || value == "aec3") { opts.aec = true; opts.aec_mode = value; }
        else opts.parse_error = "aec must be on, off, vpio, or aec3";
    } else if (arg.find("--cetacall-pack=") == 0 || arg.find("--cetacall-pack=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_pack = arg.substr(eq + 1);
    } else if (arg.find("--cetacall-frames-per-packet=") == 0 ||
               arg.find("--cetacall-frames-per-packet=") == 0) {
        const auto eq = arg.find('=');
        opts.cetacall_frames_per_packet = std::atoi(arg.substr(eq + 1).c_str());
    } else if (arg.find("--audio=") == 0) {
        opts.audio = arg.substr(8);
    } else if (arg.find("--stats-jsonl=") == 0) {
        opts.stats_jsonl = arg.substr(14);
    } else if (arg.find("--stats=") == 0) {
        opts.stats_interval_sec = std::atoi(arg.substr(8).c_str());
    } else if (arg.find("--duration=") == 0) {
        opts.call_duration_sec = std::atoi(arg.substr(11).c_str());
    }
    // Handle flags
    if (arg == "--encryption") {
      RTC_LOG(LS_INFO) << "Args set encryption on";
      opts.encryption = true;
      encryption_set = true;
    } else if (arg == "--no-encryption") {
      RTC_LOG(LS_INFO) << "Args set encryption off";
      opts.encryption = false;
      encryption_off = true;
    } else if (arg == "--whisper") {
      RTC_LOG(LS_INFO) << "Args set whisper on";
      opts.whisper = true;
    } else if (arg == "--no-whisper") {
      RTC_LOG(LS_INFO) << "Args set whisper off";
      opts.whisper = false;
    } else if (arg == "--llama") {
      RTC_LOG(LS_INFO) << "Args set llama on";
      opts.llama = true;
    } else if (arg == "--no-llama") {
      RTC_LOG(LS_INFO) << "Args set llama off";
      opts.llama = false;
    } else if (arg == "--video") { 
      RTC_LOG(LS_INFO) << "Args set video on";
      opts.video = true;
    } else if (arg == "--no-video") { 
      RTC_LOG(LS_INFO) << "Args set video off";
      opts.video = false; 
    } else if (arg == "--websocket_signaling") {
      RTC_LOG(LS_INFO) << "Args set websocket_signaling on";
      opts.websocket_signaling = true;
    } else if (arg == "--no-websocket_signaling") {
      RTC_LOG(LS_INFO) << "Args set websocket_signaling off";
      opts.websocket_signaling = false;
    } else if (arg == "--bonjour") { 
      RTC_LOG(LS_INFO) << "Args set bonjour on";
      opts.bonjour = true;
    } else if (arg == "--no-bonjour") { 
      RTC_LOG(LS_INFO) << "Args set bonjour off";
      opts.bonjour = false;
    }
    // Handle address in any position (must not be another known flag/option)
    else if (arg.rfind("--", 0) != 0 && isAddress(arg)) {
       opts.address = arg;
       // Only guess mode if not explicitly set or loaded from config
       if (opts.mode.empty()) {
           // Guess caller if it contains '.', otherwise callee (including simple port)
           opts.mode = (arg.find('.') != std::string::npos) ? "caller" : "callee";
       }
    } else if (arg.rfind("--", 0) == 0) {
        // Only warn if not a known option
        std::string opt_name = arg.substr(0, arg.find('=') != std::string::npos ? arg.find('=') : arg.length());
        if (known_options.find(opt_name) == known_options.end()) {
            RTC_LOG(LS_WARNING) << "Unknown option: " << arg;
        }
    } else {
       // Treat as address if not starting with -- and isAddress passed? (Covered above)
       // Or potentially handle positional arguments if needed
    }
  }
  
  RTC_LOG(LS_VERBOSE) << "After cmd line pass - opts.whisper: " << opts.whisper; // Log after 2nd pass

  // Final check: If mode is still empty after parsing everything, default to caller
  if(opts.mode.empty()) {
      opts.mode = "caller";
  }

  // Auto-generate user_name if missing
  if (opts.user_name.empty()) {
    static const char* names[] = {"alice", "bob", "carl", "dave", "eve", "frank", "grace", "heidi", "ivan", "judy"};
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> name_dist(0, sizeof(names)/sizeof(names[0]) - 1);
    std::uniform_int_distribution<> hex_dist(0, 15);
    std::ostringstream suffix;
    suffix << "-";
    for (int i = 0; i < 4; ++i) suffix << std::hex << hex_dist(gen);
    opts.user_name = std::string(names[name_dist(gen)]) + suffix.str();
    RTC_LOG(LS_INFO) << "Auto-generated user_name: " << opts.user_name;
  }

  // Restore environment variable handling
  // Load environment variables if paths not provided by command line or config
  // (Note: env vars are now lowest priority)
  if (opts.webrtc_cert_path.empty() || opts.webrtc_cert_path == "cert.pem") { // Check against default too
    if (const char* env_cert = std::getenv("WEBRTC_CERT_PATH")) {
      opts.webrtc_cert_path = env_cert;
    }
  }
  if (opts.webrtc_key_path.empty() || opts.webrtc_key_path == "key.pem") { // Check against default too
    if (const char* env_key = std::getenv("WEBRTC_KEY_PATH")) {
      opts.webrtc_key_path = env_key;
    }
  }
  if (opts.webrtc_speech_initial_playout_wav.empty() || opts.webrtc_speech_initial_playout_wav == "play.wav") { // Check against default too
    if (const char* env_wav =
            std::getenv("WEBRTC_SPEECH_INITIAL_PLAYOUT_WAV")) {
      opts.webrtc_speech_initial_playout_wav = env_wav;
    }
  }
  if (opts.whisper_model.empty()) {
    if (const char* env_whisper = std::getenv("WHISPER_MODEL")) {
      opts.whisper_model = env_whisper;
    }
  }
  // Set env var if whisper model is set (potentially from config or cmd line)
  if (!opts.whisper_model.empty()) {
    setenv("WHISPER_MODEL", opts.whisper_model.c_str(), 1); // Use 1 to overwrite
  }

  if (opts.llama_model.empty()) {
    if (const char* env_llama = std::getenv("LLAMA_MODEL")) {
      opts.llama_model = env_llama;
    }
  }
   // Set env var if llama model is set (potentially from config or cmd line)
  if (!opts.llama_model.empty()) {
    setenv("LLAMA_MODEL", opts.llama_model.c_str(), 1); // Use 1 to overwrite
  }
  if (opts.vpn.empty()) { 
    if (const char* env_vpn = std::getenv("VPN")) {
      opts.vpn = env_vpn;
    }
  }

  if (opts.signal_url.empty() &&
      (opts.address.rfind("wss://", 0) == 0 || opts.address.rfind("ws://", 0) == 0)) {
    opts.signal_url = opts.address;
  }
  if (!opts.signal_url.empty()) {
    SignalEndpoint endpoint;
    std::string url_error;
    if (!ParseSignalUrl(opts.signal_url, endpoint, url_error)) {
      opts.parse_error = url_error;
    } else if (!encryption_set && !encryption_off && endpoint.ssl) {
      opts.encryption = true;
    }
  }
  for (const auto& stun : opts.stun_urls) {
    std::string ice_error;
    if (!IceUrlUsesHostname(stun, ice_error)) {
      opts.parse_error = ice_error;
      break;
    }
  }
  if (!opts.turns_file.empty()) {
    if (!opts.turns.empty()) {
      opts.parse_error = "use --turns-file without --turns so credentials stay off the command line";
    } else {
      std::string loaded;
      std::string file_error;
      if (!LoadTurnsFile(opts.turns_file, loaded, file_error)) {
        opts.parse_error = file_error;
      } else {
        opts.turns = loaded;
      }
    }
  }
  if (opts.parse_error.empty() && !opts.turns.empty()) {
    std::vector<std::string> parts = stringSplit(opts.turns, ";");
    for (size_t i = 0; i + 2 < parts.size(); i += 3) {
      std::string ice_error;
      if (!IceUrlUsesHostname(parts[i], ice_error)) {
        opts.parse_error = ice_error;
        break;
      }
    }
  }
  if (opts.video) {
    if (opts.video_fps <= 0) opts.video_fps = 30;
    if (opts.video_fps > 60) {
      RTC_LOG(LS_WARNING) << "fps " << opts.video_fps << " clamped to 60";
      opts.video_fps = 60;
    }
    if (opts.video_width <= 0 || opts.video_height <= 0) {
      opts.video_width = 1920;
      opts.video_height = 1080;
    }
    if (opts.video_source.empty()) {
      opts.video_source = opts.camera.empty() ? "pattern" : "camera";
    }
    std::string codec = opts.video_codec;
    for (char& c : codec) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (codec == "h.264") codec = "h264";
    if (!codec.empty() && codec != "h264" && codec != "vp8" && codec != "vp9") {
      RTC_LOG(LS_WARNING) << "Unknown --codec value; keeping H.264 preferred with VP8/VP9 fallback";
      codec.clear();
    }
    opts.video_codec = codec;
  }

  for (char& c : opts.audio_codec) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  // "cetacall" (the SDP name since Nov 25), "cetacall" and "cetacall" are aliases
  // of the internal option value "cetacall".
  if (opts.audio_codec == "cetacall" || opts.audio_codec == "cetacall" || opts.audio_codec == "cetacall") {
    opts.audio_codec = "cetacall";
  }
  if (!opts.audio_codec.empty() && opts.audio_codec != "opus" &&
      opts.audio_codec != "cetacall") {
    opts.parse_error = "audio-codec must be opus or cetacall";
  }
  for (char& c : opts.cetacall_decode) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  for (char& c : opts.cetacall_encoder) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (opts.cetacall_encoder != "auto" && opts.cetacall_encoder != "int8" && opts.cetacall_encoder != "fp16" &&
      opts.cetacall_encoder != "fp32") {
    opts.parse_error = "cetacall-encoder must be auto, int8, fp16, or fp32";
  }
  if (opts.cetacall_encoder_compute != "cpu" && opts.cetacall_encoder_compute != "ane" &&
      opts.cetacall_encoder_compute != "all") {
    opts.parse_error = "cetacall-encoder-compute must be cpu, ane, or all";
  }
  if (!opts.quality.empty() && opts.quality != "offline" && opts.quality != "factory" &&
      opts.quality != "aec") {
    opts.parse_error = "quality must be offline, factory, or aec";
  }
  if (opts.impair_loss_pct < 0 || opts.impair_loss_pct > 100) {
    opts.parse_error = "impair-loss must be 0..100";
  }
  if (opts.jitter_max_ms != -1 && opts.jitter_max_ms != 0 &&
      (opts.jitter_max_ms < 20 || opts.jitter_max_ms > 1000)) {
    opts.parse_error = "jitter-max-ms must be 0 (unlimited) or 20..1000";
  }
  if (opts.impair_jitter_ms < 0 || opts.impair_jitter_ms > 500) {
    opts.parse_error = "impair-jitter-ms must be 0..500";
  }
  if (opts.cetacall_decode != "ane" && opts.cetacall_decode != "cpu" &&
      opts.cetacall_decode != "all") {
    opts.parse_error = "cetacall-decode must be ane, cpu, or all";
  }
  if (opts.opus_bitrate_bps != 0 &&
      (opts.opus_bitrate_bps < 6000 || opts.opus_bitrate_bps > 510000)) {
    opts.parse_error = "opus-bitrate must be 6000..510000";
  }
  if (opts.opus_ptime_ms != 20 && opts.opus_ptime_ms != 40 && opts.opus_ptime_ms != 60) {
    opts.parse_error = "opus-ptime must be 20, 40, or 60";
  }
  for (char& c : opts.cetacall_pack) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  if (opts.cetacall_pack != "u16" && opts.cetacall_pack != "tight") {
    opts.parse_error = "cetacall-pack must be u16 or tight";
  }
  if (opts.cetacall_frames_per_packet < 1 || opts.cetacall_frames_per_packet > 4) {
    opts.parse_error = "cetacall-frames-per-packet must be 1, 2, 3, or 4";
  }

  RTC_LOG(LS_INFO) << "Mode used " << opts.mode; // Log final mode value
  return opts;
}

std::string getUsage(const Options opts) {
  std::stringstream usage;

  usage << "\\n--- Current Settings ---\\n"; // Header for clarity
  usage << "Mode: " << opts.mode << "\\n";
  usage << "Address: " << opts.address << "\\n";
  usage << "Encryption: " << (opts.encryption ? "enabled" : "disabled") << "\\n";
  usage << "Video: " << (opts.video ? "enabled" : "disabled") << "\\n";
  usage << "Whisper: " << (opts.whisper ? "enabled" : "disabled") << "\\n";
  if (opts.whisper) { // Only show model paths if whisper is enabled
      usage << "Whisper Model: " << (!opts.whisper_model.empty() ? opts.whisper_model : "(not set)") << "\\n";
      usage << "Llama Model: " << (!opts.llama_model.empty() ? opts.llama_model : "(not set)") << "\\n";
      usage << "Llava MMProj: " << (!opts.llava_mmproj.empty() ? opts.llava_mmproj : "(not set)") << "\\n";
  }
  usage << "WebRTC Cert Path: " << opts.webrtc_cert_path << "\\n";
  usage << "WebRTC Key Path: " << opts.webrtc_key_path << "\\n";
  usage << "WebRTC Speech Initial Playout WAV: "
        << opts.webrtc_speech_initial_playout_wav << "\\n";
  usage << "TURN Server: " << (opts.turns.empty() ? "(not set)" : "(configured, credentials not shown)") << "\\n";
  usage << "VPN Interface: " << (!opts.vpn.empty() ? opts.vpn : "(not set)") << "\\n";
  usage << "Camera: " << (!opts.camera.empty() ? opts.camera : "(not set)") << "\\n";
  if (!opts.config_path.empty()) {
      usage << "Config File Used: " << opts.config_path << "\\n";
  }
   usage << "------------------------\\n"; // Footer

  return usage.str();
}

// LOGGING

void DirectSetLoggingLevel(LoggingSeverity level) {
  webrtc::LogMessage::LogToDebug(static_cast<webrtc::LoggingSeverity>(level));
}

// CERTIFICATES

// Function to create a self-signed certificate
webrtc::scoped_refptr<webrtc::RTCCertificate> DirectCreateCertificate() {
  auto key_params = webrtc::KeyParams::RSA(2048);  // Use RSA with 2048-bit key
  auto identity = webrtc::SSLIdentity::Create("webrtc", key_params);
  if (!identity) {
    RTC_LOG(LS_ERROR) << "Failed to create SSL identity";
    return nullptr;
  }
  return webrtc::RTCCertificate::Create(std::move(identity));
}

// Function to read a file into a string
std::string DirectReadFile(const std::string& path) {
  std::ifstream file(path);
  if (!file.is_open()) {
    RTC_LOG(LS_ERROR) << "Failed to open file: " << path;
    return "";
  }
  std::ostringstream oss;
  oss << file.rdbuf();
  return oss.str();
}

// Function to load a certificate from PEM files
webrtc::scoped_refptr<webrtc::RTCCertificate> DirectLoadCertificate(
    const std::string& cert_path,
    const std::string& key_path) {
  // Read the certificate and key files
  std::string cert_pem = DirectReadFile(cert_path);
  std::string key_pem = DirectReadFile(key_path);

  if (cert_pem.empty() || key_pem.empty()) {
    RTC_LOG(LS_ERROR) << "Failed to read certificate or key file";
    return nullptr;
  }

  // Log the PEM strings for debugging
  RTC_LOG(LS_VERBOSE) << "Certificate PEM:\n" << cert_pem;
  RTC_LOG(LS_VERBOSE) << "Private Key PEM:\n" << key_pem;

  // Create an SSL identity from the PEM strings
  auto identity = webrtc::SSLIdentity::CreateFromPEMStrings(key_pem, cert_pem);
  if (!identity) {
    RTC_LOG(LS_ERROR) << "Failed to create SSL identity from PEM strings";
    return nullptr;
  }

  return webrtc::RTCCertificate::Create(std::move(identity));
}

// Function to load certificate from environment variables or fall back to
// CreateCertificate
DIRECT_API webrtc::scoped_refptr<webrtc::RTCCertificate> DirectLoadCertificateFromEnv(Options opts) {
  RTC_LOG(LS_INFO) << "DirectLoadCertificateFromEnv called with cert_path: '" << opts.webrtc_cert_path << "', key_path: '" << opts.webrtc_key_path << "'";
  
  // Get paths from environment variables
  const char* cert_path = opts.webrtc_cert_path.empty()
                              ? std::getenv("WEBRTC_CERT_PATH")
                              : opts.webrtc_cert_path.c_str();
  const char* key_path = opts.webrtc_key_path.empty()
                             ? std::getenv("WEBRTC_KEY_PATH")
                             : opts.webrtc_key_path.c_str();

  RTC_LOG(LS_INFO) << "Using cert_path: " << (cert_path ? cert_path : "NULL") << ", key_path: " << (key_path ? key_path : "NULL");

  if (cert_path && key_path) {
    RTC_LOG(LS_INFO) << "Loading certificate from " << cert_path << " and "
                     << key_path;
    auto certificate = DirectLoadCertificate(cert_path, key_path);
    if (certificate) {
      return certificate;
    }
    RTC_LOG(LS_WARNING) << "Failed to load certificate from files; falling "
                           "back to CreateCertificate";
  } else {
    RTC_LOG(LS_WARNING)
        << "Environment variables WEBRTC_CERT_PATH and WEBRTC_KEY_PATH not "
           "set; falling back to CreateCertificate";
  }

  // Fall back to CreateCertificate
  return DirectCreateCertificate();
}

DIRECT_API uint32_t DirectCreateRandomId() {
  return webrtc::CreateRandomId();
}

DIRECT_API std::string DirectCreateRandomUuid() {
  return webrtc::CreateRandomUuid();
}

DIRECT_API void DirectThreadSetName(webrtc::Thread* thread, const char* name) {
  if(thread && name && *name) {
    thread->SetName(name, nullptr);
  }
}

DIRECT_API webrtc::IceCandidateInterface* DirectCreateIceCandidate(
  const char* sdp_mid,
  int sdp_mline_index,
  const char* sdp,
  webrtc::SdpParseError* error) {
  
  std::string _sdp_mid = std::string(sdp_mid);
  std::string _sdp = std::string(sdp);
  return webrtc::CreateIceCandidate(_sdp_mid, sdp_mline_index, _sdp, error);                                                   
}


DIRECT_API std::unique_ptr<webrtc::SessionDescriptionInterface> DirectCreateSessionDescription(
    webrtc::SdpType type,
    const char* sdp,
    webrtc::SdpParseError* error) {

  std::string remote_sdp = std::string(sdp);
  return webrtc::CreateSessionDescription(type, remote_sdp, error);
}

namespace {

// Decodes one UTF-8 code point. Invalid or truncated sequences decode as
// U+FFFD (never allowed), advancing one byte so decoding always progresses.
void NextNicknameCodePoint(const std::string& s, size_t* i, uint32_t* cp) {
  const unsigned char c = static_cast<unsigned char>(s[*i]);
  size_t len = 1;
  uint32_t v = c;
  if (c < 0x80) {
    len = 1;
  } else if ((c & 0xE0) == 0xC0) {
    len = 2;
    v = c & 0x1F;
  } else if ((c & 0xF0) == 0xE0) {
    len = 3;
    v = c & 0x0F;
  } else if ((c & 0xF8) == 0xF0) {
    len = 4;
    v = c & 0x07;
  } else {
    ++*i;
    *cp = 0xFFFD;
    return;
  }
  if (*i + len > s.size()) {
    *i = s.size();
    *cp = 0xFFFD;
    return;
  }
  for (size_t k = 1; k < len; ++k) {
    const unsigned char cc = static_cast<unsigned char>(s[*i + k]);
    if ((cc & 0xC0) != 0x80) {
      ++*i;
      *cp = 0xFFFD;
      return;
    }
    v = (v << 6) | (cc & 0x3F);
  }
  *i += len;
  *cp = v;
}

// Latin, Cyrillic, or Chinese letters, ASCII digits, and . @ _ -.
// Keep in sync with LCIsAllowedNicknameCodePoint (iOS LCRoomCredentials.m)
// and NameLetters.isAllowedLetter (Android NameLetters.kt).
bool IsAllowedNicknameCodePoint(uint32_t cp) {
  if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return true;
  if (cp >= '0' && cp <= '9') return true;
  if (cp == '.' || cp == '@' || cp == '_' || cp == '-') return true;
  if (cp >= 0x00C0 && cp <= 0x024F) return cp != 0x00D7 && cp != 0x00F7;
  if (cp >= 0x1E00 && cp <= 0x1EFF) return true;
  if (cp >= 0x0400 && cp <= 0x04FF) return cp != 0x0482 && !(cp >= 0x0483 && cp <= 0x0489);
  if (cp >= 0x0500 && cp <= 0x052F) return true;
  if (cp >= 0x1C80 && cp <= 0x1C88) return true;
  if (cp >= 0xA640 && cp <= 0xA69F) {
    return !(cp == 0xA66F || (cp >= 0xA674 && cp <= 0xA67D) || cp == 0xA69E || cp == 0xA69F);
  }
  if (cp >= 0x3400 && cp <= 0x4DBF) return true;
  if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
  if (cp >= 0xF900 && cp <= 0xFAFF) return true;
  if (cp >= 0x20000 && cp <= 0x2EBE0) return true;
  if (cp >= 0x30000 && cp <= 0x323AF) return true;
  return false;
}

void AppendNicknameUtf8(std::string* out, uint32_t cp) {
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

}  // namespace

DIRECT_API std::string SanitizeRoomNickname(const std::string& raw) {
  // Keeps only Latin, Cyrillic, and Chinese letters, digits, and . @ _ -
  // (max 64 Unicode code points). Everything else is dropped.
  std::string out;
  out.reserve(raw.size());
  size_t i = 0;
  size_t count = 0;
  while (i < raw.size() && count < 64) {
    uint32_t cp = 0;
    NextNicknameCodePoint(raw, &i, &cp);
    if (IsAllowedNicknameCodePoint(cp)) {
      AppendNicknameUtf8(&out, cp);
      ++count;
    }
  }
  return out;
}
