"""Run the actual mode/review controller across a same-binding Service return.

The transport supplies authenticated state and session changes; the native test
executes production methods and the real review/parser model with sanitizers.
"""
import unittest

from test_orbit_service_connection import native, service_program
from test_provisions_audio_boundaries import ROOT, method


def return_program(scenario, hello=False):
    program = service_program("", frame=True)

    def extend(old, new):
        nonlocal program
        assert program.count(old) == 1, old
        program = program.replace(old, new)

    extend("bool IsOrbitService(){return true;}bool IsOrbitWifiSetup(){return false;}",
           "bool IsOrbitService(){return orbit_service_mode_;}bool IsOrbitWifiSetup(){return wifi;}")
    extend("struct Application {", r'''
constexpr int kDeviceStateIdle=1,kDeviceStateStarting=2;
std::string shown_qr;
void ProvisionsHideOrbitWifiSetup(){}
void ProvisionsShowOrbitServicePair(const std::string& value){shown_qr=value;}
struct Settings{static inline int role=1;Settings(const char*,bool){}
    void SetInt(const char*,int value){role=value;}};
struct Display{std::string notification;void ShowNotification(const char* value){notification=value;}};
struct Board{Display display;static Board& GetInstance(){static Board value;return value;}
    Display* GetDisplay(){return &display;}};
struct Application {
    std::atomic<bool> orbit_service_mode_{true},provisions_response_pending_{false},provisions_recording_saving_{false},dictation_screen_{false};
    bool wifi=false,provisions_timer_ringing_=false,orbit_mode_switch_pending_=false;
    std::string orbit_mode_switch_session_,orbit_service_table_;
    unsigned orbit_menu_index_=0;int state=kDeviceStateIdle;
    int GetDeviceState(){return state;}
    void PaintOrbitView(){}
    void LeaveDictationScreenOnMain(){}
    void EndLocalRecordingOnMain(){}
    void StopListening(){manual_listening_requested_=false;}
    bool CanSelectOrbitMode();void SelectOrbitService();
    void OrbitServiceFrame(const std::string&,const std::string& detail="");
''')
    extend("bool opened=true;VoiceId approved=binding;",
           "bool opened=true,full_context=true;unsigned chef_requests=0,closes=0;VoiceId approved=binding;")
    extend("bool GetServiceReviewBinding(VoiceId& out){out=approved;return opened;}",
           "bool GetServiceReviewBinding(VoiceId& out){out=approved;return opened&&full_context;}")
    extend("bool DictationNegotiated(){return opened;}",
           "bool DictationNegotiated(){return opened&&full_context;}")
    extend("out.conversation_id=approved;return true;", "out.conversation_id=approved;return opened&&full_context;")
    extend("bool IsAudioChannelOpened(){return opened;}", r'''
    bool IsAudioChannelOpened(){return opened;}
    bool RequestChefMode(){++chef_requests;return opened;}
    void CloseAudioChannel(){opened=false;++closes;}
    void InterruptStoredRecording(){}
''')
    extend("unsigned starts=0,replays=0,pending_count=0;bool busy=false;",
           "unsigned starts=0,replays=0,pending_count=0;bool busy=false,capture=false,faulted=false,discard=false;")
    extend("bool DictationFaulted(){return false;}", "bool DictationFaulted(){return faulted;}")
    extend("bool DictationDiscardPending(){return false;}", r'''
    bool DictationDiscardPending(){return discard;}bool CaptureOpen(){return capture;}
    bool RequestDiscardedDictation(const VoiceId&){return false;}
''')
    extend("struct Audio {bool IsLocalInputIdle(){return true;}",
           "struct Audio {bool input_idle=true,playback_idle=true;bool IsPlaybackIdle(){return playback_idle;}bool IsLocalInputIdle(){return input_idle;}")
    production = "\n".join(method("main/provisions_service_application.cc", signature) for signature in (
        "bool Application::CanSelectOrbitMode()", "void Application::SelectOrbitService()",
        "void Application::OrbitServiceFrame("))
    if hello:
        program = r'''
#define CONFIG_PROVISIONS_LOCAL_CAPTURE 1
#define CONFIG_PROVISIONS_GATEWAY_REQUIRED 1
#define ESP_LOGE(...) ((void)0)
#include <mutex>
''' + program
        extend("struct WebsocketProtocol {", r'''
namespace ProvisionsEndpointPolicy{
bool IsCanonicalUuid(const char* value){VoiceId parsed;return ParseVoiceId(value,parsed);}}
constexpr int WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT=1;
void xEventGroupSetBits(int,int){}
struct WebsocketProtocol {
    std::atomic<bool> gateway_authenticated_{false},gateway_hello_pending_{true},capture_enabled_{false},
        dictation_enabled_{false},service_review_enabled_{false},timers_enabled_{false};
    std::atomic<int64_t> last_gateway_activity_us_{0};
    std::mutex capture_context_mutex_;VoiceContext capture_context_;VoiceId service_review_binding_{};
    int event_group_handle_=0,server_sample_rate_=0,server_frame_duration_=0;std::string error;
    void ParseServerHello(const cJSON*);
    void SetSessionId(const char* value){sid=value;}
    bool ParseLiteServerHello(const cJSON*){return false;}
    void RejectServerHello(const char* value){error=value;opened=false;gateway_authenticated_=false;}
''')
        extend("bool GetServiceReviewBinding(VoiceId& out){out=approved;return opened&&full_context;}",
               "bool GetServiceReviewBinding(VoiceId& out){out=service_review_enabled_?service_review_binding_:approved;return opened&&(full_context||service_review_enabled_);}")
        extend("bool DictationNegotiated(){return opened&&full_context;}",
               "bool DictationNegotiated(){return opened&&(full_context||dictation_enabled_);}")
        extend("out.conversation_id=approved;return opened&&full_context;",
               "out=capture_enabled_?capture_context_:VoiceContext{};if(!capture_enabled_)out.conversation_id=approved;return opened&&(full_context||capture_enabled_);")
        extend("struct Application {", r'''
struct Application {
    static inline Application* current=nullptr;Application(){current=this;}
    static Application& GetInstance(){return *current;}
''')
        production += "\n" + method("main/protocols/websocket_protocol.cc", "void WebsocketProtocol::ParseServerHello(")
    return program + production + r'''
void reviewed(Application& app){
    auto& r=app.provisions_recorder_->record;
    r.id=recording;r.conversation_id=binding;r.state=provisions::dictation::State::Reviewed;
    r.revision=9;r.count=r.frozen_count=1;r.segments[0].terminal=true;r.segments[0].request_id=segment;
}
void enter_chef(Application& app){
    assert(app.CanSelectOrbitMode());app.SelectOrbitService();
    assert(app.IsOrbitService()&&app.orbit_mode_switch_pending_&&app.protocol->chef_requests==1);
    app.OrbitServiceFrame("chef");app.Drain();
    assert(!app.IsOrbitService()&&!app.orbit_service_ready_&&Settings::role==0);
}
void enter_service(Application& app,bool ready=true){
    app.SelectOrbitService();assert(app.IsOrbitService()&&!app.orbit_service_ready_&&Settings::role==1);
    app.protocol->sid="resumed-service-session";app.protocol->opened=true;app.protocol->full_context=ready;
    if(ready){app.OrbitServiceFrame("ready");app.Drain();}
}
''' + scenario


class ServiceReturnTests(unittest.TestCase):
    def test_actual_gateway_ready_hello_restores_original_binding_and_capture(self):
        fixture = ROOT / "scripts/tests/fixtures/orbit_service_return_ready.json"
        native(return_program(r'''
int main(int argc,char** argv){
    assert(argc==2);std::ifstream file(argv[1]);assert(file);std::stringstream data;data<<file.rdbuf();
    auto hello=parse(data.str());const auto original=id("11111111-1111-4111-8111-111111111111");
    Application app;reviewed(app);app.provisions_recorder_->record.conversation_id=original;app.protocol->approved=original;
    enter_chef(app);enter_service(app,false);app.protocol->ParseServerHello(hello.get());app.Drain();
    assert(app.protocol->error.empty()&&app.protocol->gateway_authenticated_&&app.orbit_service_ready_&&!app.orbit_service_recovery_);
    assert(app.protocol->sid=="9632d314-f623-4cb3-bd4e-896ac1f22acd"&&app.protocol->sid!=session);
    VoiceId reviewed_binding;VoiceContext capture;
    assert(app.protocol->GetServiceReviewBinding(reviewed_binding)&&reviewed_binding==original);
    assert(app.protocol->GetCaptureContext(capture)&&capture.conversation_id==original);
    app.TickOrbitService();assert(display_status=="Tap yellow to record"&&app.protocol->sent.empty());
    app.OrbitServiceTap();app.Drain();assert(app.provisions_recorder_->starts==1&&app.orbit_service_recording_);
    assert(app.orbit_service_review_dismissed_==VoiceId{}&&app.provisions_recorder_->record.conversation_id==original);
    // A mismatched full handshake never grants capture authority.
    Application mismatch;auto bad=parse(data.str());auto context=cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(bad.get(),"provisions"),"capture_context");
    replace(context,"conversation_id","\"77777777-8888-4999-8aaa-bbbbbbbbbbbb\"");mismatch.protocol->ParseServerHello(bad.get());
    assert(!mismatch.protocol->gateway_authenticated_&&!mismatch.protocol->opened&&mismatch.protocol->error=="Mismatched Dojo shift context");
}
''', hello=True), model=True, arguments=[fixture])

    def test_completed_record_return_stays_ready_without_reopening_old_review(self):
        native(return_program(r'''
int main(){
    Application app;reviewed(app);enter_chef(app);enter_service(app);
    for(unsigned tick=0;tick<90;++tick){now_us+=1000000;app.TickOrbitService();}
    assert(app.protocol->sent.empty());
    assert(app.orbit_service_review_.stage()==Stage::None);
    assert(display_status=="Tap yellow to record"&&display_phase==ProvisionsServicePhase::Ready);
    const auto& r=app.provisions_recorder_->record;
    assert(r.id==recording&&r.conversation_id==binding&&r.revision==9&&r.count==1&&r.frozen_count==1);
    assert(r.state==provisions::dictation::State::Reviewed&&r.pending==provisions::dictation::Action::None);
    assert(r.segments[0].terminal&&r.segments[0].request_id==segment&&app.provisions_recorder_->starts==0);
}
'''), model=True)

    def test_late_review_cannot_replace_return_and_new_capture_clears_dismissal(self):
        native(return_program(r'''
int main(){
    Application app;reviewed(app);
    auto old=parse(fixture());app.OrbitServiceReviewFrame(old.get(),session);
    auto held=std::move(app.jobs);app.jobs.clear();
    enter_chef(app);enter_service(app);
    for(auto& job:held)job();
    auto late=parse(fixture());replace(late.get(),"session_id","\"resumed-service-session\"");
    app.OrbitServiceReviewFrame(late.get(),app.protocol->sid);app.Drain();app.TickOrbitService();
    assert(app.orbit_service_review_.stage()==Stage::None&&app.protocol->sent.empty());
    app.OrbitServiceTap();app.Drain();
    assert(app.orbit_service_recording_&&app.provisions_recorder_->starts==1);
    assert(app.orbit_service_review_dismissed_==VoiceId{});
    // The server's new Start identity makes old-record replies inapplicable.
    app.provisions_recorder_->record.id=other;app.provisions_recorder_->record.state=provisions::dictation::State::Open;
    app.OrbitServiceReviewFrame(late.get(),app.protocol->sid);app.Drain();
    assert(app.orbit_service_review_.stage()==Stage::None);
    app.orbit_service_recording_=false;app.provisions_recorder_->record.state=provisions::dictation::State::Reviewed;
    replace(late.get(),"recording_id","\"77777777-8888-4999-8aaa-bbbbbbbbbbbb\"");
    app.OrbitServiceReviewFrame(late.get(),app.protocol->sid);app.Drain();
    assert(app.orbit_service_review_.stage()==Stage::Preview&&app.orbit_service_review_.target()==0);
}
'''), model=True)

    def test_dismissed_completed_record_keeps_ready_caption(self):
        native(return_program(r'''
int main(){
    Application app;reviewed(app);app.orbit_service_review_dismissed_=recording;
    app.OrbitServiceFrame("ready");app.Drain();app.TickOrbitService();
    assert(display_status=="Tap yellow to record"&&app.protocol->sent.empty());
}
'''), model=True)

    def test_switch_still_refuses_open_unsynced_pending_or_faulted_capture(self):
        native(return_program(r'''
int main(){
    for(unsigned guard=0;guard<12;++guard){
        Application app;reviewed(app);auto& r=*app.provisions_recorder_;
        switch(guard){
            case 0:r.record.state=provisions::dictation::State::Open;break;
            case 1:r.record.state=provisions::dictation::State::Stopped;break;
            case 2:r.pending_count=1;break;case 3:r.busy=true;break;case 4:r.capture=true;break;
            case 5:r.faulted=true;break;case 6:r.discard=true;break;
            case 7:r.record.pending=provisions::dictation::Action::Start;break;
            case 8:app.provisions_network_busy_=true;break;
            case 9:app.provisions_response_pending_=true;break;
            case 10:app.provisions_recording_saving_=true;break;
            case 11:app.manual_listening_requested_=true;break;
        }
        assert(!app.CanSelectOrbitMode());app.SelectOrbitService();
        assert(app.IsOrbitService()&&app.protocol->chef_requests==0&&app.orbit_service_review_dismissed_==VoiceId{});
    }
}
'''), model=True)

    def test_ineligible_return_keeps_qr_and_recovery_cannot_start_capture(self):
        native(return_program(r'''
int main(){
    Application app;reviewed(app);enter_chef(app);enter_service(app,false);
    const std::string code(43,'a');app.OrbitServiceFrame("pairing",code);app.Drain();
    assert(!app.orbit_service_ready_&&app.orbit_service_code_==code&&shown_qr=="dojo-orbit://pair?code="+code);
    app.OrbitServiceTap();app.Drain();assert(app.provisions_recorder_->starts==0&&!app.orbit_service_recording_);
    app.protocol->full_context=true;app.OrbitServiceFrame("recovery");app.Drain();
    app.OrbitServiceTap();app.Drain();assert(app.provisions_recorder_->starts==0&&!app.orbit_service_recording_);
    assert(app.orbit_service_recovery_&&app.provisions_recorder_->record.id==recording);
}
'''), model=True)

    def test_chef_ack_does_not_dismiss_an_incomplete_record(self):
        native(return_program(r'''
int main(){
    for(auto state:{provisions::dictation::State::Empty,provisions::dictation::State::Open,provisions::dictation::State::Stopped}){
        Application app;reviewed(app);app.provisions_recorder_->record.state=state;
        app.OrbitServiceFrame("chef");app.Drain();
        assert(app.orbit_service_review_dismissed_==VoiceId{});
        assert(app.provisions_recorder_->record.id==recording&&app.provisions_recorder_->record.state==state);
    }
    Application pending;reviewed(pending);pending.provisions_recorder_->record.pending=provisions::dictation::Action::Receipt;
    pending.OrbitServiceFrame("chef");pending.Drain();assert(pending.orbit_service_review_dismissed_==VoiceId{});
}
'''), model=True)


if __name__ == "__main__":
    unittest.main()
