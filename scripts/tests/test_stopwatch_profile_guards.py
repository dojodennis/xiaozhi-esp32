"""Compile the actual plain Stopwatch profile without Provisions UI types."""
import unittest

from test_provisions_audio_boundaries import ROOT, method, run_cpp


class StopwatchProfileGuards(unittest.TestCase):
    def test_plain_profile_compiles_without_orbit_ui_and_keeps_buttons(self):
        path = "main/boards/m5stack/stopwatch/m5stack_stopwatch.cc"
        source = (ROOT / path).read_text()
        fields = source.split("    Button button2_;", 1)[1].split(
            "    RoundLcdDisplay* display_;", 1)[0]
        display_init = method(path, "    void InitializeDisplay()")
        start = source.index(display_init) + len(display_init)
        helpers = source[start:source.index("    void InitializeButtons()", start)]
        wrappers = source.rsplit("\n};", 1)[1].split("DECLARE_BOARD(", 1)[0]
        buttons = method(path, "    void InitializeButtons()")
        # No ButtonChord namespace or Orbit UI methods are provided: those
        # declarations and helpers must genuinely disappear in this profile.
        program = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#define CONFIG_PROVISIONS_GATEWAY_REQUIRED 0
#define CONFIG_PROVISIONS_LOCAL_CAPTURE 0
using esp_timer_handle_t=void*;
enum State { kDeviceStateStarting, kDeviceStateIdle };
struct Application {
 State state=kDeviceStateStarting;int toggles=0;
 static Application& GetInstance(){static Application value;return value;}
 State GetDeviceState()const{return state;}
 void ToggleChatState(){++toggles;}
};
struct WifiManager {
 bool connected=false;
 static WifiManager& GetInstance(){static WifiManager value;return value;}
 bool IsConnected()const{return connected;}
};
namespace Lang::Strings { constexpr auto VOLUME="Volume"; }
struct Button { std::function<void()> click;void OnClick(std::function<void()> fn){click=fn;} };
struct Codec {
 int volume=0;
 int output_volume()const{return volume;}
 void SetOutputVolume(int value){volume=value;}
};
struct RoundLcdDisplay {
 std::string notification;
 void ShowNotification(const std::string& text){notification=text;}
};
struct Board {
 static Board& GetInstance(){static Board value;return value;}
 RoundLcdDisplay* GetDisplay(){return nullptr;}
};
struct M5StackStopwatchBoard {
 Button button1_,button2_;
__FIELDS__
 Codec codec;RoundLcdDisplay display;bool wifi_mode=false;
 Codec* GetAudioCodec(){return &codec;}
 RoundLcdDisplay* GetDisplay(){return &display;}
 void EnterWifiConfigMode(){wifi_mode=true;}
__HELPERS__
__BUTTONS__
};
__WRAPPERS__
int main(){
 M5StackStopwatchBoard board;board.InitializeButtons();
 auto& app=Application::GetInstance();auto& wifi=WifiManager::GetInstance();
 board.button1_.click();assert(board.wifi_mode&&app.toggles==0);
 board.wifi_mode=false;wifi.connected=true;
 board.button1_.click();assert(!board.wifi_mode&&app.toggles==1);
 wifi.connected=false;app.state=kDeviceStateIdle;
 board.button1_.click();assert(!board.wifi_mode&&app.toggles==2);
 for(int expected=10;expected<=100;expected+=10){
  board.button2_.click();assert(board.codec.volume==expected);
  assert(board.display.notification=="Volume:"+std::to_string(expected)+"%");
 }
 board.button2_.click();assert(board.codec.volume==0);
 assert(board.display.notification=="Volume:0%");
}
'''
        run_cpp(program.replace("__FIELDS__", fields).replace("__HELPERS__", helpers)
                .replace("__BUTTONS__", buttons).replace("__WRAPPERS__", wrappers))


if __name__ == "__main__":
    unittest.main()
