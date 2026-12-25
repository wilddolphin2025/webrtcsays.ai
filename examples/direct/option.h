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

#pragma once

#include <memory>
#include <string>
#include <map>
#include <vector>
#include <thread>
#include <atomic>
#include <iostream>
#include <cstring>
#include <unistd.h>
#include <arpa/inet.h>
#include <cstdlib> // for std::getenv
#include <cstdio>  // for FILE, fopen, fclose
#include <fstream>
#include <sstream>
#include <future>
#include <algorithm>
#include <cstdlib> // for getenv

#include <sys/socket.h>
#include <netinet/tcp.h>

#ifndef DIRECT_EXPORT_H
#define DIRECT_EXPORT_H

#if defined(_MSC_VER)
    #define WHILLATS_EXPORT __declspec(dllexport)
    #define WHILLATS_IMPORT __declspec(dllimport)
#elif defined(__GNUC__)
    #define DIRECT_EXPORT __attribute__((visibility("default")))
    #define DIRECT_IMPORT __attribute__((visibility("default")))
#else
    #define DIRECT_EXPORT
    #define DIRECT_IMPORT
#endif

#ifdef DIRECT_BUILDING_DLL
    #define DIRECT_API DIRECT_EXPORT
#else
    #define DIRECT_API DIRECT_IMPORT
#endif

enum LoggingSeverity {
  AS_VERBOSE,
  AS_INFO,
  AS_WARNING,
  AS_ERROR,
  AS_NONE,
};

#ifdef RTC_BASE_LOGGING_H_

#define AS_VERBOSE LS_VERBOSE
#define AS_INFO LS_INFO
#define AS_WARNING LS_WARNING
#define AS_ERROR LS_ERROR

#define AS_NONE LS_NONE
#define APP_LOG(x) RTC_LOG(x)
#endif // RTC_BASE_LOGGING_H_

#endif // DIRECT_EXPORT_H 

// Default jitter buffer cap for cetacall (low-latency mode): one 80 ms
// packet of target plus NetEq's 20 ms window before it accelerates.
inline constexpr int kCetaCallJitterMaxMs = 80;

// Command line options
struct Options {
    std::string mode{}; // default to empty, set in parseOptions
    bool encryption = true;
    bool whisper = true;
    bool llama = true;
    bool video = false;
    bool help = false;
    bool bonjour = false;
    std::string help_string{};
    std::string config_path{}; // Path to JSON config file
    std::string whisper_model{};
    std::string llama_model{};
    std::string llava_mmproj{};
    std::string webrtc_cert_path{};
    std::string webrtc_key_path{};
    std::string webrtc_speech_initial_playout_wav{};
    std::string llama_llava_yuv{};
    int llama_llava_yuv_width = 300;
    int llama_llava_yuv_height = 300;
    std::string address{};
    std::string turns{};
    std::string vpn{};
    std::string camera{};
    std::string talking_face{}; // Path to avatar image for animated face
    std::string bonjour_name{};
    std::string user_name{}; // Name of this user (for registration)
    std::string target_name{}; // Name of user to call (for caller mode)
    std::string room_name{}; // Room name to join
    std::string language{}; // Language to use for speech
    std::vector<std::string> whispers{}; // Whispers to use for speech
    int whisper_threads = 0; // 0 = auto (hardware_concurrency)
    int llama_threads = 0;   // 0 = auto (hardware_concurrency)
    int tts_threads = 0;     // 0 = auto (hardware_concurrency)
    bool websocket_signaling = true;  // expose raw WebSocket signaling endpoint
    int websocket_port = 3457;        // raw WebSocket signaling port
    int call_setup_timeout_ms = 45000;  // INVITE -> media connected
    int media_grace_ms = 10000;         // tolerated PeerConnection "disconnected"
    int hangup_ack_timeout_ms = 2000;   // BYE -> 200 OK before force-close
    std::string tts_voice{};            // default cloned voice (Pocket TTS clip name)
    // Public signaling. Hostnames only; port and path come from the URL.
    std::string signal_url{};           // wss://host:443/demo/ws
    std::string token_file{};           // bearer token file; never logged
    std::string token_env{"DIRECT_SIGNAL_TOKEN"};
    bool token_in_query = false;        // default: Authorization header only
    std::string turns_file{};           // JSON TURN account; credentials stay in the file
    std::string ca_file{};              // PEM bundle for TLS verification
    std::vector<std::string> stun_urls; // stun:host:port, hostnames only
    std::string video_codec{};          // empty = H.264 then VP8/VP9; "h264" forces H.264
    std::string video_source{};         // pattern, camera, or screen
    int video_width = 0;
    int video_height = 0;
    int video_fps = 0;                  // 1..60, 30 if video is on and unset
    int stats_interval_sec = 1;
    std::string stats_jsonl{};          // raw GetStats JSONL (default <record_dir>/webrtc_stats.jsonl)
    int call_duration_sec = 0;
    std::string audio{};                // "dummy" forces the fake audio device
    // These fields are the iOS direct.framework API the RobotPhone app sets.
    std::string audio_codec{};          // empty = built-in default; opus; cetacall
    int opus_bitrate_bps = 0;           // 0 = Opus default; else maxaveragebitrate
    int opus_ptime_ms = 20;             // 20, 40, or 60
    bool opus_dtx = false;
    std::string record_dir{};           // WAV + stats for a quality run
    std::string inject_wav{};           // replace the mic with this 16-bit PCM wav
    int voice_swap_udp = 0;             // >0: send decoded far-end PCM to 127.0.0.1:<port> (voice-swap sidecar)
    int voice_swap_return_udp = 0;      // >0: encode translated PCM from 127.0.0.1:<port> instead of the mic
    int voice_swap_mic_udp = 0;         // >0: send the processed mic (encoder input) to 127.0.0.1:<port>
    bool voice_swap_mute = true;        // with voice_swap_udp: play silence locally (the sidecar plays)
    // Voice swap choice. Caller: voice to ask the callee for, sent as a=x-cetacall-voice in the SDP offer
    // ("" or "me": attribute omitted). Callee: "" / "auto" follows the caller's offer (missing = no conversion);
    // "off" / "none" never converts; any other value converts every call to that voice, whatever the caller asked.
    std::string voice_swap{};
    // Callee: voices the sidecar has preloaded (comma list, e.g. "female,male"); advertised in the ANSWER SDP
    // and used to refuse requests for voices we don't have (fall back to no conversion).
    std::string voice_swap_voices{};
    // Caller test hook: timed mid-call switches "<sec>:<voice>,..." (each one is an SDP re-offer).
    std::string voice_swap_script{};
    std::string cetacall_model_dir{};
    std::string cetacall_manifest{};
    int cetacall_ctx = 0;                 // 0 = manifest default
    int cetacall_new = 0;                 // 0 = manifest default
    std::string cetacall_decode{"ane"};   // ane, cpu, all
    std::string cetacall_encoder{"auto"};  // auto (fp32 if built, else int8), int8, fp16, fp32
    std::string cetacall_encoder_compute{"cpu"};  // cpu (default), ane, all
    std::string cetacall_pack{"tight"};   // tight (17 bytes/frame, default) or u16 (28 bytes/frame)
    int cetacall_frames_per_packet = 1;   // 1-4 (80-320 ms per packet)
    bool cetacall_dtx = false;            // skip CetaCall packets during silence
    int srtp_tag32 = -1;                // AES_CM_128_HMAC_SHA1_32 (4-byte tag): -1 auto (on for cetacall), 0, 1
    int audio_rtcp_ms = -1;             // audio RTCP report interval: -1 auto (10000 cetacall, else 5000)
    int rtp_header_extensions = -1;     // -1 auto (off for cetacall), 0 off, 1 on (audio)
    // Receive jitter buffer (NetEq). jitter_max_ms caps the target delay and
    // the playout delay NetEq accelerates down to: -1 auto (80 ms for
    // cetacall, the low-latency mode; unlimited otherwise), 0 unlimited
    // (stock NetEq), else 20..1000 ms. Below the cap NetEq still adapts.
    int jitter_max_ms = -1;
    int jitter_fast_accelerate = -1;    // -1 auto (on when jitter_max_ms caps), 0, 1
    bool aec = true;                    // AEC3, NS, and AGC in the platform ADM
    // Quality ladder. Empty means a normal call. offline = codec only.
    // factory = AudioEncoder/AudioDecoder plus NetEq, no network.
    std::string quality{};
    int impair_loss_pct = 0;            // deterministic, packet_index % 100 < pct
    int impair_jitter_ms = 0;           // delay cycles 0, half, full
    std::string parse_error{};
    // Echo canceller when aec is on. "" = platform default: macOS uses the
    // Voice Processing I/O unit (Apple's canceller), iOS always uses VPIO.
    // "vpio" forces it, "aec3" = CoreAudio HAL + WebRTC software AEC3 (the
    // pre-fix macOS path).
    std::string aec_mode{};
    bool force_turn_relay = false;      // Debug/test: kRelay ICE transport policy
};

struct SignalEndpoint {
    bool ssl = true;
    std::string host;
    int port = 443;
    std::string path{"/"};
};

bool IsNumericHost(const std::string& host);
bool ParseSignalUrl(const std::string& url, SignalEndpoint& out, std::string& error);
bool IceUrlUsesHostname(const std::string& url, std::string& error);
std::string UrlEncode(const std::string& in);
// CetaBridge HELLO:<name>. Keeps 1-64 Unicode code points of Latin,
// Cyrillic, or Chinese letters, ASCII digits, and . @ _ -; drops everything
// else. Empty means send bare HELLO, never HELLO:. Keep in sync with the iOS
// and Android copies (LCSanitizeRoomNickname, RoomNickname.sanitize).
DIRECT_API std::string SanitizeRoomNickname(const std::string& raw);
// Reads --token-file or the env named by token_env. The returned secret must
// not be written to logs.
std::string LoadSignalToken(const Options& opts, std::string& error);
std::string AppendTokenQuery(std::string path, const std::string& token);

// Function to parse command line string to above options
DIRECT_API Options parseOptions(const char* argString);
Options parseOptions(const std::vector<std::string>& args);

bool DIRECT_API ParseIpAndPort(const std::string& ip_port, std::string& ip, int& port);

// Function to get command line options to a string, to print or speak
DIRECT_API std::string getUsage(const Options opts);

DIRECT_API void DirectSetLoggingLevel(LoggingSeverity level);

DIRECT_API webrtc::scoped_refptr<webrtc::RTCCertificate> DirectLoadCertificateFromEnv(Options opts);
DIRECT_API uint32_t DirectCreateRandomId();
DIRECT_API std::string DirectCreateRandomUuid();
DIRECT_API void DirectThreadSetName(webrtc::Thread* thread, const char* name);
DIRECT_API webrtc::IceCandidateInterface* DirectCreateIceCandidate(const char* sdp_mid,
    int sdp_mline_index,
    const char* sdp,
    webrtc::SdpParseError* error);
DIRECT_API std::unique_ptr<webrtc::SessionDescriptionInterface> DirectCreateSessionDescription(
    webrtc::SdpType type,
    const char* sdp,
    webrtc::SdpParseError* error_out);
