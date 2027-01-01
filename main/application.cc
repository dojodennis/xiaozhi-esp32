#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
#include <esp_random.h>
#include "provisions_endpoint_policy.h"
#include "provisions_reconnect_policy.h"
#include "provisions_tts_text.h"
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
#include <sys/time.h>
#include "provisions_voice_feedback.h"
#include "provisions_voice_wire.h"
#endif

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_system.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <new>
#include <string_view>

#define TAG "Application"

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
namespace {
constexpr int kProvisionsHeartbeatIntervalSeconds = 15;
constexpr int kProvisionsResponseTimeoutSeconds = 30;
constexpr int64_t kProvisionsTtsTimeoutUs = 35LL * 1000 * 1000;
constexpr int kProvisionsMaximumReconnectAttempts = 5;
// Orbit Lite reply watchdog: seconds from the upload's `listen stop` with no
// tts/face frame before the turn is given up with the failed face. The lite
// gateway keeps no receipts, so nothing is lost by giving up early.
constexpr int kProvisionsLiteReplyTimeoutSeconds = 12;
// Orbit Lite playback pump period: serves the 400 ms start delay and refills
// the decode queue (20 frames) faster than it drains (one 60 ms frame each).
constexpr uint64_t kProvisionsLitePumpPeriodUs = 100 * 1000;
// One short buzz when the gateway is lost; long enough to feel through a
// jacket, short enough never to be mistaken for a timer alarm.
constexpr uint32_t kProvisionsOfflineBuzzMs = 120;

bool HasExactKeys(const cJSON* object, std::initializer_list<std::string_view> expected_keys) {
    if (!cJSON_IsObject(object) ||
        cJSON_GetArraySize(object) != static_cast<int>(expected_keys.size())) {
        return false;
    }
    for (auto expected : expected_keys) {
        bool found = false;
        cJSON* item = nullptr;
        cJSON_ArrayForEach (item, object) {
            if (item->string != nullptr && expected == item->string) {
                if (found) {
                    return false;
                }
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

bool IsApprovedTextUpTo(const char* text, size_t limit) {
    if (text == nullptr) {
        return false;
    }
    const size_t length = std::strlen(text);
    if (length == 0 || length > limit) {
        return false;
    }
    return std::all_of(text, text + length, [](unsigned char character) {
        return character >= 0x20 && character <= 0x7e;
    });
}

bool IsApprovedShortText(const char* text) { return IsApprovedTextUpTo(text, 48); }

// Terminal face text: a shopping batch or read lists up to 24 '|'-separated
// lines, so the face may run to 500 printable characters.
bool IsApprovedFaceText(const char* text) { return IsApprovedTextUpTo(text, 500); }

bool IsApprovedReceiptText(std::string_view text) {
    return text == "Found" || text == "No match" || text == "Draft only" || text == "Cancelled" ||
           text == "Check app" || text == "Delivered" || text == "On the way" ||
           text == "Recorded" || text == "Choose one" || text == "Need unit" ||
           text == "Ready to add" || text == "Added" || text == "Undone" || text == "Not changed";
}

}  // namespace
#endif

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    lite_playback_sink_ = [this](std::unique_ptr<AudioStreamPacket>& packet) {
        return PushLitePlayback(packet);
    };
    esp_timer_create_args_t lite_pump_args = {
        .callback = [](void* arg) { static_cast<Application*>(arg)->PumpLitePlayback(); },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "lite_pump",
        .skip_unhandled_events = true};
    esp_timer_create(&lite_pump_args, &lite_pump_timer_);
#endif
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (lite_pump_timer_ != nullptr) {
        esp_timer_stop(lite_pump_timer_);
        esp_timer_delete(lite_pump_timer_);
    }
#endif
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    orbit_service_mode_.store(Settings("provisions", false).GetInt("dojo_service", 0) == 1);
    if (IsOrbitService()) {
        orbit_view_.store(OrbitView::Service);
        dictation_screen_.store(true);
    }
#endif
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    InitializeTimers();
#endif
    audio_service_.Start();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    auto recorder = std::make_shared<provisions::VoiceRecorder>();
    if (recorder->Start(
            [this](provisions::VoiceRecorder::Result result, uint32_t press) {
                Schedule([this, result, press]() { HandleVoiceRecordingResult(result, press); });
            },
            [this](std::shared_ptr<const provisions::VoiceReplay> replay) {
                Schedule([this, replay = std::move(replay)]() { SendVoiceRecording(replay); });
            })) {
        std::atomic_store(&provisions_recorder_, recorder);
    } else {
        provisions_recording_failed_.store(true);
    }
#endif

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_error = [this](uint32_t playback_id) {
    // This player owns its mutex. Invalidate the exact failed notification
    // before publishing a drain event; an empty queue is not successful audio.
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        timer_player_.OnError(playback_id);
#endif
        notify_player_.OnPlaybackError(playback_id);
        Schedule([this]() {
            if (!manual_listening_requested_.load())
                Board::GetInstance().GetDisplay()->SetChatMessage("system", "Audio couldn't play.");
        });
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        timer_player_.OnProgress(playback_id, media_position_ms);
#endif
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    callbacks.on_recording_audio = [this](uint32_t press, const int16_t* pcm, size_t frames,
                                          size_t channels) {
        auto recorder = std::atomic_load(&provisions_recorder_);
        if (recorder && !recorder->Append(press, pcm, frames, channels))
            recorder->Fail(press);
        if (recorder && recorder->DictationCapped(press)) {
            audio_service_.ReleaseLocalRecordingFence(press);
            FenceDictationThrough(press);
            xEventGroupSetBits(event_group_, MAIN_EVENT_DICTATION_CAP);
        }
    };
    callbacks.on_recording_error = [this](uint32_t press) {
        if (auto recorder = std::atomic_load(&provisions_recorder_))
            recorder->Fail(press);
    };
    callbacks.on_recording_ready = [this](uint32_t press) {
        // Re-read current press readiness on the main task. A delayed readiness
        // callback cannot label a released or superseding press as listening.
        Schedule([this, press]() {
            if (GetDeviceState() == kDeviceStateListening && manual_listening_requested_.load() &&
                provisions_physical_press_.id() == press &&
                audio_service_.IsLocalRecordingReady(press))
                Board::GetInstance().GetDisplay()->SetStatus(Lang::Strings::LISTENING);
        });
    };
#endif
    audio_service_.SetCallbacks(callbacks);

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
#if !CONFIG_PROVISIONS_GATEWAY_REQUIRED
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
#endif

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                network_connected_.store(false);
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                network_connected_.store(true);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                display->SetStatus("Connecting");
#else
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
#endif
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                network_connected_.store(false);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_TIMER |
        MAIN_EVENT_DICTATION_MODE | MAIN_EVENT_DICTATION_CONTROL | MAIN_EVENT_DICTATION_CAP;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            SetProvisionsResponsePending(false);
            if (provisions_reconnect_wait_ticks_ == 0) {
                provisions_reconnect_wait_ticks_ = 1;
            }
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            if (!manual_listening_requested_.load()) {
#endif
                if (GetDeviceState() == kDeviceStateNotifying) {
                    StopNotification();
                }
                SetDeviceState(kDeviceStateIdle);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                Alert("Unavailable", last_error_message_.c_str(), "cancel",
                      Lang::Sounds::OGG_EXCLAMATION);
#else
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            }
#endif
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            // Orbit Lite: the decode queue ran dry. After `tts stop` that ends
            // the turn; mid-stream it is an underrun and the jitter buffer
            // waits for two frames before feeding again.
            if (IsLiteMode() && GetDeviceState() == kDeviceStateSpeaking &&
                audio_service_.IsPlaybackIdle()) {
                if (lite_playback_.OnSinkDrained()) {
                    FinishLiteTurn();
                } else {
                    PumpLitePlayback();
                }
            }
#endif
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (bits &
            (MAIN_EVENT_DICTATION_MODE | MAIN_EVENT_DICTATION_CONTROL | MAIN_EVENT_DICTATION_CAP)) {
            CloseDictationInputOnMain();
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        }
        if (bits & MAIN_EVENT_DICTATION_CONTROL)
            HandleDictationControlOnMain();
#endif
        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (true) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                if (!manual_listening_requested_.load(std::memory_order_acquire)) {
                    audio_service_.CloseVoiceUploadGate();
                    break;
                }
#endif
                auto packet = audio_service_.PopPacketFromSendQueue();
                if (!packet) {
                    break;
                }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                if (!manual_listening_requested_.load(std::memory_order_acquire)) {
                    audio_service_.CloseVoiceUploadGate();
                    break;
                }
                bool send_succeeded = false;
                const bool send_authorized = audio_service_.WithVoiceUploadLease(*packet, [&]() {
                    if (manual_listening_requested_.load(std::memory_order_acquire) &&
                        GetProtocol()) {
                        send_succeeded = GetProtocol()->SendAudio(std::move(packet));
                    }
                });
                if (!send_authorized) {
                    break;
                }
                if (!send_succeeded) {
#else
                if (GetProtocol() && !GetProtocol()->SendAudio(std::move(packet))) {
#endif
                    // Drop the remaining packets. Leaving them in the queue would
                    // stall the Opus codec task (it waits for queue space), which in
                    // turn deadlocks the whole audio input pipeline, as no new
                    // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        // Also reconcile coalesced Talk edges: the atomic press ID changes even
        // when down/up both arrive before the main task handles their events.
        ServiceTimers();
        ServiceDictation();
        TickOrbitService();
#endif
        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            HandleProvisionsGatewayMaintenance();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            if (GetDeviceState() == kDeviceStateIdle && !dictation_screen_.load() &&
                orbit_view_.load() == OrbitView::Home && !ProvisionsTimerFaceShowing())
                display->SetStatus(GetProvisionsIdleStatus());
#endif
#endif

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    network_connected_.store(true);
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        || (!GetProtocol() && activation_task_handle_ == nullptr)
#endif
    ) {
        // Offline capture can make the device idle before its first connection.
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (!manual_listening_requested_.load())
#endif
            SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (state == kDeviceStateIdle && GetProtocol()) {
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 0;
    }
#endif

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    network_connected_.store(false);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    InvalidateProvisionsTtsTurn();
#endif
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    NoteProvisionsOffline();
    if (GetProtocol()) {
        SetProvisionsResponsePending(false);
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 1;
#else
    if (GetProtocol() && (state == kDeviceStateConnecting || state == kDeviceStateListening ||
                          state == kDeviceStateSpeaking)) {
#endif
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        GetProtocol()->CloseAudioChannel();
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (!manual_listening_requested_.load()) {
#endif
            if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
                state == kDeviceStateSpeaking) {
                SetDeviceState(kDeviceStateIdle);
            }
            Board::GetInstance().GetDisplay()->SetStatus(GetProvisionsIdleStatus());
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        }
#endif
#endif
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (!GetProtocol() || !GetProtocol()->IsAudioChannelOpened()) {
        ESP_LOGE(TAG, "Provisions gateway authentication is not ready");
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (manual_listening_requested_.load())
            return;
#endif
        Alert("Unavailable", "Gateway authentication failed", "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        return;
    }
#endif

    SystemInfo::PrintHeapStats();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (!manual_listening_requested_.load())
#endif
        SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    // Provisions firmware is healthy only after its gateway has authenticated this boot.
    ota_->MarkCurrentVersionValid();
    provisions_reconnect_attempts_ = 0;
    provisions_reconnect_wait_ticks_ = 0;
#endif

    auto display = Board::GetInstance().GetDisplay();
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (!manual_listening_requested_.load())
        display->SetStatus(GetProvisionsIdleStatus());
#else
    std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
    display->ShowNotification(message.c_str());
#endif
    display->SetChatMessage("system", "");

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    Schedule([this]() {
    // Do not put the boot cue into a locally held microphone recording.
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (manual_listening_requested_.load())
            return;
#endif
        audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
    });
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (!ota_->HasWebsocketConfig()) {
        ESP_LOGE(TAG, "Provisions bootstrap did not produce an approved gateway session");
        last_error_message_ = "Gateway bootstrap failed";
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
        if (ota_->IsCurrentVersionPendingVerification()) {
            ESP_LOGE(TAG, "Pending firmware did not pass bootstrap; rebooting for rollback");
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
        return;
    }
#endif

    // Initialize the protocol
    InitializeProtocol();

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (!GetProtocol() || !GetProtocol()->IsAudioChannelOpened()) {
        ESP_LOGE(TAG, "Provisions gateway authentication failed during activation");
        return;
    }
#endif

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    // Gate 1 ships fixed local assets and must not honor an old arbitrary download URL.
    Settings provisions_assets_settings("assets", true);
    provisions_assets_settings.EraseKey("download_url");
    Assets::GetInstance().Apply();
    return;
#endif

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    display->SetEmotion("robot_2");
}

void Application::CheckNewVersion() {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    const int MAX_RETRY = 3;
    int retry_delay = 1;  // Preview boot fails closed after two short waits.
#else
    const int MAX_RETRY = 10;
    int retry_delay = 10;  // Initial retry delay in seconds
#endif
    int retry_count = 0;

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        esp_err_t err = ota_->CheckVersion();
        if (err != ESP_OK) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char error_message[128];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "code=%d, url=%s", err,
                         ota_->GetCheckVersionUrl().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "code=%d", err);
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "code=%d", err);
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        retry_delay = 1;
#else
        retry_delay = 10;  // Reset retry delay
#endif

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
#if !CONFIG_PROVISIONS_GATEWAY_REQUIRED
        ota_->MarkCurrentVersionValid();
#endif
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (ota_->HasWebsocketConfig()) {
        SetProtocol(std::make_shared<WebsocketProtocol>());
    } else {
        ESP_LOGE(TAG, "Provisions bootstrap did not return the approved WebSocket");
        last_error_message_ = "Approved gateway configuration is unavailable";
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
        return;
    }
#else
    if (ota_->HasMqttConfig()) {
        SetProtocol(std::make_shared<MqttProtocol>());
    } else if (ota_->HasWebsocketConfig()) {
        SetProtocol(std::make_shared<WebsocketProtocol>());
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        SetProtocol(std::make_shared<MqttProtocol>());
    }
#endif

    const auto protocol = GetProtocol();
    const std::weak_ptr<Protocol> source = protocol;
    protocol->OnConnected([this, source]() {
        const auto protocol = source.lock();
        if (!protocol || GetProtocol() != protocol)
            return;
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        provisions_heartbeat_ticks_ = 0;
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 0;
#endif
        DismissAlert();
    });

    protocol->OnNetworkError([this, source](const std::string& message) {
        const auto protocol = source.lock();
        if (!protocol || GetProtocol() != protocol)
            return;
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        timer_player_.OnDisconnected();
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        protocol->InvalidateVoiceReply();
        InvalidateProvisionsTtsTurn();
        provisions_response_pending_.store(false);
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
#endif
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol->OnIncomingAudio([this, source](std::unique_ptr<AudioStreamPacket> packet) {
        const auto protocol = source.lock();
        if (!protocol || GetProtocol() != protocol)
            return;
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (packet->source_session_id != protocol->session_id())
            return;
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        if (protocol->IsLiteMode()) {
            // Orbit Lite: buffer, never drop for state. Frames racing ahead of
            // `tts start` wait in the jitter buffer until the speaking
            // transition enables it. Only a held Talk press (abort sent)
            // discards them.
            if (manual_listening_requested_.load(std::memory_order_acquire))
                return;
            const auto result = lite_playback_.Push(
                std::move(packet), static_cast<uint64_t>(esp_timer_get_time() / 1000),
                lite_playback_sink_);
            if (result.dropped != 0) {
                ESP_LOGW(TAG, "Orbit Lite jitter buffer full (%u frames); dropped the oldest",
                         static_cast<unsigned>(LitePlaybackBuffer::kCapacity));
            }
            return;
        }
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (timer_player_.OnAudio(packet->payload, packet->source_session_id))
            return;
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if ((IsOrbitShoppingFace() || IsOrbitNotesFace()) &&
            manual_listening_requested_.load(std::memory_order_acquire))
            return;
        if (!dictation_screen_.load() && !IsOrbitShoppingFace() && !IsOrbitNotesFace() &&
            (manual_listening_requested_.load(std::memory_order_acquire) ||
             ProvisionsReplyInterrupted() || !GetProtocol() ||
             !protocol->IsCurrentVoiceTurn(protocol->voice_turn_id()))) {
            return;
        }
#else
        if (manual_listening_requested_.load(std::memory_order_acquire) ||
            ProvisionsReplyInterrupted() || !GetProtocol() ||
            !protocol->IsCurrentVoiceTurn(protocol->voice_turn_id())) {
            return;
        }
#endif
#endif
        if (GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });

    protocol->OnAudioChannelOpened([this, source, codec, &board]() {
        const auto protocol = source.lock();
        if (!protocol || GetProtocol() != protocol)
            return;
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        protocol->InvalidateVoiceReply();
        InvalidateProvisionsTtsTurn();
        ResetLitePlayback();
        lite_idle_status_.store(nullptr);
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        provisions::VoiceContext context;
        if (static_cast<WebsocketProtocol*>(protocol.get())->GetCaptureContext(context)) {
            auto recorder = std::atomic_load(&provisions_recorder_);
            // Orbit Lite: a RAM-only capture tag for this socket. The stored
            // (NVS) context and every retained full-gateway recording stay as
            // they are, so they remain replayable when that gateway returns.
            const bool accepted = recorder && (protocol->IsLiteMode()
                                                   ? recorder->UseLiteContext(context)
                                                   : recorder->UpdateContext(context));
            if (!accepted) {
                protocol->CloseAudioChannel();
                return;
            }
        }
#endif
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol->OnAudioChannelClosed([this, source, &board]() {
        const auto protocol = source.lock();
        if (!protocol || GetProtocol() != protocol)
            return;
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        timer_player_.OnDisconnected();
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        protocol->InvalidateVoiceReply();
        InvalidateProvisionsTtsTurn();
#endif
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Schedule([this, source]() {
            if (source.lock() != GetProtocol())
                return;
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            NoteProvisionsOffline();
            ResetLitePlayback();
            lite_idle_status_.store(nullptr);
            SetProvisionsResponsePending(false);
            provisions_heartbeat_ticks_ = 0;
            if (provisions_reconnect_wait_ticks_ == 0) {
                provisions_reconnect_wait_ticks_ = 1;
            }
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            if (manual_listening_requested_.load())
                return;
#endif
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            display->SetStatus("Unavailable");
#endif
            SetDeviceState(kDeviceStateIdle);
        });
    });

    protocol->OnIncomingJson([this, source, display](const cJSON* root) {
        const auto protocol = source.lock();
        if (!protocol || GetProtocol() != protocol)
            return;
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (IsOrbitService() && strcmp(type->valuestring, "dojo_service") == 0) {
            auto* websocket = static_cast<WebsocketProtocol*>(protocol.get());
            if (websocket->ServiceReviewNegotiated())
                OrbitServiceReviewFrame(root, protocol->session_id());
            auto state = cJSON_GetObjectItemCaseSensitive(root, "state");
            auto session = cJSON_GetObjectItemCaseSensitive(root, "session_id");
            if (cJSON_IsString(state) && cJSON_IsString(session) &&
                protocol->session_id() == session->valuestring) {
                auto code = cJSON_GetObjectItemCaseSensitive(root, "code");
                auto recording = cJSON_GetObjectItemCaseSensitive(root, "recording_id");
                if (strcmp(state->valuestring, "discarded") == 0) {
                    if (cJSON_IsString(recording) &&
                        ProvisionsEndpointPolicy::IsCanonicalUuid(recording->valuestring))
                        OrbitServiceFrame("discarded", recording->valuestring);
                } else if (strcmp(state->valuestring, "pairing") != 0)
                    OrbitServiceFrame(state->valuestring);
                else if (cJSON_IsString(code) && strlen(code->valuestring) == 43 &&
                         strspn(
                             code->valuestring,
                             "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") ==
                             43)
                    OrbitServiceFrame("pairing", code->valuestring);
            }
            return;
        }
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        if (protocol->IsLiteMode()) {
            // Orbit Lite accepts bounded voice controls plus negotiated timer
            // snapshots/dismissal acknowledgements. Unknown types are ignored
            // and never close the channel.
            HandleLiteGatewayFrame(root, type->valuestring);
            return;
        }
        auto reject_gateway_frame = [this, source]() {
            if (source.lock() != GetProtocol())
                return;
            InvalidateProvisionsTtsTurn();
            Schedule([this, source]() {
                if (source.lock() != GetProtocol())
                    return;
                SetProvisionsResponsePending(false);
                if (GetProtocol()) {
                    GetProtocol()->CloseAudioChannel();
                }
                Alert("Unavailable", "Invalid gateway response", "cancel",
                      Lang::Sounds::OGG_EXCLAMATION);
            });
        };
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (strcmp(type->valuestring, "dictation") == 0) {
            auto* websocket = static_cast<WebsocketProtocol*>(protocol.get());
            provisions::dictation::Reply reply;
            auto recorder = std::atomic_load(&provisions_recorder_);
            if (!websocket->DictationNegotiated() ||
                !provisions::dictation::ParseReply(root, protocol->session_id(), reply) ||
                !recorder || !recorder->AcknowledgeDictation(reply))
                reject_gateway_frame();
            return;
        }
        const bool timer_frame = strcmp(type->valuestring, "timer") == 0;
        const bool timer_tts =
            strcmp(type->valuestring, "tts") == 0 &&
            (timer_player_.OwnsOutput() || cJSON_GetObjectItemCaseSensitive(root, "playback_id"));
        if (timer_frame) {
            // The gateway's answer to a physical dismissal. It never reaches the
            // alarm player; a well-formed ack for an old request is harmless.
            auto action = cJSON_GetObjectItemCaseSensitive(root, "action");
            if (cJSON_IsString(action) && strcmp(action->valuestring, "dismiss_ack") == 0) {
                auto* websocket = static_cast<WebsocketProtocol*>(protocol.get());
                if (!websocket->TimersNegotiated() ||
                    !timer_dismissals_.OnAck(root, protocol->session_id()))
                    reject_gateway_frame();
                else
                    xEventGroupSetBits(event_group_, MAIN_EVENT_TIMER);
                return;
            }
        }
        if (timer_frame || timer_tts) {
            auto* websocket = static_cast<WebsocketProtocol*>(protocol.get());
            if (!timer_player_.OnJson(root, protocol->session_id(), websocket->TimersNegotiated(),
                                      provisions_physical_press_.id())) {
                timer_player_.OnDisconnected();
                reject_gateway_frame();
            }
            return;
        }
        // Capture receipts are independent of the audible turn. A later button
        // press must not prevent reconciliation of an earlier durable recording.
        if (strcmp(type->valuestring, "capture_receipt") == 0 ||
            strcmp(type->valuestring, "capture_context") == 0) {
            auto session = cJSON_GetObjectItemCaseSensitive(root, "session_id");
            auto* websocket = static_cast<WebsocketProtocol*>(protocol.get());
            provisions::VoiceContext negotiated;
            if (!cJSON_IsString(session) || !protocol->IsAudioChannelOpened() ||
                protocol->session_id() != session->valuestring ||
                !websocket->GetCaptureContext(negotiated)) {
                reject_gateway_frame();
                return;
            }
            auto recorder = std::atomic_load(&provisions_recorder_);
            if (strcmp(type->valuestring, "capture_receipt") == 0) {
                provisions::VoiceCaptureReceipt receipt;
                if (!provisions::ParseVoiceReceipt(root, receipt) ||
                    (receipt.capture.IsDictation() && !websocket->DictationNegotiated())) {
                    reject_gateway_frame();
                    return;
                }
                if (recorder)
                    recorder->Acknowledge(receipt);
            } else {
                provisions::VoiceContext context;
                if (!HasExactKeys(root, {"session_id", "type", "context"}) ||
                    !provisions::ParseVoiceContext(
                        cJSON_GetObjectItemCaseSensitive(root, "context"), context) ||
                    !websocket->AcceptCaptureContext(context, true)) {
                    reject_gateway_frame();
                    return;
                }
                if (!recorder || !recorder->UpdateContext(context)) {
                    reject_gateway_frame();
                    return;
                }
            }
            return;
        }
#endif
        if (strcmp(type->valuestring, "provisions") != 0 && strcmp(type->valuestring, "tts") != 0) {
            ESP_LOGE(TAG, "Rejecting unsupported Provisions gateway frame type");
            reject_gateway_frame();
            return;
        }
        uint32_t gateway_turn = 0;
        auto reply_state = cJSON_GetObjectItem(root, "state");
        const bool heartbeat = strcmp(type->valuestring, "provisions") == 0 &&
                               cJSON_IsString(reply_state) &&
                               strcmp(reply_state->valuestring, "heartbeat") == 0;
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (!heartbeat && timer_player_.Fenced() && !dictation_screen_.load()) {
            reject_gateway_frame();
            return;
        }
#endif
        if (!heartbeat) {
            auto turn = cJSON_GetObjectItem(root, "turn_id");
            if (!cJSON_IsNumber(turn) || turn->valuedouble < 1 ||
                turn->valuedouble > 2147483647.0 ||
                turn->valuedouble != static_cast<uint32_t>(turn->valuedouble)) {
                reject_gateway_frame();
                return;
            }
            gateway_turn = static_cast<uint32_t>(turn->valuedouble);
            if (!GetProtocol()) {
                return;
            }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            // Talk-path guards belong on the paint callback. Dictation review
            // must not be dropped here: local-capture listen zeroes
            // capture_press, so ProvisionsReplyInterrupted() stays true.
#else
            if (ProvisionsReplyInterrupted() ||
                !GetProtocol()->IsCurrentVoiceTurn(gateway_turn) ||
                manual_listening_requested_.load(std::memory_order_acquire)) {
                return;
            }
#endif
        }
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        if (strcmp(type->valuestring, "provisions") == 0) {
            auto session = cJSON_GetObjectItem(root, "session_id");
            auto state = cJSON_GetObjectItem(root, "state");
            auto text = cJSON_GetObjectItem(root, "text");
            const bool valid_session = cJSON_IsString(session) && GetProtocol() &&
                                       GetProtocol()->session_id() == session->valuestring;
            bool valid = valid_session && cJSON_IsString(state);
            bool working = false;
            bool terminal = false;
            std::string display_text;

            if (valid && HasProvisionsTimerSnapshotConsumer() &&
                (strcmp(state->valuestring, "timer_snapshot") == 0 ||
                 strcmp(state->valuestring, "timer_snapshot_reset") == 0)) {
                ProvisionsTimerSnapshot::Update update;
                const auto result =
                    provisions_timer_snapshot_gate_.Apply(root, protocol_->session_id(), update);
                if (result == ProvisionsTimerSnapshot::ApplyResult::kStaleRevision) {
                    ESP_LOGW(TAG, "Ignoring stale Provisions timer snapshot");
                    return;
                }
                if (result != ProvisionsTimerSnapshot::ApplyResult::kAccepted) {
                    ESP_LOGE(TAG, "Rejecting malformed Provisions timer snapshot");
                    reject_gateway_frame();
                    return;
                }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                // Two sources must not fight over the dial: while ring timers are
                // negotiated the player-derived update (ServiceTimers) wins and a
                // phone-style snapshot is accepted by the gate but not painted.
                if (static_cast<WebsocketProtocol*>(protocol_.get())->TimersNegotiated()) {
                    ESP_LOGW(TAG, "Ignoring phone timer snapshot while ring timers own the dial");
                    return;
                }
#endif
                Schedule([this, update = std::move(update)]() {
                    ProvisionsTimerSnapshotCallback callback;
                    {
                        std::lock_guard<std::mutex> lock(provisions_timer_snapshot_callback_mutex_);
                        callback = provisions_timer_snapshot_callback_;
                    }
                    if (callback) {
                        callback(update);
                    }
                });
                return;
            }

            if (valid && strcmp(state->valuestring, "heartbeat") == 0) {
                valid = HasExactKeys(root, {"session_id", "type", "state"});
                if (valid) {
                    return;
                }
            } else if (valid && strcmp(state->valuestring, "working") == 0) {
                valid = HasExactKeys(root, {"session_id", "type", "state", "text", "turn_id"}) &&
                        cJSON_IsString(text) && strcmp(text->valuestring, "Working") == 0;
                working = valid;
            } else if (valid && strcmp(state->valuestring, "result") == 0) {
                auto receipt_id = cJSON_GetObjectItem(root, "receipt_id");
                valid = HasExactKeys(root, {"session_id", "type", "state", "text", "receipt_id",
                                            "turn_id"}) &&
                        cJSON_IsString(text) && IsApprovedReceiptText(text->valuestring) &&
                        cJSON_IsString(receipt_id) &&
                        ProvisionsEndpointPolicy::IsCanonicalUuid(receipt_id->valuestring);
                terminal = valid;
                if (valid) {
                    display_text = text->valuestring;
                }
            } else if (valid && (strcmp(state->valuestring, "success") == 0 ||
                                 strcmp(state->valuestring, "not_found") == 0 ||
                                 strcmp(state->valuestring, "warning") == 0)) {
                const bool text_ok =
                    cJSON_IsString(text) && IsApprovedFaceText(text->valuestring);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                // Dictation review must not close the socket over an extra key.
                if (text_ok && (dictation_screen_.load() || dictation_review_pending_)) {
                    valid = true;
                    terminal = true;
                    display_text = text->valuestring;
                } else
#endif
                {
                    valid = HasExactKeys(root, {"session_id", "type", "state", "text", "turn_id"}) &&
                            text_ok;
                    terminal = valid;
                    if (valid) {
                        display_text = text->valuestring;
                    }
                }
            } else {
                valid = false;
            }

            if (!valid) {
                ESP_LOGE(TAG, "Rejecting malformed Provisions state frame");
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                if (dictation_screen_.load() || dictation_review_pending_)
                    return;
#endif
                reject_gateway_frame();
                return;
            }
            if (working) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                if (!(dictation_screen_.load() || dictation_review_pending_))
#endif
                    InvalidateProvisionsTtsTurn();
                Schedule(
                    [this, gateway_turn, gateway_session = std::string(session->valuestring)]() {
                        if (GetProtocol() && GetProtocol()->IsAudioChannelOpened() &&
                            GetProtocol()->session_id() == gateway_session &&
                            GetProtocol()->IsCurrentVoiceTurn(gateway_turn) &&
                            !ProvisionsReplyInterrupted() && !manual_listening_requested_.load()) {
                            SetProvisionsResponsePending(true);
                        }
                    });
                return;
            }
            if (terminal) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                if (!(dictation_screen_.load() || dictation_review_pending_ ||
                      IsOrbitShoppingFace() || IsOrbitNotesFace()))
#endif
                    InvalidateProvisionsTtsTurn();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                const bool heard_ok = strcmp(state->valuestring, "success") == 0;
#else
                const bool heard_ok = false;
#endif
                Schedule([this, display, gateway_turn, heard_ok,
                          gateway_session = std::string(session->valuestring),
                          message = std::move(display_text)]() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                    RememberShoppingListFace(message);
                    RememberNotesFace(message);
                    if (orbit_view_.load() == OrbitView::Shopping ||
                        orbit_view_.load() == OrbitView::Notes) {
                        if (GetProtocol() && GetProtocol()->IsAudioChannelOpened() &&
                            GetProtocol()->session_id() == gateway_session) {
                            SetProvisionsResponsePending(false);
                        }
                        return;
                    }
                    if (dictation_screen_.load()) {
                        dictation_heard_ = message;
                        dictation_heard_incoming_.clear();
                        dictation_heard_ok_ = heard_ok;
                        dictation_review_pending_ = true;
                        dictation_heard_at_us_ = esp_timer_get_time();
                        ESP_LOGI(TAG, "Dictation review face: %s", message.c_str());
                        ServiceDictation();
                        if (GetProtocol() && GetProtocol()->IsAudioChannelOpened() &&
                            GetProtocol()->session_id() == gateway_session) {
                            SetProvisionsResponsePending(false);
                        }
                        return;
                    }
#endif
                    if (!GetProtocol() || GetProtocol()->session_id() != gateway_session) {
                        return;
                    }
                    if (!GetProtocol()->IsAudioChannelOpened() ||
                        ProvisionsReplyInterrupted() ||
                        !GetProtocol()->IsCurrentVoiceTurn(gateway_turn) ||
                        manual_listening_requested_.load()) {
                        return;
                    }
                    SetProvisionsResponsePending(false);
                    display->ShowNotification(message.c_str(), 3000);
                });
                return;
            }
        } else
#endif
            if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            auto session = cJSON_GetObjectItem(root, "session_id");
            const bool valid_session = cJSON_IsString(session) && GetProtocol() &&
                                       GetProtocol()->session_id() == session->valuestring;
            if (!valid_session) {
                ESP_LOGE(TAG, "Rejecting TTS frame with an invalid session");
                reject_gateway_frame();
                return;
            }
            const std::string gateway_session(session->valuestring);
#endif
            if (!cJSON_IsString(state)) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                ESP_LOGE(TAG, "Rejecting TTS frame without a state");
                reject_gateway_frame();
#endif
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                if (!HasExactKeys(root, {"session_id", "type", "state", "turn_id"})) {
                    ESP_LOGE(TAG, "Rejecting malformed TTS start frame");
                    reject_gateway_frame();
                    return;
                }
                const auto transition = provisions_tts_turn_.Start();
                if (transition.outcome == ProvisionsTtsTurn::Outcome::kDuplicate) {
                    return;
                }
                provisions_tts_deadline_us_.store(esp_timer_get_time() + kProvisionsTtsTimeoutUs);
                Schedule([this, gateway_session, gateway_turn, token = transition.token]() {
                    provisions_tts_turn_.WithCurrent(token, [this, &gateway_session,
                                                             gateway_turn]() {
                        if (!GetProtocol() || !GetProtocol()->IsAudioChannelOpened() ||
                            GetProtocol()->session_id() != gateway_session) {
                            return;
                        }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                        if ((IsOrbitShoppingFace() || IsOrbitNotesFace()) &&
                            manual_listening_requested_.load())
                            return;
                        if (!dictation_screen_.load() && !IsOrbitShoppingFace() &&
                            !IsOrbitNotesFace() &&
                            (!GetProtocol()->IsCurrentVoiceTurn(gateway_turn) ||
                             ProvisionsReplyInterrupted() ||
                             manual_listening_requested_.load())) {
                            return;
                        }
#else
                        if (!GetProtocol()->IsCurrentVoiceTurn(gateway_turn) ||
                            ProvisionsReplyInterrupted() ||
                            manual_listening_requested_.load()) {
                            return;
                        }
#endif
                        SetProvisionsResponsePending(false);
                        aborted_ = false;
                        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                        if (dictation_screen_.load())
                            dictation_readback_.store(true);
#endif
                        SetDeviceState(kDeviceStateSpeaking);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                        if (dictation_screen_.load())
                            ServiceDictation();
#endif
                    });
                });
#else
                Schedule([this]() {
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
#endif
            } else if (strcmp(state->valuestring, "stop") == 0) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                if (!HasExactKeys(root, {"session_id", "type", "state", "turn_id"})) {
                    ESP_LOGE(TAG, "Rejecting malformed TTS stop frame");
                    reject_gateway_frame();
                    return;
                }
                const auto transition = provisions_tts_turn_.Stop();
                if (transition.outcome == ProvisionsTtsTurn::Outcome::kDuplicate) {
                    return;
                }
                provisions_tts_deadline_us_.store(0);
                Schedule([this, gateway_session, gateway_turn, token = transition.token]() {
                    provisions_tts_turn_.WithCurrent(token, [this, &gateway_session,
                                                             gateway_turn]() {
                        if (!GetProtocol() || !GetProtocol()->IsAudioChannelOpened() ||
                            GetProtocol()->session_id() != gateway_session) {
                            return;
                        }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                        if (dictation_screen_.load()) {
                            dictation_readback_.store(false);
                            if (!dictation_heard_.empty()) {
                                dictation_heard_at_us_ = esp_timer_get_time();
                                dictation_heard_voice_done_ = true;
                            }
                            SetProvisionsResponsePending(false);
                            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                            if (GetDeviceState() == kDeviceStateSpeaking)
                                SetDeviceState(kDeviceStateIdle);
                            ServiceDictation();
                            return;
                        }
                        if (IsOrbitShoppingFace() || IsOrbitNotesFace()) {
                            SetProvisionsResponsePending(false);
                            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                            if (GetDeviceState() == kDeviceStateSpeaking)
                                SetDeviceState(kDeviceStateIdle);
                            return;
                        }
#endif
                        if (!GetProtocol()->IsCurrentVoiceTurn(gateway_turn) ||
                            ProvisionsReplyInterrupted() ||
                            manual_listening_requested_.load()) {
                            return;
                        }
                        SetProvisionsResponsePending(false);
                        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                        if (GetDeviceState() == kDeviceStateSpeaking) {
                            if (listening_mode_ == kListeningModeManualStop) {
                                SetDeviceState(kDeviceStateIdle);
                            } else {
                                SetDeviceState(kDeviceStateListening);
                            }
                        }
                    });
                });
#else
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
#endif
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
#if !CONFIG_PROVISIONS_GATEWAY_REQUIRED
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                auto text = cJSON_GetObjectItem(root, "text");
                bool sentence_keys =
                    HasExactKeys(root, {"session_id", "type", "state", "text", "turn_id"});
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                auto capture_context = cJSON_GetObjectItemCaseSensitive(root, "capture_context");
                provisions::VoiceContext sentence_context;
                const bool has_sentence_context = capture_context != nullptr;
                if (has_sentence_context) {
                    provisions::VoiceContext negotiated;
                    sentence_keys =
                        HasExactKeys(root, {"session_id", "type", "state", "text", "turn_id",
                                            "capture_context"}) &&
                        provisions::ParseVoiceContext(capture_context, sentence_context) &&
                        static_cast<WebsocketProtocol*>(protocol.get())
                            ->GetCaptureContext(negotiated) &&
                        negotiated.conversation_id == sentence_context.conversation_id;
                }
#endif
                if (!sentence_keys || !cJSON_IsString(text) ||
                    !ProvisionsTtsText::IsValid(text->valuestring)) {
                    ESP_LOGE(TAG, "Rejecting malformed TTS sentence frame");
                    reject_gateway_frame();
                    return;
                }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                if (has_sentence_context) {
                    auto recorder = std::atomic_load(&provisions_recorder_);
                    if (!recorder || !recorder->PrepareContext(sentence_context)) {
                        reject_gateway_frame();
                        return;
                    }
                    // Storage preparation can wait while a new physical press
                    // or protocol replacement cancels this answer.
                    if (GetProtocol() != protocol || !protocol->IsAudioChannelOpened() ||
                        protocol->session_id() != gateway_session ||
                        !protocol->IsCurrentVoiceTurn(gateway_turn) ||
                        ProvisionsReplyInterrupted() || manual_listening_requested_.load())
                        return;
                }
#endif
                const auto transition = provisions_tts_turn_.Sentence();
                if (transition.outcome == ProvisionsTtsTurn::Outcome::kDuplicate) {
                    return;
                }
                if (transition.outcome == ProvisionsTtsTurn::Outcome::kInvalidOrder) {
                    ESP_LOGE(TAG, "Rejecting out-of-order TTS sentence frame");
                    reject_gateway_frame();
                    return;
                }
                // The authenticated gateway already sends the exact words that
                // are about to play. Keep the standalone device path direct:
                // copy the cJSON-owned value, then render it on the main task.
                // Do not log the text because it can contain private yacht data.
                Schedule([this, display, gateway_session, gateway_turn, token = transition.token,
                          message = std::string(text->valuestring)
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                              ,
                          sentence_context, has_sentence_context
#endif
                ]() {
                    provisions_tts_turn_.WithCurrent(token, [this, display, &gateway_session,
                                                             gateway_turn, &message
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                                                             ,
                                                             &sentence_context, has_sentence_context
#endif
                    ]() {
                        if (!GetProtocol() || !GetProtocol()->IsAudioChannelOpened() ||
                            GetProtocol()->session_id() != gateway_session ||
                            GetDeviceState() != kDeviceStateSpeaking) {
                            return;
                        }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                        if (orbit_view_.load() == OrbitView::Shopping) {
                            RememberShoppingListSpeech(message);
                            return;
                        }
                        if (orbit_view_.load() == OrbitView::Notes)
                            return;
                        if (dictation_screen_.load())
                            return;
#endif
                        if (!GetProtocol()->IsCurrentVoiceTurn(gateway_turn) ||
                            ProvisionsReplyInterrupted() ||
                            manual_listening_requested_.load()) {
                            return;
                        }
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
                        if (has_sentence_context) {
                            auto active = GetProtocol();
                            if (!active || !static_cast<WebsocketProtocol*>(active.get())
                                                ->AcceptCaptureContext(sentence_context))
                                return;
                            auto recorder = std::atomic_load(&provisions_recorder_);
                            if (!recorder || !recorder->ActivateContext(sentence_context))
                                return;
                        }
#endif
                        display->SetChatMessage("assistant", message.c_str());
                    });
                });
            } else {
                ESP_LOGE(TAG, "Rejecting unsupported TTS state");
                reject_gateway_frame();
#endif
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
#if !CONFIG_PROVISIONS_GATEWAY_REQUIRED
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
            }
#endif
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            provisions_response_pending_.store(false);
#endif
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule(
                    [this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    if (!protocol->Start()) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        ESP_LOGE(TAG, "Failed to authenticate the Provisions gateway");
#endif
    }
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    // Bootstrap retries can also report errors from the activation task while
    // cached-context recording continues offline.
    if (manual_listening_requested_.load())
        return;
#endif
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        display->SetStatus(GetProvisionsIdleStatus());
#else
        display->SetStatus(Lang::Strings::STANDBY);
#endif
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
const char* Application::GetProvisionsIdleStatus() const {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (provisions_recording_failed_.load())
        return "Couldn't save";
    if (provisions_recording_saving_.load())
        return "Saving";
    if (provisions_response_pending_.load())
        return "Working";
    if (auto recorder = std::atomic_load(&provisions_recorder_)) {
        if (!recorder->IsReady() || !recorder->HasContext())
            return "Capture unavailable";
        if (recorder->RetryPending())
            return "Retry queued";
        // Only a storage/context fault is an error. A recording the server
        // retired (needs_attention) or whose offers ran out stays in flash
        // without holding the face on "Please try again"; blue hold still retries.
        if (recorder->HasFault())
            return "Recording kept";
        if (recorder->PendingCount() > 0)
            return "Saved on Orbit";
    }
#endif
    if (!GetProtocol() || !GetProtocol()->IsAudioChannelOpened()) {
        return "Unavailable";
    }
    // Orbit Lite: a status face named by the gateway survives the 1 s tick
    // until the next press, tts start, turn end or face.
    if (const char* face = lite_idle_status_.load();
        face != nullptr && !provisions_response_pending_.load()) {
        return face;
    }
    return provisions_response_pending_.load() ? "Working" : "Ready";
}

void Application::NoteProvisionsOffline() {
    if (!provisions_offline_signal_.Offline()) {
        return;
    }
    ESP_LOGW(TAG, "Provisions gateway offline");
    if (!Board::GetInstance().PulseHaptic(kProvisionsOfflineBuzzMs)) {
        ESP_LOGI(TAG, "No haptic on this board; OFFLINE face only");
    }
}

void Application::NoteProvisionsOnline() {
    if (provisions_offline_signal_.Online()) {
        ESP_LOGI(TAG, "Provisions gateway online");
    }
}

void Application::SetProvisionsResponsePending(bool pending) {
    provisions_response_pending_.store(pending);
    provisions_response_ticks_ = 0;
    if (GetDeviceState() == kDeviceStateIdle
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        && !dictation_screen_.load() && !IsOrbitShoppingFace() && !IsOrbitNotesFace()
#endif
    ) {
        Board::GetInstance().GetDisplay()->SetStatus(GetProvisionsIdleStatus());
    }
}

void Application::InvalidateProvisionsTtsTurn() {
    provisions_tts_deadline_us_.store(0);
    provisions_tts_turn_.Invalidate();
}

// ---- Orbit Lite ------------------------------------------------------------
// Thin gateway (provisions.mode == "lite"): stock xiaozhi tts/stt frames plus
// {"type":"provisions","state":"face",...}. The one correlated control is an
// exact capture_consumed acknowledgement after a completed reply; it is not a
// durable transcript receipt. No fence, grant or timer authority. Playback is
// jitter-buffered; Talk aborts and records on the same hold.

bool Application::PushLitePlayback(std::unique_ptr<AudioStreamPacket>& packet) {
    // Called under the jitter buffer lock from the socket or pump-timer task.
    // Refusing leaves the frame at the head of the buffer for the next pump.
    if (GetDeviceState() != kDeviceStateSpeaking || !audio_service_.HasDecodeQueueRoom()) {
        return false;
    }
    if (!audio_service_.PushPacketToDecodeQueue(std::move(packet), false)) {
        // Refused after the room check (a decoder reset slipped in between).
        // The move already consumed the frame; count it as delivered.
        ESP_LOGW(TAG, "Orbit Lite frame lost at the decode queue");
    }
    return true;
}

void Application::PumpLitePlayback() {
    lite_playback_.Pump(static_cast<uint64_t>(esp_timer_get_time() / 1000), lite_playback_sink_);
}

void Application::StartLitePump() {
    if (lite_pump_timer_ == nullptr || lite_pump_running_.exchange(true)) {
        return;
    }
    if (esp_timer_start_periodic(lite_pump_timer_, kProvisionsLitePumpPeriodUs) != ESP_OK) {
        lite_pump_running_.store(false);
        ESP_LOGE(TAG, "Orbit Lite playback pump could not start");
    }
}

void Application::StopLitePump() {
    if (lite_pump_timer_ != nullptr && lite_pump_running_.exchange(false)) {
        esp_timer_stop(lite_pump_timer_);
    }
}

void Application::ResetLitePlayback() {
    StopLitePump();
    lite_playback_.Reset();
}

// Main task. The reply is over (drained, aborted by the gateway, or timed
// out): back to Ready. The face override clears with the turn.
void Application::FinishLiteTurn() {
    ResetLitePlayback();
    provisions_tts_deadline_us_.store(0);
    lite_idle_status_.store(nullptr);
    SetProvisionsResponsePending(false);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateSpeaking) {
        SetDeviceState(kDeviceStateIdle);
    }
}

// Socket task. Parses here, renders on the main task.
void Application::HandleLiteGatewayFrame(const cJSON* root, const char* type) {
    auto display = Board::GetInstance().GetDisplay();
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (strcmp(type, "timer") == 0) {
        auto protocol = GetProtocol();
        auto action = cJSON_GetObjectItemCaseSensitive(root, "action");
        if (!protocol || !cJSON_IsString(action)) {
            ESP_LOGW(TAG, "Ignoring invalid Orbit Lite timer frame");
            return;
        }
        auto* websocket = static_cast<WebsocketProtocol*>(protocol.get());
        bool accepted = false;
        if (strcmp(action->valuestring, "dismiss_ack") == 0) {
            accepted = websocket->TimersNegotiated() &&
                       timer_dismissals_.OnAck(root, protocol->session_id());
        } else if (strcmp(action->valuestring, "snapshot") == 0) {
            accepted = timer_player_.OnJson(root, protocol->session_id(),
                                            websocket->TimersNegotiated(),
                                            provisions_physical_press_.id());
        }
        if (!accepted)
            ESP_LOGW(TAG, "Ignoring unsupported Orbit Lite timer frame");
        return;
    }
#endif
    if (strcmp(type, "tts") == 0) {
        auto state = cJSON_GetObjectItem(root, "state");
        if (!cJSON_IsString(state)) {
            ESP_LOGW(TAG, "Orbit Lite tts frame without a state");
            return;
        }
        if (strcmp(state->valuestring, "start") == 0) {
            if (manual_listening_requested_.load(std::memory_order_acquire)) {
                return;  // Talk is held: the abort went out, this reply is stale.
            }
            provisions_tts_deadline_us_.store(esp_timer_get_time() + kProvisionsTtsTimeoutUs);
            Schedule([this]() {
                if (!IsLiteMode() || manual_listening_requested_.load()) {
                    return;
                }
                lite_idle_status_.store(nullptr);
                SetProvisionsResponsePending(false);
                aborted_ = false;
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
                // Speaking resets the decoder and then enables the jitter
                // buffer (HandleStateChangedEvent), so frames that arrived
                // before this start are played, not dropped.
                if (GetDeviceState() == kDeviceStateIdle) {
                    SetDeviceState(kDeviceStateSpeaking);
                }
            });
        } else if (strcmp(state->valuestring, "stop") == 0) {
            Schedule([this]() {
                if (!IsLiteMode()) {
                    return;
                }
                if (GetDeviceState() != kDeviceStateSpeaking) {
                    // A stop without a start we accepted: nothing can play.
                    ResetLitePlayback();
                    provisions_tts_deadline_us_.store(0);
                    SetProvisionsResponsePending(false);
                    return;
                }
                // Drain: release what is held regardless of the start rule,
                // then finish when the decode queue runs dry.
                const bool nothing_held = lite_playback_.Stop();
                PumpLitePlayback();
                if (nothing_held && audio_service_.IsPlaybackIdle()) {
                    FinishLiteTurn();
                }
                // Otherwise MAIN_EVENT_PLAYBACK_DRAINED finishes the turn.
            });
        } else if (strcmp(state->valuestring, "sentence_start") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (!cJSON_IsString(text) || !ProvisionsTtsText::IsValid(text->valuestring)) {
                return;
            }
            // Not logged: the line can carry private galley data.
            Schedule([this, display, message = std::string(text->valuestring)]() {
                if (!IsLiteMode() || manual_listening_requested_.load()) {
                    return;
                }
                display->SetChatMessage("assistant", message.c_str());
            });
        } else {
            ESP_LOGD(TAG, "Ignoring Orbit Lite tts state %s", state->valuestring);
        }
        return;
    }
    if (strcmp(type, "stt") == 0) {
        auto text = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(text) && ProvisionsTtsText::IsValid(text->valuestring)) {
            Schedule([display, message = std::string(text->valuestring)]() {
                display->SetChatMessage("user", message.c_str());
            });
        }
        return;
    }
    if (strcmp(type, "provisions") == 0) {
        auto state = cJSON_GetObjectItem(root, "state");
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        if (cJSON_IsString(state) && strcmp(state->valuestring, "capture_consumed") == 0) {
            const auto protocol = GetProtocol();
            auto recorder = std::atomic_load(&provisions_recorder_);
            provisions::VoiceCaptureReceipt receipt;
            if (!protocol || !recorder ||
                !provisions::ParseLiteCaptureConsumed(root, protocol->session_id(), receipt) ||
                !recorder->Acknowledge(receipt)) {
                ESP_LOGW(TAG, "Ignoring invalid Orbit Lite capture acknowledgement");
            }
            return;
        }
#endif
        if (!cJSON_IsString(state) || strcmp(state->valuestring, "face") != 0) {
            ESP_LOGD(TAG, "Ignoring Orbit Lite provisions frame");
            return;
        }
        auto name = cJSON_GetObjectItem(root, "face");
        provisions::lite::Face face;
        if (!cJSON_IsString(name) || !provisions::lite::ParseFace(name->valuestring, face)) {
            ESP_LOGW(TAG, "Ignoring unknown Orbit Lite face");
            return;
        }
        auto text = cJSON_GetObjectItem(root, "text");
        std::string line = cJSON_IsString(text) ? provisions::lite::FaceText(text->valuestring)
                                                : std::string();
        Schedule([this, face, line = std::move(line)]() {
            if (IsLiteMode()) {
                RenderLiteFace(face, line);
            }
        });
        return;
    }
    // Fence, receipt, grant and heartbeat: not part of lite.
    ESP_LOGD(TAG, "Ignoring %s frame in Orbit Lite mode", type);
}

// Main task. Mapping table: provisions_lite_face.h.
void Application::RenderLiteFace(provisions::lite::Face face, const std::string& text) {
    using provisions::lite::Face;
    if (manual_listening_requested_.load()) {
        return;  // Talk is held: the LISTENING screen wins.
    }
    auto display = Board::GetInstance().GetDisplay();
    const auto render = provisions::lite::RenderFor(face);
    lite_idle_status_.store(render.idle_status);
    if (provisions::lite::EndsTurn(face)) {
        const bool draining_reply =
            face == Face::kReady && GetDeviceState() == kDeviceStateSpeaking &&
            lite_playback_.state() == LitePlaybackBuffer::State::kDraining;
        if (!draining_reply) {
            provisions_tts_deadline_us_.store(0);
            if (GetDeviceState() == kDeviceStateSpeaking) {
                ResetLitePlayback();
                audio_service_.ResetDecoder();
                SetDeviceState(kDeviceStateIdle);
            }
            SetProvisionsResponsePending(false);
        }
    }
    if (render.status != nullptr && GetDeviceState() == kDeviceStateIdle) {
        display->SetStatus(face == Face::kReady ? GetProvisionsIdleStatus() : render.status);
    }
    if (render.notification != nullptr) {
        display->ShowNotification(render.notification);
    }
    if (!text.empty()) {
        display->SetChatMessage("assistant", text.c_str());
    }
}

#if CONFIG_PROVISIONS_LOCAL_CAPTURE
// The Lite gateway sends no durable capture_receipt. The upload's
// own `listen stop` proves only that the bytes left the device, never that a
// server committed them, so it is not a receipt: the journal entry is kept in
// flash and marked "uploaded, awaiting server receipt" so it stops being
// re-offered every 30 s. Only a correlated durable capture_receipt (full
// gateway) or the bounded show-time eviction in the recorder removes it.
void Application::MarkLiteUploaded(const std::shared_ptr<const provisions::VoiceReplay>& replay) {
    auto recorder = std::atomic_load(&provisions_recorder_);
    if (!recorder || !replay) {
        return;
    }
    // A full-journal Live-only replay has no local slot. Its successful upload
    // must not manufacture an awaiting marker or imply a retained copy.
    if (replay->slot == provisions::VoiceOutbox::kSlots)
        return;
    uint64_t uploaded_unix_ms = 0;
    if (has_server_time_) {
        timeval now{};
        if (gettimeofday(&now, nullptr) == 0 && now.tv_sec > 0)
            uploaded_unix_ms = static_cast<uint64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
    }
    if (!recorder->MarkUploadedAwaitingReceipt(*replay, uploaded_unix_ms)) {
        ESP_LOGW(TAG, "Orbit Lite: upload mark not queued; the capture stays journalled");
    }
}
#endif

#if CONFIG_PROVISIONS_LOCAL_CAPTURE
void Application::HandleVoiceRecordingResult(provisions::VoiceRecorder::Result result,
                                             uint32_t press) {
    using Result = provisions::VoiceRecorder::Result;
    auto recorder = std::atomic_load(&provisions_recorder_);
    if (result == Result::DictationDiscarded) {
        if (IsOrbitService()) {
            orbit_service_status_ = "Discarded at desk";
            PaintOrbitService();
        }
        return;
    }
    if (result == Result::DictationReady) {
        if (dictation_screen_.load() && manual_listening_requested_.load() &&
            provisions_physical_press_.IsCurrent(press))
            HandleStartListeningEvent();
        else if (recorder)
            recorder->Release(press);
        ServiceDictation();
        return;
    }
    if (result == Result::DictationChanged || result == Result::DictationAuthorized) {
        if (provisions_recording_was_dictation_ && recorder && !recorder->DictationBusy() &&
            provisions_recording_started_press_ == 0)
            provisions_recording_saving_.store(false);
        ServiceDictation();
        return;
    }
    if (result == Result::DictationRecorded) {
        {
            std::lock_guard<std::mutex> lock(provisions_recording_control_mutex_);
            if (press != 0 && provisions_physical_press_.IsCurrent(press) &&
                !manual_listening_requested_.load()) {
                auto& board = Board::GetInstance();
                if (!dictation_screen_.load())
                    board.GetDisplay()->ShowLocalCaptureReceipt();
                board.PulseLocalCaptureHaptic(90);
                audio_service_.PlayLocalFeedback(Lang::Sounds::OGG_SUCCESS);
            }
        }
        ServiceDictation();
        return;
    }
    // Main-task result publication is serialized with recording startup.
    // The timer-owned physical-held flag is never changed by a delayed result.
    bool current = false;
    {
        std::lock_guard<std::mutex> lock(provisions_recording_control_mutex_);
        current = press != 0 && provisions_physical_press_.IsCurrent(press);
        if (current) {
            if (result == Result::Saved) {
                provisions_recording_saving_.store(false);
                provisions_recording_local_.store(true);
            } else if (result == Result::Failed) {
                audio_service_.StopLocalRecording(press);
                provisions_recording_saving_.store(false);
                provisions_recording_failed_.store(true);
            } else if (result == Result::LiveOnly) {
                provisions_recording_saving_.store(false);
                provisions_recording_local_.store(false);
                provisions_recording_failed_.store(false);
            } else if (result == Result::Synced || result == Result::Consumed) {
                provisions_recording_local_.store(false);
            }
        }
    }
    current = current && provisions_physical_press_.IsCurrent(press) &&
              !manual_listening_requested_.load();
    if (result == Result::Saved) {
        if (current) {
            auto protocol = GetProtocol();
            const bool offline = !protocol || !protocol->IsAudioChannelOpened();
            bool queued = false;
            {
                std::lock_guard<std::mutex> lock(provisions_recording_control_mutex_);
                if (provisions_physical_press_.IsCurrent(press) &&
                    !manual_listening_requested_.load())
                    queued = audio_service_.PlayLocalFeedback(offline ? provisions::feedback::kSaved
                                                                      : Lang::Sounds::OGG_SUCCESS);
            }
            if (offline && queued)
                Board::GetInstance().GetDisplay()->SetChatMessage(
                    "assistant", "Saved on Orbit. I'll sync when connected.");
        }
        if (recorder)
            recorder->RequestReplay();
    } else if (result == Result::Failed && provisions_physical_press_.IsCurrent(press)) {
        SetDeviceState(kDeviceStateIdle);
        Alert("Couldn't save", "I couldn't save that. Please repeat it.", "cancel", {});
        std::lock_guard<std::mutex> lock(provisions_recording_control_mutex_);
        if (provisions_physical_press_.IsCurrent(press) && !manual_listening_requested_.load())
            audio_service_.PlayLocalFeedback(provisions::feedback::kFailed);
    } else if (result == Result::Uploaded) {
        // Orbit Lite: sent, still on the ring, unconfirmed by any server receipt.
        if (!manual_listening_requested_.load() && GetDeviceState() == kDeviceStateIdle)
            Board::GetInstance().GetDisplay()->SetChatMessage(
                "system", "Sent. Kept on Orbit until confirmed.");
    } else if (result == Result::Evicted) {
        ESP_LOGW(TAG,
                 "Orbit Lite: evicted the oldest uploaded-awaiting-receipt capture (press %u) "
                 "older than 30 min to journal a new press",
                 static_cast<unsigned>(press));
    } else if (result == Result::NeedsAttention && !manual_listening_requested_.load()) {
        Board::GetInstance().GetDisplay()->SetChatMessage(
            "system", recorder && recorder->CanRetry() ? "Recording kept. Hold blue to retry."
                                                       : "Recording kept. Speech needs attention.");
    } else if ((result == Result::RetryQueued || result == Result::RetryUnavailable) &&
               !manual_listening_requested_.load() && GetDeviceState() == kDeviceStateIdle) {
        Board::GetInstance().GetDisplay()->SetChatMessage(
            "system", result == Result::RetryQueued ? "Retry queued. Recording stays saved."
                                                    : "Recording kept. Retry unavailable.");
    }
    if (GetDeviceState() == kDeviceStateIdle)
        Board::GetInstance().GetDisplay()->SetStatus(GetProvisionsIdleStatus());
}

void Application::SendVoiceRecording(std::shared_ptr<const provisions::VoiceReplay> replay) {
    // An alarm-stop capture is exempt from the timer fence: the fence exists to
    // keep ordinary traffic off the air while an alarm owns the slot, and this
    // capture is the one utterance that can end it.
    const bool alarm_stop =
        replay && replay->press != 0 && replay->press == alarm_listen_press_.load();
    if (timer_player_.Fenced() && !alarm_stop)
        return;
    auto protocol = GetProtocol();
    const bool service_upload = IsOrbitService() && replay && replay->capture.IsDictation();
    if (!protocol || !protocol->IsAudioChannelOpened() ||
        (!service_upload &&
         (manual_listening_requested_.load() || GetDeviceState() != kDeviceStateIdle)) ||
        provisions_response_pending_.load())
        return;
    bool expected = false;
    if (!provisions_network_busy_.compare_exchange_strong(expected, true))
        return;
    const uint32_t physical = provisions_physical_press_.id();
    const bool deferred =
        replay->capture.IsDictation() || replay->press == 0 || replay->press != physical;
    if (protocol->IsLiteMode() && replay->capture.IsDictation()) {
        // Explicitly unsupported on lite: dictation is never negotiated there.
        // The segment stays journalled for the full gateway; nothing is retired.
        ESP_LOGD(TAG, "Orbit Lite: dictation segment kept; it needs the full gateway");
        provisions_network_busy_.store(false);
        return;
    }
    // Orbit Lite deferred captures (reboot, re-offer, superseded press) are
    // uploaded like any other; a capture is never retired without an upload.
    if (!deferred) {
        provisions_capture_press_.store(physical);
        SetProvisionsResponsePending(true);
    }
    struct Upload {
        Application* app;
        std::shared_ptr<Protocol> protocol;
        std::shared_ptr<const provisions::VoiceReplay> replay;
        uint32_t physical;
        bool deferred;
        bool alarm_stop;
    };
    auto* work =
        new (std::nothrow) Upload{this, protocol, std::move(replay), physical, deferred, alarm_stop};
    if (!work ||
        xTaskCreate(
            [](void* argument) {
                std::unique_ptr<Upload> work(static_cast<Upload*>(argument));
                auto* app = work->app;
                const bool sent =
                    static_cast<WebsocketProtocol*>(work->protocol.get())
                        ->SendStoredRecording(
                            *work->replay, work->deferred,
                            [app, physical = work->physical, protocol = work->protocol]() {
                                return app->GetProtocol() == protocol &&
                                       (app->IsOrbitService() ||
                                        (!app->manual_listening_requested_.load() &&
                                         app->provisions_physical_press_.id() == physical));
                            },
                            work->alarm_stop);
                app->Schedule([app, protocol = work->protocol, physical = work->physical, sent,
                               replay = std::move(work->replay)]() {
                    app->provisions_network_busy_.store(false);
                    if (app->GetProtocol() != protocol)
                        return;
                    // Upload alone is not completion: keep the journal slot and
                    // mark it awaiting the gateway's exact capture_consumed
                    // acknowledgement. Nothing is erased here.
                    if (sent && protocol->IsLiteMode())
                        app->MarkLiteUploaded(replay);
                    if (!sent && app->provisions_physical_press_.id() == physical)
                        app->SetProvisionsResponsePending(false);
                    if (app->GetDeviceState() == kDeviceStateIdle)
                        Board::GetInstance().GetDisplay()->SetStatus(
                            app->GetProvisionsIdleStatus());
                });
                work.reset();
                vTaskDelete(nullptr);
            },
            "orbit_upload", 8192, work, 3, nullptr) != pdPASS) {
        delete work;
        provisions_network_busy_.store(false);
        SetProvisionsResponsePending(false);
    }
}

void Application::ReconnectVoiceGateway() {
    auto protocol = GetProtocol();
    if (!protocol)
        return;
    bool expected = false;
    if (!provisions_network_busy_.compare_exchange_strong(expected, true))
        return;
    struct Reconnect {
        Application* app;
        std::shared_ptr<Protocol> protocol;
    };
    auto* work = new (std::nothrow) Reconnect{this, protocol};
    if (!work || xTaskCreate(
                     [](void* argument) {
                         std::unique_ptr<Reconnect> work(static_cast<Reconnect*>(argument));
                         const bool opened = work->protocol->OpenAudioChannel();
                         auto* app = work->app;
                         app->Schedule([app, protocol = work->protocol, opened]() {
                             app->provisions_network_busy_.store(false);
                             if (app->GetProtocol() != protocol)
                                 return;
                             if (opened && app->network_connected_.load()) {
                                 app->NoteProvisionsOnline();
                                 app->provisions_reconnect_attempts_ = 0;
                                 app->provisions_reconnect_wait_ticks_ = 0;
                                 app->provisions_gateway_rejections_ = 0;
                                 if (app->ota_) {
                                     app->has_server_time_ = app->ota_->HasServerTime();
                                     app->ota_->MarkCurrentVersionValid();
                                     app->ota_.reset();
                                 }
                             } else {
                                 protocol->CloseAudioChannel();
                                 app->NoteProvisionsOffline();
                                 const bool rejected =
                                     static_cast<WebsocketProtocol*>(protocol.get())
                                         ->LastOpenRejected();
                                 app->provisions_gateway_rejections_ =
                                     rejected ? provisions::reconnect::SaturatingIncrement(
                                                    app->provisions_gateway_rejections_)
                                              : 0;
                                 const auto retry = provisions::reconnect::AfterGatewayFailure(
                                     app->provisions_reconnect_attempts_,
                                     app->provisions_gateway_rejections_, esp_random());
                                 app->provisions_reconnect_attempts_ = retry.attempts;
                                 app->provisions_reconnect_wait_ticks_ = retry.wait_ticks;
                             }
                             if (app->GetDeviceState() == kDeviceStateIdle)
                                 Board::GetInstance().GetDisplay()->SetStatus(
                                     app->GetProvisionsIdleStatus());
                         });
                         work.reset();
                         vTaskDelete(nullptr);
                     },
                     "orbit_connect", 8192, work, 3, nullptr) != pdPASS) {
        delete work;
        provisions_network_busy_.store(false);
        // Worker admission failures are not gateway-health evidence. Back off at
        // the cap without advancing the pending-image rollback counter.
        provisions_reconnect_wait_ticks_ =
            provisions::reconnect::WorkerFailureDelayTicks(esp_random());
    }
}
#endif

void Application::HandleProvisionsGatewayMaintenance() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (IsOrbitWifiSetup())
        return;
#endif
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (manual_listening_requested_.load())
        return;
    if (auto recorder = std::atomic_load(&provisions_recorder_)) {
        if (GetDeviceState() == kDeviceStateIdle && !provisions_response_pending_.load() &&
            !timer_player_.Fenced() && !provisions_network_busy_.load() &&
            audio_service_.IsPlaybackIdle() && GetProtocol() &&
            GetProtocol()->IsAudioChannelOpened())
            recorder->RequestReplay();
    }
    if (provisions_network_busy_.load())
        return;
#endif
    const int64_t tts_deadline = provisions_tts_deadline_us_.load();
    if (tts_deadline > 0 && esp_timer_get_time() >= tts_deadline && IsLiteMode()) {
        // Orbit Lite: the gateway never sent `tts stop`. Give the turn up on
        // the face, keep the socket (the gateway may simply be slow).
        ESP_LOGW(TAG, "Orbit Lite TTS turn timed out; back to Ready");
        FinishLiteTurn();
        audio_service_.ResetDecoder();
        RenderLiteFace(provisions::lite::Face::kFailed, {});
        return;
    }
    if (tts_deadline > 0 && esp_timer_get_time() >= tts_deadline) {
        ESP_LOGE(TAG, "Provisions TTS turn timed out");
        InvalidateProvisionsTtsTurn();
        SetProvisionsResponsePending(false);
        aborted_ = true;
        audio_service_.ResetDecoder();
        if (GetProtocol()) {
            GetProtocol()->CloseAudioChannel();
        }
        NoteProvisionsOffline();
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 1;
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Board::GetInstance().GetDisplay()->SetStatus("Unavailable");
        if (GetDeviceState() == kDeviceStateSpeaking) {
            SetDeviceState(kDeviceStateIdle);
        }
        return;
    }

    if (!GetProtocol() || activation_task_handle_ != nullptr ||
        GetDeviceState() != kDeviceStateIdle) {
        return;
    }

    auto websocket = static_cast<WebsocketProtocol*>(GetProtocol().get());
    auto display = Board::GetInstance().GetDisplay();

    if (provisions_response_pending_.load() && IsLiteMode()) {
        // Orbit Lite reply watchdog: no tts/face after `listen stop` for 12 s
        // is a failed turn, not a dead socket. Ready with the failed face.
        provisions_response_ticks_++;
        if (provisions_response_ticks_ >= kProvisionsLiteReplyTimeoutSeconds) {
            ESP_LOGW(TAG, "Orbit Lite gateway gave no reply within %d s",
                     kProvisionsLiteReplyTimeoutSeconds);
            SetProvisionsResponsePending(false);
            RenderLiteFace(provisions::lite::Face::kFailed, {});
        }
    } else if (provisions_response_pending_.load()) {
        provisions_response_ticks_++;
        if (provisions_response_ticks_ >= kProvisionsResponseTimeoutSeconds) {
            ESP_LOGE(TAG, "Provisions gateway response timed out");
            SetProvisionsResponsePending(false);
            InvalidateProvisionsTtsTurn();
            GetProtocol()->CloseAudioChannel();
            NoteProvisionsOffline();
            provisions_reconnect_attempts_ = 0;
            provisions_reconnect_wait_ticks_ = 1;
            Alert("Unavailable", "Request timed out", "cancel", Lang::Sounds::OGG_EXCLAMATION);
            return;
        }
    }

    if (!network_connected_.load()) {
        provisions_heartbeat_ticks_ = 0;
        display->SetStatus("Unavailable");
        return;
    }

    if (websocket->IsGatewayHeartbeatExpired()) {
        ESP_LOGW(TAG, "Provisions gateway heartbeat expired");
        SetProvisionsResponsePending(false);
        InvalidateProvisionsTtsTurn();
        GetProtocol()->CloseAudioChannel();
        NoteProvisionsOffline();
        provisions_heartbeat_ticks_ = 0;
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 1;
        display->SetStatus("Unavailable");
        return;
    }

    if (GetProtocol()->IsAudioChannelOpened()) {
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 0;
        provisions_heartbeat_ticks_++;
        if (provisions_heartbeat_ticks_ >= kProvisionsHeartbeatIntervalSeconds) {
            provisions_heartbeat_ticks_ = 0;
            if (!websocket->SendGatewayHeartbeat()) {
                ESP_LOGW(TAG, "Failed to send Provisions gateway heartbeat");
                SetProvisionsResponsePending(false);
                InvalidateProvisionsTtsTurn();
                GetProtocol()->CloseAudioChannel();
                NoteProvisionsOffline();
                provisions_reconnect_wait_ticks_ = 1;
                display->SetStatus("Unavailable");
            }
        }
        return;
    }

    SetProvisionsResponsePending(false);
    provisions_heartbeat_ticks_ = 0;
    if (provisions_reconnect_attempts_ >= kProvisionsMaximumReconnectAttempts) {
        display->SetStatus("Unavailable");
        if (ota_ && ota_->IsCurrentVersionPendingVerification()) {
            ESP_LOGE(TAG, "Pending firmware failed gateway health; rebooting for rollback");
            esp_restart();
            return;
        }
        // A confirmed image keeps recovering; the same counter remains the
        // pending-image health threshold above.
    }
    if (provisions_reconnect_wait_ticks_ > 0) {
        provisions_reconnect_wait_ticks_--;
        return;
    }

    display->SetStatus("Connecting");
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    ReconnectVoiceGateway();
    return;
#endif
    if (GetProtocol()->OpenAudioChannel()) {
        NoteProvisionsOnline();
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 0;
        provisions_gateway_rejections_ = 0;
        if (ota_) {
            has_server_time_ = ota_->HasServerTime();
            ota_->MarkCurrentVersionValid();
            ota_.reset();
        }
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        display->SetStatus(GetProvisionsIdleStatus());
        return;
    }

    NoteProvisionsOffline();
    provisions_gateway_rejections_ =
        websocket->LastOpenRejected()
            ? provisions::reconnect::SaturatingIncrement(provisions_gateway_rejections_)
            : 0;
    const auto retry = provisions::reconnect::AfterGatewayFailure(
        provisions_reconnect_attempts_, provisions_gateway_rejections_, esp_random());
    provisions_reconnect_attempts_ = retry.attempts;
    provisions_reconnect_wait_ticks_ = retry.wait_ticks;
    display->SetStatus("Unavailable");
}
#endif

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (IsOrbitWifiSetup())
        return;
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (!provisions_physical_press_.Begin()) {
        manual_listening_requested_.store(false, std::memory_order_release);
        return;
    }
    manual_listening_requested_.store(true, std::memory_order_release);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    // ESP_TIMER_TASK owns the physical callback. Only atomic fences and an
    // event bit belong here; recorder, codec, protocol and locks run on main.
    audio_service_.FenceLocalRecording(provisions_physical_press_.id());
#endif
#endif
    xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING);
}

void Application::StopListening() {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    manual_listening_requested_.store(false, std::memory_order_release);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    // Close sample eligibility at the physical edge. Persistence and queue
    // cleanup are deferred without admitting a post-release microphone read.
    audio_service_.ReleaseLocalRecordingFence(provisions_physical_press_.id());
#else
    audio_service_.CloseVoiceUploadGate();
#endif
#endif
    xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING);
}

#if CONFIG_PROVISIONS_LOCAL_CAPTURE
bool Application::BeginLocalRecordingOnMain() {
    std::lock_guard<std::mutex> lock(provisions_recording_control_mutex_);
    const uint32_t press = provisions_physical_press_.id();
    auto recorder = std::atomic_load(&provisions_recorder_);
    // Event bits may coalesce down/up/down while main is busy. Freeze the older
    // admitted capture before considering the current still-held press.
    if (provisions_recording_started_press_ != 0 &&
        (provisions_recording_started_press_ != press || !manual_listening_requested_.load())) {
        audio_service_.StopLocalRecording(provisions_recording_started_press_);
        if (recorder)
            recorder->Release(provisions_recording_started_press_);
        provisions_recording_started_press_ = 0;
    }
    if (!manual_listening_requested_.load())
        return false;
    if (provisions_recording_started_press_ == press)
        return true;
    if (press <= dictation_closed_press_.load())
        return false;
    audio_service_.CancelLocalFeedback();
    if (!IsOrbitService()) {
        if (auto protocol = GetProtocol())
            static_cast<WebsocketProtocol*>(protocol.get())->InterruptStoredRecording();
    }
    uint64_t captured_ms = 0;
    if (has_server_time_) {
        timeval now{};
        if (gettimeofday(&now, nullptr) == 0 && now.tv_sec > 0)
            captured_ms = static_cast<uint64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
    }
    bool began = false;
    const bool dictation = IsOrbitService() || dictation_screen_.load();
    if (dictation) {
        if (IsLiteMode()) {
            // Dictation needs the negotiated full-gateway route; lite never
            // negotiates it. The screen already reads "Dictation needs the
            // full gateway". BeginDictation() is not attempted.
            FenceDictationThrough(press);
            return false;
        }
        if (recorder && recorder->DictationAuthorization() != dictation_authorization_seen_)
            dictation_authorization_seen_ = recorder->DictationAuthorization();
        if (!recorder || !dictation_has_assignment_proof_) {
            FenceDictationThrough(press);
            return false;
        }
        if (!recorder->CanDictate(press, dictation_assignment_proof_, captured_ms)) {
            if (!recorder->DictationPreparing(press))
                FenceDictationThrough(press);
            PlaySound(Lang::Sounds::OGG_POPUP);
            return false;
        }
        began = recorder->BeginDictation(press, captured_ms);
        if (!began)
            return false;
    } else
        began = recorder && recorder->Begin(press, captured_ms);
    if (!began) {
        // The previous clip still owns a buffer and still uploads. Saying the
        // save failed here made a shopping add look rejected.
        if (recorder && recorder->CaptureOpen())
            return false;
        if (provisions_physical_press_.id() == press && manual_listening_requested_.load()) {
            provisions_recording_failed_.store(true);
            Schedule([this, press]() {
                HandleVoiceRecordingResult(provisions::VoiceRecorder::Result::Failed, press);
            });
        }
        return false;
    }
    provisions_recording_started_press_ = press;
    provisions_recording_was_dictation_ = dictation;
    provisions_recording_failed_.store(false);
    provisions_recording_saving_.store(false);
    provisions_recording_local_.store(false);
    // A timer callback may have closed or replaced the press while Begin ran.
    if (manual_listening_requested_.load() && provisions_physical_press_.id() == press)
        audio_service_.StartLocalRecording(press);
    if (!manual_listening_requested_.load() || provisions_physical_press_.id() != press) {
        audio_service_.StopLocalRecording(press);
        recorder->Release(press);
        provisions_recording_started_press_ = 0;
        return false;
    }
    return true;
}

void Application::EndLocalRecordingOnMain() {
    {
        std::lock_guard<std::mutex> lock(provisions_recording_control_mutex_);
        if (manual_listening_requested_.load())
            return;  // An older stop event cannot close the newer still-held press.
        const uint32_t press = provisions_physical_press_.id();
        const uint32_t started = provisions_recording_started_press_;
        if (auto recorder = std::atomic_load(&provisions_recorder_))
            recorder->Release(press);
        audio_service_.StopLocalRecording();
        if (started != 0) {
            if (auto recorder = std::atomic_load(&provisions_recorder_))
                recorder->Release(started);
            provisions_recording_saving_.store(!provisions_recording_failed_.load());
        }
        provisions_recording_started_press_ = 0;
        audio_service_.CloseVoiceUploadGate();
        if (!dictation_screen_.load())
            audio_service_.ResetDecoder();
        audio_service_.ReconcileLocalRecording(press);
    }
    if (dictation_screen_.load()) {
        dictation_review_pending_ = true;
        dictation_review_since_us_ = esp_timer_get_time();
        if (dictation_heard_.empty() && dictation_heard_incoming_.empty())
            Board::GetInstance().GetDisplay()->SetDictationScreen(true, "Saving", "Start");
    }
}

void Application::RetrySavedVoiceRecording() {
    if (manual_listening_requested_.load() || GetDeviceState() != kDeviceStateIdle ||
        provisions_network_busy_.load() || provisions_response_pending_.load())
        return;
    auto display = Board::GetInstance().GetDisplay();
    auto protocol = GetProtocol();
    if (!protocol || !protocol->IsAudioChannelOpened()) {
        provisions_reconnect_attempts_ = 0;
        provisions_reconnect_wait_ticks_ = 0;
        ReconnectVoiceGateway();
        display->SetChatMessage("system", "Connecting. Hold blue again to retry.");
        return;
    }
    auto recorder = std::atomic_load(&provisions_recorder_);
    if (!recorder || !recorder->RequestRetry()) {
        display->SetChatMessage("system", "No saved recording is ready to retry.");
        return;
    }
    display->SetChatMessage("system", "Retry queued. Recording stays saved.");
}
#endif

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!GetProtocol()) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!GetProtocol()->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        InvalidateProvisionsTtsTurn();
#endif
        GetProtocol()->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (mode == kListeningModeManualStop && !manual_listening_requested_.load()) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
#endif

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!GetProtocol()->IsAudioChannelOpened()) {
        if (!GetProtocol()->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            NoteProvisionsOffline();
#endif
            SetDeviceState(kDeviceStateIdle);
            return;
        }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        NoteProvisionsOnline();
#endif
    }

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (mode == kListeningModeManualStop && !manual_listening_requested_.load()) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
#endif

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (IsOrbitWifiSetup())
        return;
    // Physical atomics already revoked old output and closed released input.
    // Perform the heavy work here, outside the button's ESP_TIMER_TASK stack.
    if (!IsOrbitService())
        AbortSpeaking(kAbortReasonNone);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    if (provisions_timer_ringing_) {
        // A physical stop attempt must not record the vibration motor through
        // the microphone. Keep the takeover visible, but silence its output
        // before admitting the first sample and until this turn settles.
        const int64_t now_us = esp_timer_get_time();
        alarm_output_held_ = true;
        alarm_hold_since_us_ = now_us;
        alarm_hold_until_us_ = now_us + 10LL * 1000 * 1000;
        Board::GetInstance().GetDisplay()->PauseTimerAlarmOutput(true);
    }
    if (BeginLocalRecordingOnMain() && manual_listening_requested_.load()) {
        if (GetDeviceState() == kDeviceStateNotifying)
            StopNotification();
        audio_service_.EnableVoiceProcessing(false);
        audio_service_.EnableWakeWordDetection(false);
        listening_mode_ = kListeningModeManualStop;
        SetDeviceState(kDeviceStateListening);
    }
    return;
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (GetDeviceState() == kDeviceStateListening && ProvisionsReplyInterrupted()) {
        audio_service_.EnableVoiceProcessing(false);
        AbortSpeaking(kAbortReasonNone);
        SetDeviceState(kDeviceStateIdle);
    }
    if (provisions_response_pending_.load() || GetDeviceState() == kDeviceStateSpeaking) {
        // The gateway retains any in-flight business receipt. Interrupt its
        // publication and start a new correlated talk turn on the same session.
        AbortSpeaking(kAbortReasonNone);
    }
    if (!manual_listening_requested_.load()) {
        return;
    }
#endif
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!GetProtocol()) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        InvalidateProvisionsTtsTurn();
#endif
        if (!GetProtocol()->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        InvalidateProvisionsTtsTurn();
#endif
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    EndLocalRecordingOnMain();
    if (!manual_listening_requested_.load()) {
        audio_service_.EnableVoiceProcessing(false);
        SetDeviceState(kDeviceStateIdle);
    }
    return;
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    // A newer press supersedes a release queued in the same main-loop batch.
    if (manual_listening_requested_.load()) {
        return;
    }
#endif
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    } else if (state == kDeviceStateConnecting) {
        SetDeviceState(kDeviceStateIdle);
        return;
#endif
    } else if (state == kDeviceStateListening) {
        if (GetProtocol()) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            // Button release is the privacy boundary: stop production and
            // invalidate/drain queued microphone frames before the JSON stop
            // marker can be followed by MAIN_EVENT_SEND_AUDIO in this loop.
            audio_service_.EnableVoiceProcessing(false);
            if (ProvisionsReplyInterrupted() ||
                !GetProtocol()->IsCurrentVoiceTurn(GetProtocol()->voice_turn_id())) {
                SetDeviceState(kDeviceStateIdle);
                return;
            }
            SetProvisionsResponsePending(true);
#endif
            GetProtocol()->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!GetProtocol()) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            GetProtocol()->SetListenShopping(orbit_view_.load() == OrbitView::Shopping);
#endif
            GetProtocol()->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!GetProtocol()->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!GetProtocol()->IsAudioChannelOpened()) {
        if (!GetProtocol()->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        GetProtocol()->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    GetProtocol()->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            if (!dictation_screen_.load() && !IsOrbitShoppingFace() && !IsOrbitNotesFace()) {
#endif
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            display->SetStatus(GetProvisionsIdleStatus());
#else
            display->SetStatus(Lang::Strings::STANDBY);
#endif
            display->ClearChatMessages();    // Clear messages first
            display->SetEmotion("neutral");  // Then set emotion (wechat mode checks child count)
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            }
#endif
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            if (!IsOrbitShoppingFace() && !IsOrbitNotesFace()) {
            display->SetStatus(audio_service_.IsLocalRecordingReady(provisions_physical_press_.id())
                                   ? Lang::Strings::LISTENING
                                   : "Preparing microphone");
            display->SetEmotion("neutral");
            }
#else
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
#endif

            // Make sure the audio processor is running
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
            if (!dictation_screen_.load() && !IsOrbitShoppingFace() && !IsOrbitNotesFace())
#endif
                display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            if (IsLiteMode()) {
                // Orbit Lite: frames that raced ahead of `tts start` were held;
                // now that the decoder is clean they may flow. The pump timer
                // serves the 400 ms start rule and refills the decode queue.
                lite_playback_.Enable();
                PumpLitePlayback();
                StartLitePump();
            }
#endif
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::StartListeningAudio() {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    // Physical callbacks already own the raw local microphone gate. Upload is
    // allowed only after the released recording has a verified flash receipt.
    return;
#endif
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (listening_mode_ == kListeningModeManualStop && !manual_listening_requested_.load()) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
#endif

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    const auto physical_press = provisions_physical_press_.id();
#endif
    // Send the start listening command
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    GetProtocol()->SetListenShopping(orbit_view_.load() == OrbitView::Shopping);
#endif
    GetProtocol()->SendStartListening(listening_mode_);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (!GetProtocol()->IsCurrentVoiceTurn(GetProtocol()->voice_turn_id())) {
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    if (!provisions_physical_press_.IsCurrent(physical_press) ||
        !manual_listening_requested_.load()) {
        AbortSpeaking(kAbortReasonNone);
        SetDeviceState(kDeviceStateIdle);
        return;
    }
    // Keep the captured press identity. A later physical press changes the
    // comparison immediately, even if it arrives during this store.
    provisions_capture_press_.store(physical_press, std::memory_order_release);
#endif
    audio_service_.EnableVoiceProcessing(true);
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (ProvisionsReplyInterrupted() || !manual_listening_requested_.load()) {
        audio_service_.EnableVoiceProcessing(false);
    }
#endif

    ConfigureWakeWordForListening();

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (timer_player_.Fenced() || notification_playback_id_ >= 0x7fffffffu)
        return;
#endif
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    provisions_capture_press_.store(0, std::memory_order_release);
    if (GetProtocol()) {
        GetProtocol()->InvalidateVoiceReply();
    }
    InvalidateProvisionsTtsTurn();
    SetProvisionsResponsePending(false);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
    if (!IsOrbitShoppingFace() && !IsOrbitNotesFace())
#endif
        Board::GetInstance().GetDisplay()->SetStatus("Listening");
    audio_service_.ResetDecoder();
    // Orbit Lite: the press cuts playback now and flushes the jitter buffer;
    // the abort frame below is the fork's existing shape
    // {"session_id":"<hello session_id or empty>","type":"abort"}.
    ResetLitePlayback();
    lite_idle_status_.store(nullptr);
#endif
    aborted_ = true;
    if (auto protocol = GetProtocol()) {
#if CONFIG_PROVISIONS_LOCAL_CAPTURE
        // The in-flight upload observes the physical press fence and sends its
        // own abort. Never compete with its socket write or a handshake.
        if (!static_cast<WebsocketProtocol*>(protocol.get())->IsTransportBusy())
#endif
            protocol->SendAbortSpeaking(reason);
    }
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
    if (GetDeviceState() == kDeviceStateSpeaking) {
        SetDeviceState(kDeviceStateIdle);
    }
#endif
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    // Disconnect the audio channel
    if (GetProtocol() && GetProtocol()->IsAudioChannelOpened()) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        InvalidateProvisionsTtsTurn();
#endif
        GetProtocol()->CloseAudioChannel();
    }
    SetProtocol(nullptr);
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    // Close audio channel if it's open
    if (GetProtocol() && GetProtocol()->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        InvalidateProvisionsTtsTurn();
#endif
        GetProtocol()->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!GetProtocol()) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (GetProtocol()) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
                InvalidateProvisionsTtsTurn();
#endif
                GetProtocol()->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (GetProtocol() && GetProtocol()->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
void Application::RegisterProvisionsTimerSnapshotCallback(
    ProvisionsTimerSnapshotCallback callback) {
    std::lock_guard<std::mutex> lock(provisions_timer_snapshot_callback_mutex_);
    provisions_timer_snapshot_callback_ = std::move(callback);
}

bool Application::HasProvisionsTimerSnapshotConsumer() {
    std::lock_guard<std::mutex> lock(provisions_timer_snapshot_callback_mutex_);
    return static_cast<bool>(provisions_timer_snapshot_callback_);
}
#endif

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (GetProtocol()) {
            GetProtocol()->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (GetProtocol() && GetProtocol()->IsAudioChannelOpened()) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            InvalidateProvisionsTtsTurn();
#endif
            GetProtocol()->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        // Close audio channel if opened
        if (GetProtocol() && GetProtocol()->IsAudioChannelOpened()) {
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
            InvalidateProvisionsTtsTurn();
#endif
            GetProtocol()->CloseAudioChannel();
        }
        // Reset protocol
#if CONFIG_PROVISIONS_GATEWAY_REQUIRED
        InvalidateProvisionsTtsTurn();
#endif
        SetProtocol(nullptr);
    });
}

#if CONFIG_PROVISIONS_LOCAL_CAPTURE
void Application::HandleTimerOutputEnded() {
    if (GetDeviceState() != kDeviceStateNotifying ||
        manual_listening_requested_.load(std::memory_order_acquire) ||
        !audio_service_.IsLocalInputIdle() || !audio_service_.IsPlaybackIdle())
        return;
    if (!SetDeviceState(kDeviceStateIdle))
        return;
    // A physical Talk edge or a new foreground output may have arrived while
    // the state transition was being published. Do not lower its power level.
    if (GetDeviceState() != kDeviceStateIdle ||
        manual_listening_requested_.load(std::memory_order_acquire) ||
        !audio_service_.IsLocalInputIdle() || !audio_service_.IsPlaybackIdle())
        return;
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    // The physical edge runs on ESP_TIMER_TASK and can land after the checks
    // above but before the power write completes. Repair that last-writer race.
    if (GetDeviceState() != kDeviceStateIdle ||
        manual_listening_requested_.load(std::memory_order_acquire) ||
        !audio_service_.IsLocalInputIdle() || !audio_service_.IsPlaybackIdle())
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
}

void Application::InitializeTimers() {
    provisions::timers::Player::Hooks hooks;
    hooks.claim = [this](uint32_t id) { return audio_service_.ClaimTimerOutput(id); };
    hooks.release = [this](uint32_t id) { return audio_service_.ReleaseTimerOutput(id); };
    hooks.cancel = [this]() { audio_service_.ResetDecoder(); };
    hooks.drained = [this]() { return audio_service_.IsPlaybackIdle(); };
    hooks.queue = [this](uint32_t id, uint32_t ordinal, const std::vector<uint8_t>& payload) {
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = 24000;
        packet->frame_duration = 60;
        packet->playback_id = id;
        // Timer output uses this progress field as an exact packet ordinal.
        packet->media_position_ms = ordinal;
        packet->payload = payload;
        return audio_service_.PushPacketToDecodeQueue(std::move(packet), false);
    };
    hooks.send = [this](const std::string& receipt) {
        auto protocol = GetProtocol();
        return protocol &&
               static_cast<WebsocketProtocol*>(protocol.get())->SendTimerReceipt(receipt);
    };
    hooks.wake = [this]() { xEventGroupSetBits(event_group_, MAIN_EVENT_TIMER); };
    hooks.began = [this]() {
        audio_service_.EnableVoiceProcessing(false);
        audio_service_.EnableWakeWordDetection(false);
        SetDeviceState(kDeviceStateNotifying);
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    };
    hooks.ended = [this]() { HandleTimerOutputEnded(); };
    timer_player_.Initialize(std::move(hooks));
}
void Application::ServiceTimers() {
    const auto protocol = GetProtocol();
    const bool negotiated =
        protocol && static_cast<WebsocketProtocol*>(protocol.get())->TimersNegotiated();
    const auto session = protocol ? protocol->session_id() : std::string{};
    const bool ready = GetDeviceState() == kDeviceStateIdle &&
                       !manual_listening_requested_.load() &&
                       !provisions_response_pending_.load() && !provisions_network_busy_.load() &&
                       !provisions_recording_saving_.load() && !notify_player_.IsBusy() &&
                       audio_service_.IsLocalInputIdle() && audio_service_.IsPlaybackIdle();
    timer_player_.Service(session, negotiated, ready, provisions_physical_press_.id(),
                          esp_timer_get_time());
    timer_dismissals_.Service(session, negotiated, esp_timer_get_time(),
                              [&protocol](const std::string& frame) {
                                  return protocol && static_cast<WebsocketProtocol*>(protocol.get())
                                                         ->SendTimerReceipt(frame);
                              });
    timeval now{};
    if (has_server_time_.load())
        gettimeofday(&now, nullptr);
    auto snapshot = timer_player_.GetSnapshot();
    // A timer the chef dismissed stays off the dial and takeover until the
    // gateway's snapshot drops it or raises its revision.
    timer_dismissals_.Filter(snapshot);
    const int64_t trusted_now_ms = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
    Board::GetInstance().GetDisplay()->SetTimerText(
        negotiated && snapshot.session_id == session
            ? provisions::timers::DisplayText(snapshot, trusted_now_ms)
            : "");
    // The crest dial listens to the same consumer as the phone-style
    // timer_snapshot frame. While timers are negotiated the player-derived
    // update is the dial's only source (see the timer_snapshot gate); the link
    // repaints only when the timer set actually changed.
    bool ringing = false;
    for (const auto& timer : snapshot.timers) {
        if (timer.deadline_ms > 0 && trusted_now_ms > 0 && timer.deadline_ms <= trusted_now_ms) {
            ringing = true;
            break;
        }
    }
    provisions_timer_ringing_ = ringing && negotiated && snapshot.session_id == session;
    // The alarm player owns the speaker for the whole ring, so the player's own
    // readiness (which requires idle playback) would never let a listening
    // window open. Listening needs the mic and the radio, not the speaker.
    const bool listen_ready =
        GetDeviceState() == kDeviceStateIdle && !manual_listening_requested_.load() &&
        !provisions_response_pending_.load() && !provisions_network_busy_.load() &&
        !provisions_recording_saving_.load() && audio_service_.IsLocalInputIdle();
    ServiceAlarmListening(ringing && negotiated && snapshot.session_id == session, listen_ready,
                          esp_timer_get_time());
    ProvisionsTimerSnapshot::Update update;
    if (timer_dial_link_.Reconcile(snapshot, session, negotiated, trusted_now_ms, update))
        Schedule([this, update = std::move(update)]() {
            ProvisionsTimerSnapshotCallback callback;
            {
                std::lock_guard<std::mutex> lock(provisions_timer_snapshot_callback_mutex_);
                callback = provisions_timer_snapshot_callback_;
            }
            if (callback)
                callback(update);
        });
}

// Hands-free stop. While a timer rings, open a short listening window so the
// chef can say "stop" without touching the ring: six windows of 3 s, six
// seconds apart, then silence — a ring that listens for the whole alarm would
// hold the radio at full clock and fill the capture slots with kitchen noise.
// The first window waits for the local chime and spoken timer name; otherwise
// StartListening aborts that announcement before its first audio packet arrives.
// The motor is quiet for the duration; a press still works throughout.
void Application::ServiceAlarmListening(bool ringing, bool ready, int64_t now_us) {
    constexpr int64_t kWindowUs = 3LL * 1000 * 1000;
    constexpr int64_t kSpacingUs = 6LL * 1000 * 1000;
    constexpr int64_t kAnnouncementGraceUs = 4LL * 1000 * 1000;
    constexpr int kMaxWindows = 6;
    // After the window closes the ring stays quiet while the stop is heard and
    // settled: on 13 Sept that took 5.4 s, and resuming after the 3 s window
    // had it buzzing again before the settle arrived, so the chef reached for
    // the button. Resume once the turn has gone quiet, the timer stops ringing,
    // or ten seconds pass - whichever is first.
    constexpr int64_t kHoldMaxUs = 10LL * 1000 * 1000;
    constexpr int64_t kHoldMinUs = 1500LL * 1000;
    auto* display = Board::GetInstance().GetDisplay();
    if (alarm_output_held_) {
        const bool turn_quiet = !provisions_recording_saving_.load() &&
                                !provisions_network_busy_.load() &&
                                !provisions_response_pending_.load() &&
                                !manual_listening_requested_.load();
        if (!ringing || now_us >= alarm_hold_until_us_ ||
            (now_us >= alarm_hold_since_us_ + kHoldMinUs && turn_quiet)) {
            alarm_output_held_ = false;
            display->PauseTimerAlarmOutput(false);
            // The ring resumes here, on phase 0 (motor). Count the spacing to
            // the next window from this resume: measured from the window that
            // opened, a hold of six seconds or more had already used it up, so
            // the next window opened in this same pass and the chime - phase 1,
            // one second after resume - never got a beat. Motor blip, no sound.
            if (ringing && alarm_listen_next_us_ < now_us + kSpacingUs)
                alarm_listen_next_us_ = now_us + kSpacingUs;
        }
    }
    const uint32_t open_press = alarm_listen_open_press_.load();
    if (open_press != 0 && (now_us >= alarm_listen_close_us_ || !ringing ||
                            provisions_physical_press_.id() != open_press)) {
        // Only the window closes here. The press stays tagged as an alarm stop
        // until the ring falls silent: the capture is uploaded after the window
        // has gone, and an untagged capture is refused while a timer rings.
        alarm_listen_open_press_.store(0);
        alarm_listen_close_us_ = 0;
        if (ringing) {
            // Hold the output: the capture is still on its way to be heard.
            alarm_output_held_ = true;
            alarm_hold_since_us_ = now_us;
            alarm_hold_until_us_ = now_us + kHoldMaxUs;
        } else {
            display->PauseTimerAlarmOutput(false);
        }
        if (manual_listening_requested_.load() && provisions_physical_press_.id() == open_press)
            StopListening();
        return;
    }
    if (!ringing) {
        alarm_listen_attempts_ = 0;
        alarm_listen_next_us_ = 0;
        alarm_listen_blocked_logged_ = false;
        // alarm_listen_press_ deliberately stays set: the window's capture is
        // still on its way up after a tap or button dismissal, and untagged it
        // becomes an ordinary question the gateway answers with "I didn't
        // catch that". The next window or a fresh talk press replaces it.
        return;
    }
    if (alarm_listen_attempts_ == 0 && alarm_listen_next_us_ == 0) {
        alarm_listen_next_us_ = now_us + kAnnouncementGraceUs;
        return;
    }
    if (open_press != 0 || alarm_output_held_ || alarm_listen_attempts_ >= kMaxWindows)
        return;
    if (alarm_listen_next_us_ != 0 && now_us < alarm_listen_next_us_)
        return;
    // Never open a window over the spoken timer name or a chime beat:
    // PauseTimerAlarmOutput(true) cancels the clip and StartListening clears
    // the output queue, so the ring would click and fall silent. The chime is
    // 0.9 s of every 2 s beat; the next pass finds the speaker idle.
    if (!audio_service_.IsPlaybackIdle())
        return;
    const auto protocol = GetProtocol();
    const bool connected = protocol && protocol->IsAudioChannelOpened();
    const bool clocked = has_server_time_.load();
    if (!ready || !connected || !clocked || manual_listening_requested_.load()) {
        // Say once per ring why no window opened; a silent no-op is impossible
        // to diagnose from the bench.
        if (!alarm_listen_blocked_logged_) {
            alarm_listen_blocked_logged_ = true;
            ESP_LOGI(TAG,
                     "alarm listening held off state=%d ready=%d connected=%d clock=%d "
                     "manual=%d pending=%d busy=%d saving=%d input_idle=%d",
                     static_cast<int>(GetDeviceState()), ready, connected, clocked,
                     manual_listening_requested_.load(), provisions_response_pending_.load(),
                     provisions_network_busy_.load(), provisions_recording_saving_.load(),
                     audio_service_.IsLocalInputIdle());
        }
        return;
    }
    display->PauseTimerAlarmOutput(true);
    StartListening();
    const uint32_t press = provisions_physical_press_.id();
    if (press == 0 || !manual_listening_requested_.load()) {
        display->PauseTimerAlarmOutput(false);
        return;
    }
    alarm_listen_press_.store(press);
    alarm_listen_open_press_.store(press);
    alarm_listen_close_us_ = now_us + kWindowUs;
    alarm_listen_next_us_ = now_us + kWindowUs + kSpacingUs;
    ++alarm_listen_attempts_;
    ESP_LOGI(TAG, "alarm listening window %d/%d press=%u", alarm_listen_attempts_, kMaxWindows,
             static_cast<unsigned>(press));
}

void Application::AbortAlarmListening() {
    // The chef already acked with blue. Close the automatic window so the
    // next clip is not kitchen noise spoken back as "I didn't catch that".
    constexpr int kMaxWindows = 6;
    alarm_listen_attempts_ = kMaxWindows;
    alarm_listen_next_us_ = 0;
    alarm_listen_close_us_ = 0;
    alarm_listen_open_press_.store(0);
    if (manual_listening_requested_.load())
        StopListening();
}

void Application::NoteTalkPressDown(int64_t now_us) {
    if (auto recorder = std::atomic_load(&provisions_recorder_))
        recorder->NotePhysicalPress(now_us);
}

void Application::DismissDueTimers() {
    // The takeover has already cleared locally; this only reports the gesture.
    // Without negotiated ring timers and a current session it does nothing.
    const auto protocol = GetProtocol();
    const bool negotiated =
        protocol && static_cast<WebsocketProtocol*>(protocol.get())->TimersNegotiated();
    const auto session = protocol ? protocol->session_id() : std::string{};
    timeval now{};
    if (has_server_time_.load())
        gettimeofday(&now, nullptr);
    const int64_t trusted_now_ms = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_usec / 1000;
    const size_t count = timer_dismissals_.Dismiss(
        timer_player_.GetSnapshot(), session, negotiated, trusted_now_ms, esp_timer_get_time(),
        []() {
            std::array<uint8_t, 16> bytes{};
            esp_fill_random(bytes.data(), bytes.size());
            return provisions::timers::Dismissals::FormatUuidV4(bytes);
        });
    ESP_LOGI(TAG, "Timer dismiss gesture: %u due timer(s) reported", static_cast<unsigned>(count));
    if (count > 0)
        ServiceTimers();
    // The takeover only covered the face underneath it. Uncovering a status
    // frozen before the alarm (a lost stop frame, or a fault since cleared)
    // left the ring on "Please try again" after every dismissal, so the
    // resting face is recomputed and repainted here instead of revealed.
    if (GetDeviceState() == kDeviceStateIdle)
        Board::GetInstance().GetDisplay()->SetStatus(GetProvisionsIdleStatus());
}
#else
void Application::NoteTalkPressDown(int64_t) {}
void Application::DismissDueTimers() {}
void Application::AbortAlarmListening() {}
#endif
