/*
 * CetaBridge WAN direct-call client (protocol v0.1).
 *
 * One persistent WebSocket to wss://<host>/direct. CetaBridge only relays
 * signaling; WebRTC media stays peer-to-peer. This class reuses DirectPeer's
 * existing CETACALL/Opus offer/answer and audio setup and replaces the TCP
 * signaling with REGISTER/LOOKUP/CALL/ACCEPT/REJECT/HANGUP plus JSON
 * OFFER/ANSWER/ICE frames.
 */
#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "direct.h"

class WebSocketClient;

class DIRECT_API DirectWanClient : public DirectPeer {
 public:
  explicit DirectWanClient(const Options& opts);
  ~DirectWanClient() override;

  /// Opens wss://host:port/path with Authorization: Bearer <token>.
  bool Connect(const std::string& host, int port, const std::string& path,
               const std::string& bearer_token);
  /// Sends REGISTER <nickname> <device_token>. The device token is never logged.
  bool Register(const std::string& nickname, const std::string& device_token);
  bool Lookup(const std::string& nickname);
  /// Global prefix search (CetaBridge SEARCH/RESULTS).
  bool Search(const std::string& prefix);
  /// Sends one chat frame (CAPS/IDENTITY/MSG/ACK/SYNC/PUSH) on the
  /// registered /direct socket. Chat replies arrive in on_chat_frame.
  bool SendChatFrame(const std::string& frame);
  bool Call(const std::string& nickname);
  bool Accept();
  bool Reject();
  bool Hangup();
  /// Re-opens the /direct WebSocket on the current network interface without
  /// tearing down an active PeerConnection or call_id, then re-registers.
  bool ReconnectSignaling();
  /// Triggers an ICE restart over /direct for the active call. If signaling is
  /// currently reconnecting, queues the ICE restart to fire upon REGISTER 200 OK.
  bool RestartIce();
  /// Installs this call's TURN account ("uri;user;pass;..." triples, as
  /// --turns or a --turns-file yields). Applied on the signaling thread
  /// before the next PeerConnection is created; a live PeerConnection gets it
  /// through SetConfiguration. UDP 3478, TCP 3478 and TLS 5349 transports are
  /// ensured for every TURN host. Never logs credentials. False if invalid.
  bool SetTurns(const std::string& turns);
  /// ICE restart that gathers relay candidates only, for when the direct
  /// path failed (no inbound audio). The next call is back to all candidates.
  bool RestartIceRelayOnly();
  /// ICE restart with all candidate types and the current (fresh) TURN list,
  /// for when no relay candidate was gathered so relay-only would gather
  /// nothing. Also used after a late TURN account arrives.
  bool RestartIceFresh();
  /// Closes the /direct socket and stops reconnecting. The object stays alive.
  void Disconnect() override;

  bool IsRegistered() const;
  bool IsCaller() const;
  std::string call_id() const;
  std::string peer_name() const;

  // Signaling callbacks. They run on the framework's network/signaling
  // thread; the app must hop to the main queue before touching UIKit.
  std::function<void()> on_registered;
  std::function<void(const std::string&)> on_online;
  std::function<void(const std::string&)> on_offline;
  std::function<void(const std::vector<std::string>&)> on_results;
  std::function<void(const std::string&)> on_chat_frame;
  std::function<void(const std::string& call_id, const std::string& callee)> on_ringing;
  std::function<void(const std::string& call_id, const std::string& caller)> on_incoming;
  std::function<void(const std::string& call_id, const std::string& callee)> on_accepted;
  std::function<void(const std::string& call_id)> on_rejected;
  std::function<void(const std::string& call_id)> on_remote_hangup;
  std::function<void(const std::string& call_id)> on_timeout;
  std::function<void()> on_replaced;
  std::function<void(const std::string&)> on_error;
  std::function<void(const std::string&)> on_closed;
  std::function<void()> on_media_connected;
  std::function<void(const std::string& call_id, bool remote)> on_call_ended;

  // DirectPeer overrides.
  bool SendMessage(const std::string& message) override;
  void OnConnectionChange(
      webrtc::PeerConnectionInterface::PeerConnectionState new_state) override;

 protected:
  void OnCallEnded(bool notified_remote) override;

 private:
  void OnWsMessage(const std::string& frame);
  void OnReconnected();
  void SendRegister();
  void StartCallerOffer();
  void HandleOfferSdp(const std::string& sdp);
  void HandleAnswerSdp(const std::string& sdp);
  void HandleIce(const std::string& candidate, int mline_index);
  void SendJson(const char* verb, const std::string& sdp);
  void SendIceJson(const std::string& candidate, int mline_index);
  void SendFrame(const std::string& frame);
  std::atomic<int> chat_outstanding_{0};
  std::atomic<bool> pending_ice_restart_{false};
  void ResetCall();
  void CloseSocket();

  std::shared_ptr<WebSocketClient> ws_;
  // The WebSocket read loop must not run on WebRTC's network thread: a
  // blocking SSL_read there starves ICE/TURN socket processing.
  std::unique_ptr<webrtc::Thread> ws_thread_;
  mutable std::mutex state_mu_;
  bool registered_ = false;
  bool caller_ = false;
  std::string host_;
  int port_ = 443;
  std::string path_;
  std::string bearer_token_;
  std::string nickname_;
  std::string device_token_;
  std::string call_id_;
  std::string peer_name_;
};
