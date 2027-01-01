"""Exercise motor ownership where current-main and reviewed Service paths meet."""
import unittest

from test_provisions_offline_buzz import BOARD, ROOT, method, run_cpp


class ReturnIntegrationTests(unittest.TestCase):
    def test_capture_and_offline_haptic_callbacks_preserve_each_current_owner(self):
        source = BOARD.read_text()
        methods = "\n".join(method(source, signature).replace(" override", "") for signature in (
            "void InitializeCaptureHapticTimer()", "void EndHapticPulse()",
            "bool PulseHaptic(uint32_t duration_ms)", "void PulseLocalCaptureHaptic(uint32_t duration_ms)"))
        run_cpp(r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <vector>
#include "provisions_local_capture_feedback.h"
#define ESP_LOGE(...) ((void)0)
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 1
#define ESP_TIMER_TASK 0
#define M5IOE1_OK 0
#define IOE_PIN_MOTOR 9
#define HIGH 1
#define LOW 0
#define ESP_ERROR_CHECK(v) assert((v)==ESP_OK)
using esp_err_t=int;using m5ioe1_err_t=int;using esp_timer_handle_t=int*;
int64_t now=1000000;int64_t esp_timer_get_time(){return now;}
int timer_slot=1,start_result=ESP_OK,write_result=0;
struct esp_timer_create_args_t{void(*callback)(void*);void* arg;int dispatch_method;const char* name;bool skip_unhandled_events;};
esp_timer_create_args_t timer_args{};
int esp_timer_create(const esp_timer_create_args_t* args,esp_timer_handle_t* out){timer_args=*args;*out=&timer_slot;return ESP_OK;}
int esp_timer_stop(esp_timer_handle_t){return ESP_OK;}
int esp_timer_start_once(esp_timer_handle_t,uint64_t){return start_result;}
struct Application{static Application& GetInstance(){static Application a;return a;}
    void Schedule(std::function<void()> fn){fn();}};
struct Display{bool alarm=false;bool HasTimerAlarm(){return alarm;}};
struct Ioe{std::vector<int> writes;void digitalWrite(int,int value){writes.push_back(value);}
    void digitalWriteWithRes(int,int value,int* error){*error=write_result;writes.push_back(value);}};
struct M5StackStopwatchBoard{
    Ioe ioe_;Display display;Display* display_=&display;
    esp_timer_handle_t haptic_timer_=&timer_slot,capture_haptic_timer_=nullptr;
    std::atomic<bool> motor_alarm_active_{false},haptic_pulse_active_{false};
    provisions::LocalCapturePulse capture_haptic_pulse_;
    void ResetDisplayIdleTimer(){}
    __METHODS__
};
int main(){
    // A queued OFFLINE release cannot lower the motor after capture has taken it.
    M5StackStopwatchBoard capture;capture.InitializeCaptureHapticTimer();
    assert(capture.PulseHaptic(120));now+=100000;capture.PulseLocalCaptureHaptic(100);
    now+=20000;capture.EndHapticPulse();assert(capture.ioe_.writes.back()==HIGH);
    // A capture release likewise preserves an already-running OFFLINE owner.
    M5StackStopwatchBoard offline;offline.InitializeCaptureHapticTimer();offline.PulseLocalCaptureHaptic(100);
    offline.haptic_pulse_active_=true;now+=100000;timer_args.callback(timer_args.arg);
    assert(offline.ioe_.writes.back()==HIGH);
    // A new lower-priority OFFLINE cue yields while a capture cue is active.
    M5StackStopwatchBoard active;active.InitializeCaptureHapticTimer();active.PulseLocalCaptureHaptic(100);
    const auto before=active.ioe_.writes.size();assert(active.PulseHaptic(120));
    assert(active.ioe_.writes.size()==before&&!active.haptic_pulse_active_.load());
    // Failed capture-cue admission cannot release another current owner.
    for(int failure:{1,2}){
        M5StackStopwatchBoard error;error.InitializeCaptureHapticTimer();
        error.haptic_pulse_active_=true;error.ioe_.digitalWrite(IOE_PIN_MOTOR,HIGH);
        start_result=failure==1?2:ESP_OK;write_result=failure==2?7:0;
        error.PulseLocalCaptureHaptic(100);
        assert(error.capture_haptic_pulse_.deadline()==0);
        assert(error.ioe_.writes.back()==HIGH&&error.haptic_pulse_active_.load());
        start_result=ESP_OK;write_result=0;
    }
}
'''.replace("__METHODS__", methods))

    def test_lite_without_local_capture_ignores_capture_receipts_and_keeps_voice(self):
        handler = method((ROOT / "main/application.cc").read_text(),
                         "void Application::HandleLiteGatewayFrame(")
        run_cpp(r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include "provisions_lite_face.h"
#include "provisions_tts_text.h"
#define CONFIG_PROVISIONS_LOCAL_CAPTURE 0
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGD(...) ((void)0)
struct cJSON{const char* valuestring;};
cJSON* cJSON_GetObjectItem(const cJSON* item,const char* key){return strcmp(key,"state")==0?const_cast<cJSON*>(item):nullptr;}
cJSON* cJSON_GetObjectItemCaseSensitive(const cJSON* item,const char* key){return cJSON_GetObjectItem(item,key);}
bool cJSON_IsString(const cJSON* item){return item!=nullptr;}
namespace provisions{struct VoiceCaptureReceipt{};
bool ParseLiteCaptureConsumed(const cJSON*,const std::string&,VoiceCaptureReceipt&){return false;}}
int64_t esp_timer_get_time(){return 1000000;}
constexpr int64_t kProvisionsTtsTimeoutUs=35000000;
constexpr int kDeviceStateIdle=1,kDeviceStateSpeaking=2;
enum class PowerSaveLevel{PERFORMANCE};
struct Display{void SetChatMessage(const char*,const char*){}};
struct Board{Display display;static Board& GetInstance(){static Board b;return b;}
 Display* GetDisplay(){return &display;}void SetPowerSaveLevel(PowerSaveLevel){}};
struct Proto{std::string session_id(){return "synthetic";}};
struct Application{
 std::atomic<bool> manual_listening_requested_{false};std::atomic<int64_t> provisions_tts_deadline_us_{0};
 std::atomic<const char*> lite_idle_status_{nullptr};bool aborted_=false;int state=kDeviceStateIdle,scheduled=0,finished=0;
 struct Playback{bool Stop(){return true;}}lite_playback_;
 struct Audio{bool IsPlaybackIdle(){return true;}}audio_service_;
 auto GetProtocol(){return std::make_shared<Proto>();}
 bool IsLiteMode(){return true;}int GetDeviceState(){return state;}void SetDeviceState(int value){state=value;}
 void Schedule(std::function<void()> fn){++scheduled;fn();}void SetProvisionsResponsePending(bool){}
 void ResetLitePlayback(){}void PumpLitePlayback(){}void FinishLiteTurn(){++finished;state=kDeviceStateIdle;}
 void RenderLiteFace(provisions::lite::Face,const std::string&){}
 void HandleLiteGatewayFrame(const cJSON*,const char*);
};
__HANDLER__
int main(){
 Application app;cJSON receipt{"capture_consumed"};app.HandleLiteGatewayFrame(&receipt,"provisions");
 assert(app.scheduled==0&&app.finished==0);
 cJSON start{"start"};app.HandleLiteGatewayFrame(&start,"tts");
 assert(app.state==kDeviceStateSpeaking&&app.provisions_tts_deadline_us_==36000000);
 cJSON stop{"stop"};app.HandleLiteGatewayFrame(&stop,"tts");assert(app.finished==1&&app.state==kDeviceStateIdle);
}
'''.replace("__HANDLER__", handler))
