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

#ifndef WEBRTC_DIRECT_DIRECT_H_
#define WEBRTC_DIRECT_DIRECT_H_

// Apps can test for DirectPeer::SetLangRequest / RequestLang (room translation, protocol v0.1).
#define DIRECT_HAS_LANG_REQUEST 1

#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <utility>
#include <atomic>
#include <mutex>
#include <functional>
#include <chrono>

#include <absl/memory/memory.h>
#include <api/audio/builtin_audio_processing_builder.h>
#include <api/audio/create_audio_device_module.h>
#include <api/audio_codecs/builtin_audio_decoder_factory.h>
#include <api/audio_codecs/builtin_audio_encoder_factory.h>
#include <api/create_modular_peer_connection_factory.h>
#include <api/enable_media.h>
#include <api/environment/environment.h>
#include <api/environment/environment_factory.h>
#include <api/jsep.h>
#include <api/peer_connection_interface.h>
#include <api/rtc_error.h>
#include <api/rtp_receiver_interface.h>
#include <api/rtp_sender_interface.h>
#include <api/rtp_transceiver_interface.h>
#include <api/media_stream_interface.h>
#include <api/data_channel_interface.h>
#include <api/audio/audio_mixer.h>
#include <api/audio/audio_processing.h>
#include <api/scoped_refptr.h>
#include <api/sequence_checker.h>
#include <api/set_local_description_observer_interface.h>
#include <api/set_remote_description_observer_interface.h>
#include <api/task_queue/default_task_queue_factory.h>
#include <api/task_queue/task_queue_base.h>
#include <api/video/video_frame.h>            // Needed for ConsoleVideoRenderer
#include <api/video/video_sink_interface.h> // Needed for ConsoleVideoRenderer
#include <api/video_codecs/video_decoder_factory_template.h>
#include <api/video_codecs/video_decoder_factory_template_dav1d_adapter.h>
#include <api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h>
#include <api/video_codecs/video_decoder_factory_template_libvpx_vp9_adapter.h>
#include <api/video_codecs/video_decoder_factory_template_open_h264_adapter.h>
#include <api/video_codecs/video_encoder_factory_template.h>
#include <api/video_codecs/video_encoder_factory_template_libaom_av1_adapter.h>
#include <api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h>
#include <api/video_codecs/video_encoder_factory_template_libvpx_vp9_adapter.h>
#include <api/video_codecs/video_encoder_factory_template_open_h264_adapter.h>
#include <modules/audio_device/include/audio_device.h>
#include <modules/audio_device/audio_device_impl.h>
#include <p2p/base/basic_packet_socket_factory.h>
#include <p2p/base/port_allocator.h>
#include <p2p/client/basic_port_allocator.h>
#include <pc/session_description.h>
#include <pc/test/mock_peer_connection_observers.h>
#include <rtc_base/async_packet_socket.h>
#include <rtc_base/async_tcp_socket.h>
#include <rtc_base/checks.h>
#include <rtc_base/logging.h>
#include <rtc_base/net_helpers.h>
#include <rtc_base/network.h>
#include <rtc_base/physical_socket_server.h>
#include <rtc_base/ref_counted_object.h>
#include <rtc_base/rtc_certificate.h>
#include <rtc_base/socket.h>
#include <rtc_base/socket_address.h>
#include <rtc_base/ssl_adapter.h>
#include <rtc_base/ssl_certificate.h>
#include <rtc_base/ssl_identity.h>
#include <rtc_base/thread.h>
#include <rtc_base/virtual_socket_server.h>
#include <rtc_base/event.h>
#include <rtc_base/system/rtc_export.h>

#include <system_wrappers/include/clock.h>
#include "test/vcm_capturer.h"

#include "video.h"

#if defined(WEBRTC_SPEECH_DEVICES) 
#include <modules/third_party/whillats/src/whillats.h>
#endif

namespace webrtc {
namespace test {
class VcmCapturer;
} // namespace test
} // namespace webrtc

class CameraFrameSink; // forward declaration

// Include TargetConditionals for TARGET_OS_IOS or TARGET_OS_OSX macros
#if defined(__APPLE__)
    #include <TargetConditionals.h>

  // Inject Obj-C forward declarations only:
  #if TARGET_OS_IOS && defined(__OBJC__)
  #import "sdk/objc/base/RTCVideoCapturer.h"
  #import "sdk/objc/components/renderer/metal/RTCMTLVideoView.h"
  #import "sdk/objc/api/peerconnection/RTCVideoTrack.h"
  #endif

#endif

#include "option.h"

#define LLAMA_NOTIFICATION_ENABLED 1

#ifdef WEBRTC_SPEECH_DEVICES
#include "modules/audio_device/speech/speech_audio_device_factory.h"
#endif  // WEBRTC_SPEECH_DEVICES

#ifdef __cplusplus

class LambdaCreateSessionDescriptionObserver
    : public webrtc::CreateSessionDescriptionObserver {
 public:
  explicit LambdaCreateSessionDescriptionObserver(
      std::function<void(std::unique_ptr<webrtc::SessionDescriptionInterface>
                             desc)> on_success)
      : on_success_(on_success) {}
  void OnSuccess(webrtc::SessionDescriptionInterface* desc) override {
    // Takes ownership of answer, according to CreateSessionDescriptionObserver
    // convention.
    on_success_(absl::WrapUnique(desc));
  }
  void OnFailure(webrtc::RTCError error) override {
  }

 private:
  std::function<void(std::unique_ptr<webrtc::SessionDescriptionInterface> desc)>
      on_success_;
};

class LambdaSetLocalDescriptionObserver
    : public webrtc::SetLocalDescriptionObserverInterface {
 public:
  explicit LambdaSetLocalDescriptionObserver(
      std::function<void(webrtc::RTCError)> on_complete)
      : on_complete_(on_complete) {}
  void OnSetLocalDescriptionComplete(webrtc::RTCError error) override {
    on_complete_(error);
  }

 private:
  std::function<void(webrtc::RTCError)> on_complete_;
};

class LambdaSetRemoteDescriptionObserver
    : public webrtc::SetRemoteDescriptionObserverInterface {
 public:
  explicit LambdaSetRemoteDescriptionObserver(
      std::function<void(webrtc::RTCError)> on_complete)
      : on_complete_(on_complete) {}
  void OnSetRemoteDescriptionComplete(webrtc::RTCError error) override {
    on_complete_(error);
  }

 private:
  std::function<void(webrtc::RTCError)> on_complete_;
};

class DIRECT_API DirectApplication : public webrtc::PeerConnectionObserver {
 public:
  DirectApplication(Options opts);
  ~DirectApplication() override;

  // Initialize threads and basic WebRTC infrastructure
  virtual bool Initialize();
  virtual bool CreatePeerConnection();

  // Common message handling
  virtual void HandleMessage(webrtc::AsyncPacketSocket* socket,
                             const std::string& message,
                             const webrtc::SocketAddress& remote_addr);

  virtual bool SendMessage(const std::string& message);

  // Utility: check whether a peer connection is currently not closed.
  // This can be used by callbacks (e.g. the Llama notification callback) to
  // avoid attempting to send when the peer has already disconnected.
  bool IsConnected() const { return peer_connection_ &&
    peer_connection_->peer_connection_state() !=
         webrtc::PeerConnectionInterface::PeerConnectionState::kClosed; }

  virtual void OnClose(webrtc::AsyncPacketSocket* socket) {}

  // Run the application event loop
  void Run();
  void RunOnBackgroundThread();

  // Signal to quit the application. Safe to call from any thread; the actual
  // teardown happens in Cleanup() on the owning thread.
  virtual void SignalQuit() {
    should_quit_ = true;
    quit_event_.Set();
  }

  // Disconnect active connections without destroying core resources
  virtual void Disconnect();

  static void DIRECT_API rtcInitialize();
  static void DIRECT_API rtcCleanup();

  webrtc::Socket* WrapSocket(int s);
  webrtc::Socket* CreateSocket(int family, int type);

  webrtc::PhysicalSocketServer *pss() { return pss_.get(); }
  webrtc::BasicNetworkManager *network_manager() { return network_manager_; }

  // Allow host to inject a custom video source before starting
  virtual bool SetVideoSource(webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> video_source);

  // Allow host to inject a custom video sink before starting
  virtual bool SetVideoSink(std::unique_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> video_sink);

  // Add video track if source is available
  void AddVideoTrackIfSourceAvailable();
  void EnsureVideoSendActive();
  // H.264 first (or forced), resolution and frame rate on the video sender.
  void ConfigureOutgoingVideo();
  // Opus (optional bitrate) or CetaCall, when the caller asked for one.
  void ConfigureOutgoingAudio();

#if defined(WEBRTC_IOS) && defined(__OBJC__)
  // Getter methods for video tracks (iOS only)
  RTC_OBJC_TYPE(RTCVideoTrack)* GetLocalVideoTrack();
  RTC_OBJC_TYPE(RTCVideoTrack)* GetRemoteVideoTrack();
#endif

  std::string remote_agent() { return remote_agent_; }
  // Caller side voice negotiation (CetaCall app polls these), from the callee's ANSWER SDP: the voices it has
  // (comma list incl. "me"; "" = older callee / no sidecar) and the one it confirmed ("" before any answer, "me").
  // voice_info_gen() bumps on every change.
  // Out of line so apps never depend on the member layout.
  std::string remote_voices() const;
  std::string remote_active_voice() const;
  int voice_info_gen() const;

  // Local preference that we will announce in INIT. Default "audio".
  void setInitAgent(const std::string& agent) { local_agent_ = agent; }
  void useTextOnlyAgent() { local_agent_ = "text-only"; }
  std::string init_agent() const { return local_agent_; }

 protected:
  Options opts_;  // Store command line options
  bool is_caller() const { return opts_.mode == "caller"; }
  // Fills config.servers from opts_ (STUN always, TURN with UDP/TCP/TLS
  // transports) and logs the server counts (no credentials). Signaling thread.
  bool FillIceServers(webrtc::PeerConnectionInterface::RTCConfiguration& config);

  // Virtual method for derived classes to implement specific shutdown logic
  virtual void ShutdownInternal() {}

  // Backs network_thread_; must outlive it.
  std::unique_ptr<webrtc::PhysicalSocketServer> pss_ =
      std::make_unique<webrtc::PhysicalSocketServer>();
  // Owned by the current PeerConnectionFactory (handed over through
  // PeerConnectionFactoryDependencies::network_manager).
  webrtc::BasicNetworkManager *network_manager_ = nullptr;

  // Thread getters for derived classes. WebRTC M156 runs worker duties on the
  // network thread, so worker_thread() aliases it.
  webrtc::Thread* signaling_thread() { return signaling_thread_.get(); }
  webrtc::Thread* worker_thread() { return network_thread_.get(); }
  webrtc::Thread* network_thread() { return network_thread_.get(); }
  webrtc::Thread* main_thread() { return main_thread_.get(); }
  bool IsOwnedThread(webrtc::Thread* t) const {
    return t && (t == main_thread_.get() || t == signaling_thread_.get() ||
                 t == network_thread_.get());
  }

  // Runs `fn` on `thread`, inline if already there. Never use this to call
  // into the signaling thread from the network thread (WebRTC forbids it).
  template <typename F>
  void RunOn(webrtc::Thread* thread, F&& fn) {
    if (!thread || thread->IsCurrent()) {
      fn();
    } else {
      thread->BlockingCall(std::forward<F>(fn));
    }
  }

  std::optional<webrtc::Environment> env_;
  webrtc::scoped_refptr<webrtc::AudioDeviceModule> audio_device_module_;
  webrtc::scoped_refptr<webrtc::PeerConnectionInterface> peer_connection_;
  webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface>
      peer_connection_factory_;
  std::unique_ptr<webrtc::BasicPacketSocketFactory> socket_factory_;

  webrtc::scoped_refptr<webrtc::RTCCertificate> certificate_;  // Store certificate
  std::unique_ptr<webrtc::SSLCertificateStats> certificate_stats_;
  webrtc::SSLCertificateStats* certificate_stats() const {
    return certificate_stats_.get();
  }
  webrtc::RTCCertificate* certificate() const { return certificate_.get(); }
  void UpdateCertificateStats() {
    if (certificate_) {
      certificate_stats_ = certificate_->GetSSLCertificate().GetStats();
    }
  }

  // Video track and sink
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> video_track_ = nullptr;
  webrtc::scoped_refptr<webrtc::VideoTrackInterface> remote_video_track_ = nullptr;
  // Video sink provided by host (e.g. Obj-C app)
  std::unique_ptr<webrtc::VideoSinkInterface<webrtc::VideoFrame>> video_sink_;
  webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> video_source_ = nullptr;
  
  std::vector<webrtc::scoped_refptr<webrtc::EchoVideoTrackSource>> echo_sources_ = {};

  // Capability hint received from peer via INIT JSON ("text-only", "audio", ...)
  mutable std::mutex voice_info_mu_;
  std::string remote_voices_;          // guarded by voice_info_mu_
  std::string remote_active_voice_;    // guarded by voice_info_mu_
  std::atomic<int> voice_info_gen_{0};
  std::string remote_agent_ = "audio"; // default behaviour: send pre-synthesised audio unless peer says otherwise
  std::string local_agent_ = "audio";  // what we announce in our INIT
  
  // Idempotent full teardown. Concrete classes call it first thing in their
  // destructor so that virtual hooks still reach their overrides.
  void Cleanup();
  // Destroys sockets owned by this object. Runs on the network thread before
  // the socket server goes away.
  virtual void ReleaseSockets() { tcp_socket_.reset(); }

  // Joins all owned threads. Must run on a thread we do not own.
  void StopThreads();
  // Closes the PeerConnection and drops the factory and ADM, keeping threads
  // and listening sockets for the next call. Not on the network thread.
  void ReleaseCallResources();

  // Message sequence tracking
  int ice_candidates_sent_ = 0;
  int ice_candidates_received_ = 0;
  int sdp_fragments_sent_ = 0;
  int sdp_fragments_received_ = 0;
  static constexpr int kMaxIceCandidates = 3;
  static constexpr int kMaxSdpFragments = 2;

  std::unique_ptr<webrtc::AsyncTCPSocket> tcp_socket_;

  std::atomic<bool> should_quit_{false};
  webrtc::Event quit_event_;
  // Ensures Cleanup() body runs only once even if called from multiple
  // threads (e.g. background thread and destructor).
  std::atomic<bool> cleaned_up_{false};

  static constexpr int kDebugNoEncryptionMode = true;

  // Implemented virtual methods from PeerConnectionObserver
  void OnAddTrack(
    webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver,
      const std::vector<webrtc::scoped_refptr<webrtc::MediaStreamInterface>>& streams) override;
  void OnRemoveTrack(
      webrtc::scoped_refptr<webrtc::RtpReceiverInterface> receiver) override;

  //Not yet implemented virtual methods from PeerConnectionObserver
  void OnSignalingChange(
      webrtc::PeerConnectionInterface::SignalingState new_state) override {}
  void OnDataChannel(
      webrtc::scoped_refptr<webrtc::DataChannelInterface> channel) override {}
  void OnRenegotiationNeeded() override {}
  void OnIceConnectionChange(
      webrtc::PeerConnectionInterface::IceConnectionState new_state) override {}
  void OnIceGatheringChange(
      webrtc::PeerConnectionInterface::IceGatheringState new_state) override {}
  void OnIceCandidate(const webrtc::IceCandidateInterface* candidate) override {}
  void OnIceConnectionReceivingChange(bool receiving) override {}

 private:
  std::unique_ptr<webrtc::Thread> main_thread_;

  // WebRTC threads
  std::unique_ptr<webrtc::Thread> signaling_thread_;
  std::unique_ptr<webrtc::Thread> network_thread_;

  // Ensure methods are called on correct thread
  webrtc::SequenceChecker sequence_checker_;

  // VPN addresses
  std::vector<std::string> vpns_;

  // Set video capturer from Objective-C
#if defined(WEBRTC_SPEECH_DEVICES) && defined(LLAMA_NOTIFICATION_ENABLED)
  static WhillatsLlama* llama_;
  WhillatsSetResponseCallback llamaCallback_;
#endif //WEBRTC_SPEECH_DEVICES && LLAMA_NOTIFICATION_ENABLED

#if defined(WEBRTC_IOS) && defined(__OBJC__)
 public:
  void SetVideoCapturer(RTC_OBJC_TYPE(RTCVideoCapturer)* capturer);
  void SetVideoRenderer(RTC_OBJC_TYPE(RTCMTLVideoView)* renderer);
#endif

};

class DirectCallStats;
class DirectVideoPump;

class DIRECT_API DirectPeer : public DirectApplication {
 public:
  // Voice swap (SDP only). Caller: the voice to ask the callee to hear us in ("me" = no conversion); before the
  // call it rides in the first offer, during a call it triggers a re-offer. Thread-safe.
  void RequestVoiceSwap(const std::string& voice);
  // Room translation (CetaBridge protocol v0.1). Caller: "<speak>;<hear>" (e.g. "es;en") sent as
  // a=x-cetacall-lang:<pt> in every offer, on the CETACALL payload type, else Opus's; "" omits it.
  // SetLangRequest only stores it for the next offer; RequestLang also re-offers on the same
  // PeerConnection mid-call (the voice-swap path), whether or not the far side listed voices.
  void SetLangRequest(const std::string& value);
  void RequestLang(const std::string& value);
  std::string lang_request() const;
  std::string voice_request() const;
  DirectPeer(Options opts);
  ~DirectPeer() override;

  void Start();

  void Mute() {
    if (audio_track_) {
      audio_track_->set_enabled(false);
    }
  }
  void Unmute() {
    if (audio_track_) {
      audio_track_->set_enabled(true);
    }
  }

  // Method for external logic to wait for the closed signal
  bool WaitUntilConnectionClosed(int give_up_after_ms);
  // Method to reset the event before a new connection attempt
  void ResetConnectionClosedEvent();
  
  // Override SignalQuit to also signal connection closed event
  void SignalQuit() override { 
    DirectApplication::SignalQuit(); 
    connection_closed_event_.Set(); // Force any waiting threads to wake up
  }

  // Single exit point for a call. Idempotent and callable from any thread:
  // only the first invocation per call does anything. With `notify_remote`
  // a BYE is sent before media is torn down.
  void EndCall(const char* reason, bool notify_remote);
  bool InCall() const { return in_call_.load(); }
  // Relay candidates gathered since the call began or the last ICE restart.
  int local_relay_candidates() const { return local_relay_candidates_.load(); }
  // Triggers an ICE restart offer (ice_restart = true) on the active PeerConnection
  // and keeps the call alive across a 15 s recovery grace window. Thread-safe.
  void RestartIce();

  void OnConnectionChange(
      webrtc::PeerConnectionInterface::PeerConnectionState new_state) override;

  // Override DirectApplication methods
  virtual void HandleMessage(webrtc::AsyncPacketSocket* socket,
                             const std::string& message,
                             const webrtc::SocketAddress& remote_addr) override;

  virtual bool SendMessage(const std::string& message) override;

  // PeerConnectionObserver implementation (inherited via DirectApplication)
  // Add overrides here if DirectApplication declares them virtual
  void OnIceCandidate(const webrtc::IceCandidateInterface* candidate) override;
  void OnSignalingChange(
      webrtc::PeerConnectionInterface::SignalingState new_state) override;
  void OnIceConnectionChange(webrtc::PeerConnectionInterface::IceConnectionState new_state) override;
  // Release-visible log of the selected pair (types, protocols, adapters; no addresses).
  void OnIceSelectedCandidatePairChanged(const webrtc::CandidatePairChangeEvent& event) override;

  // Event to signal complete connection closure
  webrtc::Event connection_closed_event_;

  // Pending address for deferred call initiation (used by caller to queue
  // a fallback public address while waiting for a potentially better LAN
  // address).
  std::string pending_ip_;
  int         pending_port_ = 0;

  // Called by DirectCallerClient / DirectCalleeClient after a completed call
  // to clear queued state so the next ADDRESS can trigger a fresh dial.
  // Derived classes may override to perform additional work (e.g. clear
  // their own busy flags) but should invoke the base implementation.
  virtual void ResetCallStartedFlag();

  // Helper that dials the specified IP/port using DirectCaller::Connect and
  // launches the background processing loop.  Safe to call multiple times;
  // failures are logged and reported via the boolean return value.
  bool initiateWebRTCCall(const std::string& ip, int port);

  std::vector<std::unique_ptr<webrtc::test::TestVideoCapturer>> &capturers() { return capturers_; }
  std::vector<std::unique_ptr<CameraFrameSink>>           &sinks() { return sinks_; }

 protected:
  void ApplyOfferedVoice(const std::string& offer_sdp);   // callee: pick the voice from an offer
  void NoteAnswerVoices(const std::string& answer_sdp);   // caller: remote voices + confirmed voice
  void SendVoiceReoffer();                                    // caller, signaling thread
  std::string lang_request_;                                  // guarded by voice_info_mu_; "" = no attribute
  std::string voice_request_;                                 // guarded by voice_info_mu_; "" = opts_.voice_swap
  bool voice_reoffer_pending_ = false;                        // signaling thread
  webrtc::scoped_refptr<LambdaCreateSessionDescriptionObserver> voice_offer_observer_;
  webrtc::scoped_refptr<LambdaSetLocalDescriptionObserver> voice_sld_observer_;
  // When large OFFER/ANSWER SDP blobs are sent over the raw TCP signalling
  // channel they may arrive split across multiple packets.  We buffer the
  // fragments here until a complete SDP is received and successfully parsed.
  std::string pending_remote_sdp_;

  // Override the virtual shutdown method from DirectApplication
  void ShutdownInternal() override;

  // Marks the start of a call and arms the setup timeout.
  void BeginCall();
  void MarkSessionStart();
  void EnsureLocalVideoSource();
  void StartCallStatsIfEnabled();
  std::chrono::steady_clock::time_point session_origin_{};
  std::unique_ptr<DirectCallStats> call_stats_;
  std::unique_ptr<DirectVideoPump> video_pump_;
  // Role-specific work after EndCall() has torn down media: close the
  // signaling socket and wake the outer control loop.
  virtual void OnCallEnded(bool notified_remote);

  // Bumped by BeginCall()/EndCall(); delayed tasks capture it and become
  // no-ops once the call they were armed for is gone.
  std::atomic<uint64_t> call_generation_{0};
  std::atomic<uint64_t> ice_restart_generation_{0};
  std::atomic<bool> in_call_{false};
  std::atomic<bool> media_connected_{false};
  std::atomic<bool> ice_restart_in_progress_{false};
  std::atomic<bool> auto_ice_restart_tried_{false};
  // Local candidates gathered for the current call / ICE generation (reset by
  // BeginCall and RestartIce). The app's no-audio watchdog only restarts
  // relay-only when a relay candidate actually exists.
  std::atomic<int> local_host_candidates_{0};
  std::atomic<int> local_srflx_candidates_{0};
  std::atomic<int> local_relay_candidates_{0};
  std::atomic<webrtc::PeerConnectionInterface::PeerConnectionState> pc_state_{
      webrtc::PeerConnectionInterface::PeerConnectionState::kNew};

  webrtc::PeerConnectionInterface* peer_connection() const {
    return peer_connection_.get();
  }

  // Session description methods
  void SetRemoteDescription(const std::string& sdp);
  void SetRemoteDescription(const std::string& sdp, webrtc::SdpType sdp_type);
  void AddIceCandidate(const std::string& candidate_sdp, int mline_index);

  // Drain any ICE candidates that were received before both local and remote
  // descriptions became available.
  void DrainPendingIceCandidates();
 
  webrtc::scoped_refptr<webrtc::AudioTrackInterface> audio_track_;

  // Own the lifetime of active camera capturers/sinks so no globals are needed.
  std::vector<std::unique_ptr<webrtc::test::TestVideoCapturer>> capturers_;
  std::vector<std::unique_ptr<CameraFrameSink>>           sinks_;

  // Grant helper access to protected members for camera resource storage
  friend webrtc::scoped_refptr<webrtc::VideoTrackSourceInterface> CreateCameraVideoSource(class DirectPeer*, const Options&);

  private:
  // ICE candidates that arrive before both local and remote descriptions are
  // set.  Each entry stores {mline_index, candidate_sdp}.
  std::vector<std::pair<int, std::string>> pending_ice_candidates_;

protected:
  // Observers are kept in members to extend their lifetime
  webrtc::scoped_refptr<LambdaCreateSessionDescriptionObserver> create_session_observer_;
  webrtc::scoped_refptr<LambdaSetLocalDescriptionObserver>      set_local_description_observer_;
  webrtc::scoped_refptr<LambdaSetRemoteDescriptionObserver>     set_remote_description_observer_;
};

class DIRECT_API DirectCallee : public DirectPeer {
 public:
  explicit DirectCallee(Options opts);
  virtual ~DirectCallee();

  bool StartListening();

 protected:
  // Signal handlers
  void OnNewConnection(webrtc::AsyncListenSocket* socket, webrtc::AsyncPacketSocket* new_socket);
  void OnMessage(webrtc::AsyncPacketSocket* socket,
                 const unsigned char* data,
                 size_t len,
                 const webrtc::SocketAddress& remote_addr);
  virtual void OnClose(webrtc::AsyncPacketSocket* socket) override;
  void OnCancel(webrtc::AsyncPacketSocket* socket);
  bool SendMessage(const std::string& message) override;

  // Override Peer callbacks to suppress teardown after graceful CANCEL
  void OnIceConnectionChange(
      webrtc::PeerConnectionInterface::IceConnectionState new_state) override;

  // Cleanly closes PeerConnection and defers heavy destruction to main thread.
  void ShutdownInternal() override;
  void OnCallEnded(bool notified_remote) override;
  void ReleaseSockets() override {
    tcp_socket_.reset();
    listen_socket_.reset();
  }

  // Callee does not initiate connection, overrides base class
  bool Connect() { return false; }

  // Removed – now defined in DirectPeer base
  // virtual void ResetCallStartedFlag() {}
  
  int local_port_;
  std::unique_ptr<webrtc::AsyncTcpListenSocket> listen_socket_;

};

class DIRECT_API DirectCaller : public DirectPeer {
 public:
  // NEW: Call state enumeration
  enum class State {
    Disconnected,
    Connecting,
    Connected,
    Failed
  };

  explicit DirectCaller(Options opts);
  ~DirectCaller() override;

  // Connect and send messages
  bool Connect();
  // Browser-style signaling over an already open WebSocket: HELLO, then INVITE.
  void BeginHandshake();
  void OnSignalingText(const std::string& message);

  bool Connect(const char* ip, int port);
#if defined(__APPLE__)
  #if TARGET_OS_IOS || TARGET_OS_OSX
    bool ConnectWithBonjourName(const char* bonjour_name);
  #endif // #if TARGET_OS_IOS || TARGET_OS_OSX
#endif

  virtual void Disconnect() override;

  // Override to reset caller-specific handshake state (hello counter etc.)
  void ResetCallStartedFlag() override;

  // Getter for current remote address
  webrtc::SocketAddress GetRemoteAddress() const { return remote_addr_; }

  // Set when the callee answers with a status such as 486 Busy Here.
  // The process should stop instead of dialing again.
  bool GiveUp() const { return give_up_; }

  // === State-change C callback API ===
  using StateChangeCB = void (*)(State new_state, void *ctx);
  void SetStateChangeCallback(StateChangeCB cb, void *ctx);

  // NEW: Get current state
  State GetState() const { return state_; }

 protected:
  // NEW: Update state
  void UpdateState(State new_state) {
    if (state_ == new_state) return;
    state_ = new_state;
    if (state_cb_) state_cb_(new_state, state_ctx_);
  }

 private:
  // Called when data is received on the socket
  void OnMessage(webrtc::AsyncPacketSocket* socket,
                 const unsigned char* data,
                 size_t len,
                 const webrtc::SocketAddress& remote_addr);

  // Called when connection is established
  void OnConnect(webrtc::AsyncPacketSocket* socket);
  void OnClose(webrtc::AsyncPacketSocket* socket) override;
  void OnCallEnded(bool notified_remote) override;
  // Closes the signaling socket and wakes WaitUntilConnectionClosed().
  // Network thread only.
  void FinishHangup();

  // Set while we wait for the callee to acknowledge our BYE/CANCEL.
  bool hanging_up_ = false;
  
  // Retry logic for HELLO handshake in case the very first packet is lost
  void SendHelloWithRetry();        // Sends HELLO and schedules retries
  void SendInvite();

  // Callee rejected the invite (busy, or another status). Do not redial.
  bool give_up_ = false;

  // Tracks whether WELCOME has been received so we can stop retrying
  bool welcome_received_ = false;
  // Current number of HELLO attempts performed for the active connection
  int hello_attempts_ = 0;

  // NEW: State tracking
  State state_ = State::Disconnected;
  std::function<void(State)> on_state_change_;

  static constexpr int kMaxHelloAttempts = 5;   // Give up after 5 attempts

  webrtc::SocketAddress remote_addr_;

  // std::unique_ptr<webrtc::AsyncTCPSocket> tcp_socket_;
  std::chrono::steady_clock::time_point last_disconnect_time_;

  // callback storage
  StateChangeCB state_cb_ = nullptr;
  void        * state_ctx_ = nullptr;
};

#endif  // __cplusplus
#endif  // WEBRTC_DIRECT_DIRECT_H_
