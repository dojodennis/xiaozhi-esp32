#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "audio_service.h"
#include "device_state.h"
#include "device_state_machine.h"
#include "notify/notify_player.h"
#include "ota.h"
#include "protocol.h"
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
#include "provisions_lite_face.h"
#include "provisions_lite_jitter.h"
#include "provisions_offline_signal.h"
#include "provisions_timer_snapshot.h"
#include "provisions_tts_turn.h"
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
#include "provisions_service_review.h"
#include "provisions_timer_dial_link.h"
#include "provisions_timer_dismissal.h"
#include "provisions_timer_player.h"
#include "provisions_voice_recorder.h"
#endif

// Main event bits
#define MAIN_EVENT_SCHEDULE (1 << 0)
#define MAIN_EVENT_SEND_AUDIO (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED (1 << 2)
#define MAIN_EVENT_VAD_CHANGE (1 << 3)
#define MAIN_EVENT_ERROR (1 << 4)
#define MAIN_EVENT_ACTIVATION_DONE (1 << 5)
#define MAIN_EVENT_CLOCK_TICK (1 << 6)
#define MAIN_EVENT_NETWORK_CONNECTED (1 << 7)
#define MAIN_EVENT_NETWORK_DISCONNECTED (1 << 8)
#define MAIN_EVENT_TOGGLE_CHAT (1 << 9)
#define MAIN_EVENT_START_LISTENING (1 << 10)
#define MAIN_EVENT_STOP_LISTENING (1 << 11)
#define MAIN_EVENT_STATE_CHANGED (1 << 12)
#define MAIN_EVENT_PLAYBACK_DRAINED (1 << 13)
#define MAIN_EVENT_TIMER (1 << 14)
#define MAIN_EVENT_DICTATION_MODE (1 << 15)
#define MAIN_EVENT_DICTATION_CONTROL (1 << 16)
#define MAIN_EVENT_DICTATION_CAP (1 << 17)

enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // Delete copy constructor and assignment operator
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    /**
     * Initialize the application
     * This sets up display, audio, network callbacks, etc.
     * Network connection starts asynchronously.
     */
    void Initialize();

    /**
     * Run the main event loop
     * This function runs in the main task and never returns.
     * It handles all events including network, state changes, and user interactions.
     */
    void Run();

    DeviceState GetDeviceState() const { return state_machine_.GetState(); }
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }

    /**
     * Request state transition
     * Returns true if transition was successful
     */
    bool SetDeviceState(DeviceState state);

    /**
     * Schedule a callback to be executed in the main task
     */
    void Schedule(std::function<void()>&& callback);

    /**
     * Alert with status, message, emotion and optional sound
     */
    void Alert(const char* status, const char* message, const char* emotion = "",
               const std::string_view& sound = "");
    void DismissAlert();
    // Blue dismissal of the timer takeover: reports each due ring timer to the
    // gateway (timers_v1 only). Main task. No-op without local capture.
    void DismissDueTimers();
    // Blue ack while an automatic alarm-listen window is open: close it
    // instead of uploading kitchen noise as a talk turn.
    void AbortAlarmListening();
    // Physical Talk press-down (ESP_TIMER_TASK) for capture diagnostics only.
    void NoteTalkPressDown(int64_t now_us);

    void AbortSpeaking(AbortReason reason);

    /**
     * Toggle chat state (event-based, thread-safe)
     * Sends MAIN_EVENT_TOGGLE_CHAT to be handled in Run()
     */
    void ToggleChatState();

    /**
     * Start listening (event-based, thread-safe)
     * Sends MAIN_EVENT_START_LISTENING to be handled in Run()
     */
    void StartListening();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    void ToggleDictationScreen();
    void DictationButton();
    bool IsDictationScreen() const { return dictation_screen_.load(); }
    // Blue: open or return to the menu, or advance the highlighted item.
    // Yellow on a menu item confirms. Alarm silence still wins on blue.
    void HandleOrbitMenuBlue();
    bool ConfirmOrbitMenu();
    bool IsOrbitShoppingFace() const;
    bool IsOrbitNotesFace() const;
    bool IsOrbitStockFace() const;
    bool IsOrbitMenuFace() const;
    void ShowOrbitModeChoice(std::function<bool()> still_allowed = {});
    bool IsOrbitModeChoice() const;
    bool IsOrbitService() const { return orbit_service_mode_.load(); }
    void OrbitServiceTap();
    void OrbitServicePairing();
    void StopOrbitServiceCapture();
    void OrbitServiceFrame(const std::string& state, const std::string& detail = "");
    void OrbitServiceReviewFrame(const cJSON* root, const std::string& session);
    void OrbitServiceNavigate(bool forward, bool text_page = false);
    bool IsOrbitWifiSetup() const { return orbit_wifi_setup_.load(); }
    void StartOrbitWifiSetup(std::function<bool()> still_allowed);
    void CancelOrbitWifiSetup();
    // Finger swipe on the shopping face: down pages toward older items, up
    // toward newer. Snaps back to live on the newest page, a new add, or idle.
    void HandleShoppingSwipe(bool down);
    // Sideways thumb swipe cycles List, Timers, Notes and Stock in either
    // direction, using the same destinations as the menu.
    void HandleOrbitFaceSwipe(bool right);
#endif

    /**
     * Stop listening (event-based, thread-safe)
     * Sends MAIN_EVENT_STOP_LISTENING to be handled in Run()
     */
    void StopListening();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    void RetrySavedVoiceRecording();
#endif

    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    bool UpgradeFirmware(const std::string& url, const std::string& version = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    void PlaySound(const std::string_view& sound);
    AudioService& GetAudioService() { return audio_service_; }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    using ProvisionsTimerSnapshotCallback =
        std::function<void(const ProvisionsTimerSnapshot::Update&)>;
    void RegisterProvisionsTimerSnapshotCallback(ProvisionsTimerSnapshotCallback callback);
    bool HasProvisionsTimerSnapshotConsumer();
#endif

    /**
     * Reset protocol resources (thread-safe)
     * Can be called from any task to release resources allocated after network connected
     * This includes closing audio channel, resetting protocol and ota objects
     */
    void ResetProtocol();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::shared_ptr<Protocol> protocol_;
    std::shared_ptr<Protocol> GetProtocol() const { return std::atomic_load(&protocol_); }
    void SetProtocol(std::shared_ptr<Protocol> protocol) {
        auto previous = std::atomic_exchange(&protocol_, std::move(protocol));
        if (previous)
            previous->CloseAudioChannel();
    }
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    DeviceStateMachine state_machine_;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    std::string last_error_message_;
    AudioService audio_service_;
    NotifyPlayer notify_player_;
    uint32_t notification_playback_id_ = 0;
    std::unique_ptr<Ota> ota_;

    std::function<void(const std::string&)> mcp_broadcast_callback_;

    std::atomic<bool> has_server_time_{false};
    bool aborted_ = false;
    bool assets_version_checked_ = false;
    bool play_popup_on_listening_ =
        false;  // Flag to play popup sound after state changes to listening
    bool pending_listening_start_ =
        false;  // Waiting for playback to drain before starting listening (auto mode)
    std::atomic<bool> manual_listening_requested_{false};
    std::atomic<bool> network_connected_{false};
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    ProvisionsReplyTurn provisions_physical_press_;
    std::atomic<uint32_t> provisions_capture_press_{0};
    // Hands-free stop: while a timer rings, the ring opens its own short
    // listening window so a chef with full hands can say "stop". The capture is
    // command-only (see VoiceCaptureStart's alarm_stop flag) and is never
    // deferred: if it cannot go now, it is not worth sending later.
    // The press an alarm window opened. It stays set until the ring falls
    // silent, because the capture is uploaded after the window has closed.
    std::atomic<uint32_t> alarm_listen_press_{0};
    std::atomic<uint32_t> alarm_listen_open_press_{0};
    int64_t alarm_listen_close_us_ = 0;
    int64_t alarm_listen_next_us_ = 0;
    int alarm_listen_attempts_ = 0;
    bool alarm_listen_blocked_logged_ = false;
    // The motor stays quiet after a window closes until the stop is settled.
    bool provisions_timer_ringing_ = false;
    bool alarm_output_held_ = false;
    int64_t alarm_hold_since_us_ = 0;
    int64_t alarm_hold_until_us_ = 0;
    void ServiceAlarmListening(bool ringing, bool ready, int64_t now_us);
    bool ProvisionsReplyInterrupted() const {
        return !provisions_physical_press_.IsCurrent(provisions_capture_press_.load());
    }
    std::atomic<bool> provisions_response_pending_{false};
    std::atomic<int64_t> provisions_tts_deadline_us_{0};
    ProvisionsTtsTurn provisions_tts_turn_;
    ProvisionsTimerSnapshot::Gate provisions_timer_snapshot_gate_;
    std::mutex provisions_timer_snapshot_callback_mutex_;
    ProvisionsTimerSnapshotCallback provisions_timer_snapshot_callback_;
    int provisions_heartbeat_ticks_ = 0;
    int provisions_response_ticks_ = 0;
    int provisions_reconnect_wait_ticks_ = 0;
    int provisions_reconnect_attempts_ = 0;
    int provisions_gateway_rejections_ = 0;
    provisions::OfflineSignal provisions_offline_signal_;
    // Orbit Lite (thin gateway, provisions.mode == "lite" in the server hello):
    // jitter-buffered playback fed from the socket task and pumped by a
    // periodic timer, plus the face messages that override the idle status.
    // See docs/orbit-lite-mode.md.
    using LitePlaybackBuffer = provisions::lite::JitterBuffer<std::unique_ptr<AudioStreamPacket>>;
    LitePlaybackBuffer lite_playback_;
    LitePlaybackBuffer::Sink lite_playback_sink_;
    esp_timer_handle_t lite_pump_timer_ = nullptr;
    std::atomic<bool> lite_pump_running_{false};
    std::atomic<const char*> lite_idle_status_{nullptr};
    bool IsLiteMode() const {
        const auto protocol = GetProtocol();
        return protocol && protocol->IsLiteMode();
    }
    bool PushLitePlayback(std::unique_ptr<AudioStreamPacket>& packet);
    void PumpLitePlayback();
    void StartLitePump();
    void StopLitePump();
    void ResetLitePlayback();
    void FinishLiteTurn();
    void HandleLiteGatewayFrame(const cJSON* root, const char* type);
    void RenderLiteFace(provisions::lite::Face face, const std::string& text);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    // Orbit Lite sends no capture_receipt: mark the exact uploaded capture
    // "uploaded, awaiting server receipt". The journal slot is kept.
    void MarkLiteUploaded(const std::shared_ptr<const provisions::VoiceReplay>& replay);
#endif
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    provisions::timers::NvsStore timer_store_;
    provisions::timers::Player timer_player_{timer_store_};
    provisions::timers::DialLink timer_dial_link_;  // Main task only.
    provisions::timers::Dismissals timer_dismissals_;  // Acks arrive on the network task.
    void InitializeTimers();
    void ServiceTimers();
    void HandleTimerOutputEnded();
    std::mutex provisions_recording_control_mutex_;
    uint32_t provisions_recording_started_press_ = 0;  // Main-task owned.
    bool provisions_recording_was_dictation_ = false;
    std::shared_ptr<provisions::VoiceRecorder> provisions_recorder_;
    std::atomic<bool> provisions_recording_failed_{false};
    std::atomic<bool> provisions_recording_saving_{false};
    std::atomic<bool> provisions_recording_local_{false};
    std::atomic<bool> provisions_network_busy_{false};
    void HandleVoiceRecordingResult(provisions::VoiceRecorder::Result result, uint32_t press);
    void SendVoiceRecording(std::shared_ptr<const provisions::VoiceReplay> replay);
    void ReconnectVoiceGateway();
    bool BeginLocalRecordingOnMain();
    void EndLocalRecordingOnMain();
    std::atomic<bool> dictation_screen_{false};
    std::atomic<uint32_t> dictation_closed_press_{0};
    void FenceDictationThrough(uint32_t press) {
        uint32_t prior = dictation_closed_press_.load();
        while (prior < press && !dictation_closed_press_.compare_exchange_weak(prior, press)) {
        }
    }
    uint32_t dictation_authorization_seen_ = 0;
    provisions::VoiceId dictation_assignment_proof_{};
    bool dictation_has_assignment_proof_ = false;
    std::string dictation_sent_control_;
    int64_t dictation_last_send_us_ = 0;
    int64_t dictation_next_receipt_us_ = 0;
    std::string dictation_heard_;
    std::string dictation_heard_incoming_;
    bool dictation_heard_ok_ = true;
    bool dictation_heard_incoming_ok_ = true;
    bool dictation_review_pending_ = false;
    int64_t dictation_review_since_us_ = 0;
    int64_t dictation_heard_at_us_ = 0;
    std::atomic<bool> dictation_readback_{false};
    bool dictation_heard_voice_done_ = false;
    void CloseDictationInputOnMain();
    void HandleDictationControlOnMain();
    void ServiceDictation();
    void TickOrbitService();
    bool CanSelectOrbitMode();
    void SelectOrbitService();
    void PaintOrbitService();
    std::atomic<bool> orbit_service_mode_{false};
    std::atomic<bool> orbit_service_recording_{false};
    bool orbit_service_ready_ = false;
    bool orbit_service_connected_once_ = false;
    int64_t orbit_service_connect_started_us_ = -1;
    bool orbit_service_recovery_ = false;
    std::string orbit_service_table_;
    std::string orbit_service_code_;
    std::string orbit_service_status_ = "Connect to approve Service";
    provisions::service::Review orbit_service_review_;
    provisions::VoiceId orbit_service_review_dismissed_{};
    uint32_t orbit_service_text_page_ = 0;
    uint32_t orbit_service_target_page_ = 0;
    int64_t orbit_service_review_send_us_ = 0;
    int64_t orbit_service_review_received_us_ = 0;
    bool orbit_mode_switch_pending_ = false;
    std::string orbit_mode_switch_session_;
    enum class OrbitView : uint8_t { Home, Menu, Shopping, Notes, Stock, Service, ModeChoice };
    std::atomic<OrbitView> orbit_view_{OrbitView::Home};
    uint8_t orbit_menu_index_ = 0;
    bool orbit_mode_choice_service_ = false;
    std::atomic<bool> orbit_wifi_setup_{false};
    std::string shopping_list_face_;
    std::vector<std::string> shopping_list_items_;
    std::vector<std::string> notes_items_;
    void HandleOrbitMenuBlueOnMain();
    void ConfirmOrbitMenuOnMain();
    void LeaveDictationScreenOnMain();
    void OpenOrbitShoppingOnMain();
    void OpenOrbitTimersOnMain();
    void OpenOrbitNotesOnMain();
    void OpenOrbitStockOnMain();
    void RememberShoppingListFace(const std::string& text);
    void RememberShoppingListSpeech(const std::string& spoken);
    void RememberNotesFace(const std::string& text);
    void PaintOrbitView();
#endif
    int clock_ticks_ = 0;
    TaskHandle_t activation_task_handle_ = nullptr;

    // Event handlers
    void HandleStateChangedEvent();
    void HandleToggleChatEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void HandleNetworkConnectedEvent();
    void HandleNetworkDisconnectedEvent();
    void HandleActivationDoneEvent();
    void HandleWakeWordDetectedEvent();
    void ContinueOpenAudioChannel(ListeningMode mode);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    void HandleProvisionsGatewayMaintenance();
    // Edge notes for the OFFLINE cue: Offline buzzes once per transition,
    // Online re-arms it. Both are main-task only.
    void NoteProvisionsOffline();
    void NoteProvisionsOnline();
    void SetProvisionsResponsePending(bool pending);
    const char* GetProvisionsIdleStatus() const;
    void InvalidateProvisionsTtsTurn();
#endif
    void BeginWakeWordInvoke(const std::string& wake_word);
    void ContinueWakeWordInvoke(const std::string& wake_word);
    void StartListeningAudio();
    void ConfigureWakeWordForListening();
    void StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles);
    void StopNotification();
    void HandleNotificationFinished(uint32_t playback_id, bool success);

    // Activation task (runs in background)
    void ActivationTask();

    // Helper methods
    void CheckAssetsVersion();
    void CheckNewVersion();
    void InitializeProtocol();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
    ListeningMode GetDefaultListeningMode() const;

    // State change handler called by state machine
    void OnStateChanged(DeviceState old_state, DeviceState new_state);
};

class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() { vTaskPrioritySet(NULL, original_priority_); }

private:
    BaseType_t original_priority_;
};

#endif  // _APPLICATION_H_
