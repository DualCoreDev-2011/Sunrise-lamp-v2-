/*
  Sunrise Lamp v2 - ESP32 + WS2812B strips, no RTC needed
  --------------------------------------------------------------------
  - Own Wi-Fi hotspot, zero internet needed
  - Phone sets the time with one tap after each power-on
  - Sunrise (morning) and Wind-down (evening) schedules
  - Modes: Breathing pacer (with colour + buzzer cues), Focus, Candlelight,
    Power nap, Party
  - Settings tab: customise every mode, buzzer on/off, auto-off timers
  - Separate "Turn light on" / "Turn light off" buttons
  - Tabs: Home / Sunrise / Evening / Modes / Settings / Help

  LIBRARIES NEEDED (Library Manager): FastLED
  FILES: this sketch + icon.h in the same folder (folder name = SunriseLamp_v2)

  WIRING
    LED strips:  data (via 330ohm resistor) -> GPIO 18
                 5V -> 5V, GND -> GND (common ground with everything)
    Buzzer (optional, passive):
                 + (or I/O pin on a 3-pin module) -> GPIO 25
                 - (GND)                           -> GND
                 3-pin modules also need VCC -> 3V3
    Until a buzzer is wired, leave "Buzzer connected" OFF in Settings.

  Board: "ESP32 Dev Module"
*/

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <FastLED.h>
#include <time.h>
#include <sys/time.h>
#include <esp_system.h>
#include "icon.h"

// ---------- hardware config ----------
#define LED_PIN     18
#define NUM_LEDS    16
#define LED_TYPE    WS2812B
#define COLOR_ORDER GRB        // if colours look wrong (red <-> green) try RGB
#define MAX_MA      600
#define BUZZER_PIN  25         // passive buzzer + goes here

#define AP_NAME     "SunriseLamp"
#define AP_PASS     ""          // 8+ chars to password-protect the hotspot

// ---------- types (kept above all functions on purpose) ----------
struct Settings {
  uint16_t wake = 390;    uint8_t ramp = 25; uint8_t hold = 10;
  uint8_t  bright = 70;   uint8_t days = 127; bool en = true; bool buzzer = true;
  uint16_t wdStart = 1320; uint8_t wdDuration = 30; uint8_t wdBright = 45;
  uint8_t  wdDays = 127;   bool wdEn = false;
  int16_t  tz = 0;
};

struct ModeCfg {
  bool    hasBuzz = false;           // is a buzzer actually wired up?
  bool    cues = true;               // cue sounds + end chimes
  // breathing
  uint8_t bBright = 60, bColor = 0;  bool bCue = true;  uint8_t bAuto = 5;
  uint8_t bc[4] = {4, 2, 6, 2};      // custom pattern: in, hold, out, hold (sec)
  // focus
  uint8_t fAuto = 0;
  // candle
  uint8_t cWarm = 1, cBright = 75, cFlicker = 5, cAuto = 0;
  // nap
  uint8_t nDim = 7, nWake = 3;
  // party
  uint8_t pPal = 0, pBright = 70, pAuto = 0;
};

struct ChimeStep { uint16_t freq, dur, gap; };
struct KF { float p; uint8_t r, g, b; };

enum Mode { AUTO, MANUAL, PREVIEW_SUN, PREVIEW_WD, BREATHE, FOCUS, CANDLE, NAP_DIM, NAP_WAKE, PARTY };

// ---------- globals ----------
CRGB leds[NUM_LEDS];
WebServer server(80);
DNSServer dns;
Preferences prefs;
Settings S;
ModeCfg M;

uint32_t flashUntil = 0;
Mode mode = AUTO;
bool manualOn = false, ultraDim = false;
CRGB manualColor = CRGB(255, 170, 80);
uint8_t manualBright = 60;
uint32_t previewStart = 0;
uint32_t modeStartedAt = 0;

bool sunActive = false; float sunProgress = 0, sunFade = 1;
bool wdActive = false;  float wdProgress = 0;
time_t dismissedSun = 0, curSunStart = 0, chimedStart = 0;
time_t dismissedWd = 0, curWdStart = 0;

// ----- breathing pacer -----
const uint8_t BREATH_PRESETS[3][4] = { {4,4,4,4}, {4,0,6,0}, {4,7,8,0} };  // in, hold, out, hold (sec)
const CRGB PHASE_COL[4] = { CRGB(70,160,255), CRGB(170,140,255), CRGB(255,165,90), CRGB(120,120,210) };
const CRGB BREATH_BASE[5] = { CRGB(90,180,220), CRGB(110,220,170), CRGB(180,150,255), CRGB(255,130,170), CRGB(255,170,100) };
uint8_t breathPresetIdx = 0;   // 0..2 presets, 3 = custom
uint8_t breathPhase = 0;
uint32_t breathPhaseStart = 0;

// ----- focus light -----
const CRGB FOCUS_COLORS[3] = { CRGB(255,170,100), CRGB(255,214,170), CRGB(220,230,255) };
uint8_t focusColorIdx = 1, focusBright = 70;

// ----- candle -----
const CRGB CANDLE_COLORS[3] = { CRGB(255,110,25), CRGB(255,140,40), CRGB(255,185,95) };

// ----- power nap -----
uint16_t napDuration = 20;        // minutes in total (dim + wake-up ramp)
uint32_t napPhaseStart = 0;
bool napChimed = false;

// ----- party -----
uint8_t partyHue = 0, partySpeed = 4;

// ----- sounds (non-blocking sequencer) -----
const ChimeStep SEQ_WAKE[] = { {523,150,40},{659,150,40},{784,150,40},{0,250,0},{523,150,40},{659,150,40},{784,350,0} };
const ChimeStep SEQ_IN[]   = { {660,120,30},{880,220,0} };           // rising chirp  = breathe in
const ChimeStep SEQ_OUT[]  = { {880,120,30},{660,220,0} };           // falling chirp = breathe out
const ChimeStep SEQ_HOLD[] = { {740,90,0} };                          // single tick   = hold
const ChimeStep SEQ_DONE[] = { {784,150,40},{659,150,40},{523,320,0} };
const ChimeStep* seqPtr = nullptr;
size_t seqLen = 0, chimeIdx = 0;
bool chimePlaying = false;
uint32_t chimeNextAt = 0;

// ---------- web UI ----------
const char INDEX_HTML[] PROGMEM = R"HTMLDOC(<!doctype html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<title>Sunrise Lamp</title>
<meta name="theme-color" content="#ffffff">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-title" content="Sunrise">
<link rel="manifest" href="/manifest.json">
<link rel="apple-touch-icon" href="/icon.png">
<link rel="icon" href="/icon.png">
<style>
:root{--ink:#16162E;--mut:#6B7285;--line:#ECEEF5;--coral:#FF6B57;--amber:#FFB020;--teal:#12C2A5;--violet:#6C5CE7;--sky:#3D9BFF;--pink:#FF5C93;--night:#2E3192;
--head:-apple-system,'Segoe UI',system-ui,Roboto,sans-serif;--body:-apple-system,'Segoe UI',system-ui,Roboto,sans-serif}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
html,body{margin:0}
body{font-family:var(--body);color:var(--ink);background:#fff;min-height:100vh;font-size:15px;
background-image:radial-gradient(600px 320px at 5% -5%,rgba(255,176,32,.2),transparent 70%),radial-gradient(520px 320px at 100% 0,rgba(108,92,231,.14),transparent 70%),radial-gradient(520px 420px at 50% 110%,rgba(18,194,165,.1),transparent 70%);background-attachment:fixed}
#app{max-width:480px;margin:0 auto;padding:max(18px,env(safe-area-inset-top)) 18px calc(88px + env(safe-area-inset-bottom))}
[hidden]{display:none!important}
header{display:flex;align-items:center;gap:12px;margin-bottom:18px}
.logo{width:44px;height:44px;border-radius:15px;background:linear-gradient(160deg,var(--violet),var(--pink) 55%,var(--amber));display:grid;place-items:center;box-shadow:0 8px 20px rgba(255,92,147,.28)}
h1{font:800 21px var(--head);margin:0;letter-spacing:-.02em}
.sub{font-size:12.5px;color:var(--mut)}
.pill{margin-left:auto;display:flex;align-items:center;gap:7px;font-size:12.5px;font-weight:600;padding:7px 12px;border-radius:99px;background:#fff;border:1px solid var(--line)}
.dot{width:8px;height:8px;border-radius:50%;background:var(--teal);box-shadow:0 0 0 4px rgba(18,194,165,.18)}
.card{background:#fff;border:1px solid var(--line);border-radius:24px;padding:18px;margin-bottom:14px;box-shadow:0 12px 32px rgba(30,30,90,.06)}
.card h2{font:700 15px var(--head);margin:0 0 14px;display:flex;align-items:center;gap:9px;letter-spacing:-.01em}
.card h2 i{width:10px;height:10px;border-radius:4px;display:inline-block}
.mut{color:var(--mut);font-size:13.5px;line-height:1.5;margin:0 0 10px}
.hint{font-size:12.5px;color:var(--mut);line-height:1.45;margin-top:7px}
.hint.ctr{text-align:center}
.sub2{font:700 13px var(--head);margin:18px 0 0;padding-top:14px;border-top:1px solid var(--line)}
.hero{display:flex;align-items:center;gap:18px;padding:22px 18px;overflow:hidden}
.orb{--p:0;flex:none;width:100px;height:100px;border-radius:50%;
background:radial-gradient(circle at 50% 62%,#FFF3CF 0,#FFC857 34%,#FF7A59 66%,#FF5C93 100%);
opacity:calc(.3 + var(--p)*.7);filter:saturate(calc(.35 + var(--p)*.65));
box-shadow:0 0 calc(8px + var(--p)*54px) rgba(255,140,70,calc(.25 + var(--p)*.45));transition:all .8s ease}
.orb.wd{background:radial-gradient(circle at 50% 62%,#E9E4FF 0,#9C8CFF 34%,#4B3FB8 66%,#241A52 100%)}
.orb.breathe{background:radial-gradient(circle at 50% 62%,#E6FBFF 0,#8FE0F2 34%,#3D9BFF 66%,#2E3192 100%);transition:all 1.1s ease}
.clock{font:800 46px/1 var(--head);letter-spacing:-.04em;font-variant-numeric:tabular-nums;background:linear-gradient(90deg,var(--violet),var(--pink) 60%,var(--coral));-webkit-background-clip:text;background-clip:text;color:transparent}
.clock small{font-size:19px;letter-spacing:0;opacity:.7}
.date{margin-top:6px;font-weight:600}
.next{margin-top:3px;color:var(--mut);font-size:13px;line-height:1.4}
.countdown{font:800 15px var(--head);color:var(--coral);margin-top:4px}
.live{background:linear-gradient(90deg,rgba(255,176,32,.16),rgba(255,92,147,.14));border-radius:18px;padding:12px 14px;margin-bottom:14px}
.live .lr{display:flex;align-items:center;justify-content:space-between;gap:10px;font-weight:600}
.btn{appearance:none;border:0;cursor:pointer;font:700 14.5px var(--head);padding:13px 18px;border-radius:16px;color:#fff;background:linear-gradient(135deg,var(--violet),var(--pink));box-shadow:0 8px 20px rgba(108,92,231,.25);width:100%}
.btn:active{transform:scale(.98)}
.btn:focus-visible,nav button:focus-visible,.mode:focus-visible{outline:3px solid rgba(108,92,231,.45);outline-offset:2px}
.btn.warm{background:linear-gradient(135deg,var(--coral),var(--amber));box-shadow:0 8px 20px rgba(255,107,87,.25)}
.btn.dark{background:linear-gradient(135deg,#3a3d63,#16162E);box-shadow:0 8px 20px rgba(22,22,46,.25)}
.btn.ghost{background:#fff;color:var(--ink);border:1px solid var(--line);box-shadow:none}
.btn.sm{width:auto;padding:9px 14px;font-size:13px;border-radius:12px}
.btns{display:flex;gap:10px}.btns .btn{flex:1}
.top{display:flex;align-items:center;justify-content:space-between;gap:12px}
.lbl{font-weight:600}
.set{padding:12px 0;border-bottom:1px solid var(--line)}
.sw{position:relative;width:52px;height:30px;flex:none}
.sw input{opacity:0;width:0;height:0;position:absolute}
.sw span{position:absolute;inset:0;background:#DADDE8;border-radius:99px;transition:.25s}
.sw span:before{content:"";position:absolute;width:24px;height:24px;left:3px;top:3px;background:#fff;border-radius:50%;box-shadow:0 2px 6px rgba(0,0,0,.2);transition:.25s}
.sw input:checked+span{background:linear-gradient(135deg,var(--teal),var(--sky))}
.sw input:checked+span:before{transform:translateX(22px)}
input[type=time]{font:800 42px var(--head);letter-spacing:-.03em;border:0;background:transparent;color:var(--ink);padding:0;width:100%;font-variant-numeric:tabular-nums}
input[type=time]:focus{outline:none}
.cal{display:flex;gap:6px;margin-top:14px}
.cal button{flex:1;display:flex;flex-direction:column;align-items:center;gap:3px;padding:8px 2px;border-radius:14px;border:1px solid var(--line);background:#fff;cursor:pointer;font-family:var(--head)}
.cal button .d{font-size:10.5px;color:var(--mut);font-weight:700}
.cal button .n{font-size:14px;font-weight:800}
.cal button.today{border-color:var(--violet)}
.cal button.on{color:#fff;border-color:transparent;background:linear-gradient(135deg,var(--sky),var(--violet))}
.cal button.on .d{color:#fff}
.cal button.on.wd{background:linear-gradient(135deg,var(--night),var(--violet))}
.row{display:flex;justify-content:space-between;align-items:baseline;margin:16px 0 6px;font-weight:600}
.row b{font:800 16px var(--head)}
input[type=range]{width:100%;accent-color:var(--violet);height:28px}
.curve{height:12px;border-radius:99px;margin-top:6px;background:linear-gradient(90deg,#1b1030,#7a1f2a 18%,#ff4f1f 45%,#ff9a3a 72%,#ffd08a)}
.curve.wd{background:linear-gradient(90deg,#ffd08a,#9C8CFF 55%,#1b1030)}
.sws{display:flex;gap:10px;flex-wrap:wrap;margin-bottom:14px}
.sws button{width:40px;height:40px;border-radius:50%;border:3px solid #fff;box-shadow:0 0 0 1px var(--line),0 4px 10px rgba(0,0,0,.1);cursor:pointer}
.sws button.sel{box-shadow:0 0 0 3px var(--violet),0 4px 10px rgba(0,0,0,.12)}
.sws input[type=color]{width:40px;height:40px;border:0;padding:0;border-radius:50%;background:none}
.statebar{display:flex;align-items:center;gap:9px;font-weight:700;font-size:13.5px;padding:10px 12px;border-radius:14px;background:#F3F4F9;margin:14px 0 12px}
.statebar i{width:10px;height:10px;border-radius:50%;background:#B8BDCC;flex:none}
.statebar.on{background:rgba(255,176,32,.18)}
.statebar.on i{background:var(--amber);box-shadow:0 0 0 4px rgba(255,176,32,.25)}
.kv{display:flex;justify-content:space-between;padding:10px 0;border-bottom:1px solid var(--line);font-size:14px}
.kv:last-of-type{border:0}.kv span:first-child{color:var(--mut)}
.help dt{font:700 14px var(--head);margin-top:14px}
.help dd{margin:3px 0 0;color:var(--mut);font-size:13.5px;line-height:1.5}
.steps{counter-reset:s}
.step{display:flex;gap:12px;margin-bottom:14px}
.step:before{counter-increment:s;content:counter(s);flex:none;width:28px;height:28px;border-radius:50%;background:linear-gradient(135deg,var(--violet),var(--pink));color:#fff;display:grid;place-items:center;font:800 13px var(--head)}
.step p{margin:4px 0 0}
.modes{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:6px}
.mode{border:1px solid var(--line);border-radius:18px;padding:14px;text-align:left;background:#fff;cursor:pointer;font-family:var(--body)}
.mode b{display:block;font:700 14px var(--head);margin-bottom:3px;color:var(--ink)}
.mode span{font-size:12px;color:var(--mut);line-height:1.4}
.mode.on{border-color:transparent;background:linear-gradient(135deg,var(--violet),var(--pink));box-shadow:0 8px 20px rgba(108,92,231,.25)}
.mode.on b,.mode.on span{color:#fff}
.phase{text-align:center;padding:6px 0 0;font:800 24px var(--head);letter-spacing:-.02em}
.bcount{text-align:center;font:800 34px var(--head);color:var(--violet);font-variant-numeric:tabular-nums;min-height:40px}
.bwrap{display:grid;place-items:center;height:170px}
.bc{width:150px;height:150px;border-radius:50%;transform:scale(.45);background:radial-gradient(circle at 40% 35%,#E6FBFF,#3D9BFF 72%);box-shadow:0 0 36px rgba(61,155,255,.35)}
.bc[data-p="1"]{background:radial-gradient(circle at 40% 35%,#EFE9FF,#9C8CFF 72%);box-shadow:0 0 36px rgba(156,140,255,.35)}
.bc[data-p="2"]{background:radial-gradient(circle at 40% 35%,#FFF0D8,#FF9A3A 72%);box-shadow:0 0 36px rgba(255,154,58,.35)}
.bc[data-p="3"]{background:radial-gradient(circle at 40% 35%,#E5E7FF,#6C6CD2 72%);box-shadow:0 0 36px rgba(108,108,210,.3)}
.swatches{display:flex;gap:8px;margin:10px 0 4px;flex-wrap:wrap}
.swatches button{flex:1;min-width:64px;height:40px;border-radius:12px;border:2px solid var(--line);background:#fff;color:var(--ink);cursor:pointer;font:700 12px var(--head)}
.swatches button.on{border-color:var(--violet);box-shadow:0 0 0 2px rgba(108,92,231,.25)}
#toast{position:fixed;left:50%;bottom:92px;transform:translate(-50%,20px);background:var(--ink);color:#fff;padding:11px 18px;border-radius:99px;font-weight:600;font-size:13.5px;opacity:0;pointer-events:none;transition:.25s;z-index:20;max-width:90vw;text-align:center}
#toast.show{opacity:1;transform:translate(-50%,0)}
nav{position:fixed;left:0;right:0;bottom:0;background:rgba(255,255,255,.92);backdrop-filter:blur(14px);border-top:1px solid var(--line);display:flex;padding:7px max(6px,env(safe-area-inset-left)) calc(7px + env(safe-area-inset-bottom));z-index:10}
nav button{flex:1;background:none;border:0;display:flex;flex-direction:column;align-items:center;gap:3px;font:700 9.5px var(--head);color:var(--mut);padding:5px 1px;border-radius:12px;cursor:pointer}
nav button .ic{width:19px;height:19px;border-radius:7px;background:var(--line);display:grid;place-items:center;font-size:11px}
nav button.active{color:var(--violet)}
nav button.active .ic{background:linear-gradient(135deg,var(--violet),var(--pink));color:#fff}
@media (prefers-reduced-motion:reduce){*{transition:none!important}}
</style></head>
<body><div id="app">
<header>
  <div class="logo"><svg width="24" height="24" viewBox="0 0 24 24" fill="none"><path d="M3 17h18" stroke="#fff" stroke-width="2" stroke-linecap="round"/><path d="M7 17a5 5 0 0 1 10 0" fill="#fff"/><path d="M12 4v3M4.9 8.9l1.7 1.7M19.1 8.9l-1.7 1.7" stroke="#fff" stroke-width="2" stroke-linecap="round"/></svg></div>
  <div><h1>Sunrise Lamp</h1><div class="sub" id="sub">Wake up gently</div></div>
  <div class="pill"><span class="dot" id="dot"></span><span id="pillT">Connecting</span></div>
</header>

<main id="vHome">
  <div class="card hero">
    <div class="orb" id="orb"></div>
    <div><div class="clock" id="clock">--:--</div><div class="date" id="date">Waiting for the time</div>
    <div class="next" id="next"></div><div class="countdown" id="countdown"></div></div>
  </div>
  <div class="live" id="live" hidden>
    <div class="lr"><span id="liveT">In progress</span><button class="btn sm warm" id="stop">Stop</button></div>
    <div class="hint">Stop ends what is running right now and returns the lamp to its normal schedule.</div>
  </div>

  <div class="card">
    <h2><i style="background:var(--amber)"></i>Light now</h2>
    <div class="mut">Pick a colour and brightness, then switch the lamp on.</div>
    <div class="sws" id="sws"></div>
    <div class="row" style="margin-top:0"><span>Brightness</span><b id="mbV"></b></div><input type="range" id="mb" min="1" max="100" step="1" aria-label="Brightness">
    <div class="top set" style="border:0;padding-bottom:0"><div><div class="lbl">Ultra-dim night light</div><div class="hint">Caps the light at a very low, steady glow for night-time use.</div></div><label class="sw"><input type="checkbox" id="ultra" aria-label="Ultra-dim night light"><span></span></label></div>
    <div class="statebar" id="lightState"><i></i><span id="lightStateT">Light is off</span></div>
    <button class="btn warm" id="manualOn">Turn light on</button>
    <button class="btn dark" id="manualOff" hidden>Turn light off</button>
    <div class="hint" id="manualHint"></div>
  </div>

  <div class="card">
    <h2><i style="background:var(--teal)"></i>Clock</h2>
    <p class="mut">The lamp has no battery-backed clock, so it forgets the time when unplugged. Tap this once after every power-on.</p>
    <button class="btn ghost" id="setTime">Set time from phone</button>
    <div class="hint">Copies your phone's current time to the lamp. The alarm and wind-down only run once the time is set.</div>
  </div>
</main>

<main id="vSun" hidden>
  <div class="card">
    <div class="top"><h2 style="margin:0"><i style="background:var(--sky)"></i>Sunrise alarm</h2><label class="sw"><input type="checkbox" id="en" aria-label="Sunrise on"><span></span></label></div>
    <input type="time" id="wake" aria-label="Wake-up time" style="margin-top:10px">
    <div class="mut">Full brightness at this time. Tap the days it should run on.</div>
    <div class="cal" id="calSun"></div>
  </div>
  <div class="card">
    <h2><i style="background:var(--coral)"></i>Sunrise shape</h2>
    <div class="curve"></div>
    <div class="row"><span>Sunrise length</span><b id="rampV"></b></div><input type="range" id="ramp" min="5" max="60" step="5">
    <div class="hint">How long the glow takes to build up before your wake-up time.</div>
    <div class="row"><span>Stay on after waking</span><b id="holdV"></b></div><input type="range" id="hold" min="0" max="60" step="5">
    <div class="hint">How long the lamp stays at full brightness, then fades out.</div>
    <div class="row"><span>Maximum brightness</span><b id="brightV"></b></div><input type="range" id="bright" min="5" max="100" step="5">
    <div class="top set" style="border:0"><div><div class="lbl">Wake-up chime</div><div class="hint">Plays when the sunrise reaches full brightness. Needs a buzzer (see Settings).</div></div><label class="sw"><input type="checkbox" id="buzzer" aria-label="Wake-up chime"><span></span></label></div>
    <div class="btns" style="margin-top:8px"><button class="btn ghost" id="buzzTest">Test chime</button><button class="btn ghost" id="preview">Preview (20s)</button></div>
    <div class="hint"><b>Test chime</b> plays the wake-up sound once. <b>Preview</b> runs the whole sunrise in 20 seconds so you can see it.</div>
  </div>
</main>

<main id="vWd" hidden>
  <div class="card">
    <div class="top"><h2 style="margin:0"><i style="background:var(--night)"></i>Wind-down</h2><label class="sw"><input type="checkbox" id="wdEn" aria-label="Wind-down on"><span></span></label></div>
    <input type="time" id="wdStart" aria-label="Wind-down start time" style="margin-top:10px">
    <div class="mut">Light starts dimming at this time. Good before bed, or for easing off a late study session.</div>
    <div class="cal" id="calWd"></div>
  </div>
  <div class="card">
    <h2><i style="background:var(--violet)"></i>Wind-down shape</h2>
    <div class="curve wd"></div>
    <div class="row"><span>Dim-down length</span><b id="wdDurV"></b></div><input type="range" id="wdDur" min="5" max="90" step="5">
    <div class="row"><span>Starting brightness</span><b id="wdBrightV"></b></div><input type="range" id="wdBright" min="5" max="100" step="5">
    <button class="btn ghost" id="previewWd" style="margin-top:14px">Preview (20s)</button>
    <div class="hint">Runs the whole wind-down in 20 seconds so you can see how it dims.</div>
  </div>
</main>

<main id="vModes" hidden>
  <div class="card">
    <h2><i style="background:var(--teal)"></i>Wellbeing and fun modes</h2>
    <p class="mut">Tap a mode to start it. It runs until you stop it (or until its timer ends - set timers in Settings).</p>
    <div class="modes">
      <button class="mode" data-m="breathe"><b>Breathing pacer</b><span>Guided in/out light and sound for calming down</span></button>
      <button class="mode" data-m="focus"><b>Focus light</b><span>Steady light for reading or deep work</span></button>
      <button class="mode" data-m="candle"><b>Candlelight</b><span>Soft warm flicker for winding down</span></button>
      <button class="mode" data-m="nap"><b>Power nap</b><span>Dims down, then gently wakes you</span></button>
      <button class="mode" data-m="party"><b>Party mode</b><span>Colour cycle, fun for a crowd</span></button>
    </div>
    <div class="hint">Want to change colours, brightness or timers? Open the Settings tab.</div>
  </div>

  <div class="card" id="cBreathe" hidden>
    <h2><i style="background:var(--sky)"></i>Breathing pacer</h2>
    <div class="bwrap"><div class="bc" id="bCircle" data-p="0"></div></div>
    <div class="phase" id="breathPhase">Breathe in</div>
    <div class="bcount" id="breathCount"></div>
    <div class="hint ctr" id="breathHint"></div>
    <div class="row" style="margin-bottom:0"><span>Pattern</span></div>
    <div class="swatches" id="breathPresets"></div>
    <div class="hint">Box = 4-4-4-4. Calming = 4 in, 6 out. 4-7-8 = 4 in, 7 hold, 8 out. Custom uses your own timings from Settings.</div>
    <button class="btn warm" id="stopBreathe" style="margin-top:12px">Stop breathing pacer</button>
  </div>

  <div class="card" id="cFocus" hidden>
    <h2><i style="background:var(--amber)"></i>Focus light</h2>
    <div class="swatches" id="focusColors"></div>
    <div class="row"><span>Brightness</span><b id="focusBV"></b></div><input type="range" id="focusB" min="10" max="100" step="5">
    <div class="hint">Warm is easy on the eyes in the evening, Cool is more alert for daytime work.</div>
    <button class="btn warm" id="stopFocus" style="margin-top:12px">Stop focus light</button>
  </div>

  <div class="card" id="cCandle" hidden>
    <h2><i style="background:var(--coral)"></i>Candlelight</h2>
    <p class="mut">A gentle, randomised flicker. Good for meditation or a calm corner of the room. Change warmth and flicker in Settings.</p>
    <button class="btn warm" id="stopCandle">Stop candlelight</button>
  </div>

  <div class="card" id="cNap" hidden>
    <h2><i style="background:var(--night)"></i>Power nap</h2>
    <div class="row" style="margin-top:0"><span>Nap length</span><b id="napV"></b></div><input type="range" id="napLen" min="5" max="60" step="5">
    <p class="mut" id="napInfo" style="margin-top:8px"></p>
    <button class="btn warm" id="startNap">Start nap</button>
    <button class="btn dark" id="stopNap" hidden>Stop nap</button>
  </div>

  <div class="card" id="cParty" hidden>
    <h2><i style="background:var(--pink)"></i>Party mode</h2>
    <div class="row" style="margin-top:0"><span>Speed</span><b id="partyV"></b></div><input type="range" id="partySpd" min="1" max="10" step="1">
    <div class="hint">Pick the colour palette in Settings.</div>
    <button class="btn warm" id="stopParty" style="margin-top:12px">Stop party mode</button>
  </div>
</main>

<main id="vSet" hidden>
  <div id="cfgHost"></div>
  <div class="card">
    <h2><i style="background:var(--teal)"></i>System status</h2>
    <div class="kv"><span>Uptime</span><span id="dUptime">-</span></div>
    <div class="kv"><span>Free memory</span><span id="dHeap">-</span></div>
    <div class="kv"><span>Last restart</span><span id="dReset">-</span></div>
    <div class="kv"><span>Devices on hotspot</span><span id="dClients">-</span></div>
    <div class="kv"><span>Hotspot</span><span id="dSsid">-</span></div>
    <div class="kv"><span>Buzzer pin</span><span class="bp">-</span></div>
  </div>
</main>

<main id="vHelp" hidden>
  <div class="card">
    <h2><i style="background:var(--pink)"></i>Connect to the lamp</h2>
    <div class="steps">
      <div class="step"><p>On your phone or laptop, open Wi-Fi settings and join <b id="apNameHelp">SunriseLamp</b>.</p></div>
      <div class="step"><p>A page should open by itself. If not, open a browser and go to <b>192.168.4.1</b>.</p></div>
      <div class="step"><p>Tap <b>Set time from phone</b> on the Home tab. Do this after every power-on.</p></div>
      <div class="step"><p>No login, no internet needed. Everything runs from the lamp itself.</p></div>
    </div>
  </div>
  <div class="card help">
    <h2><i style="background:var(--violet)"></i>What each button does</h2>
    <dl style="margin:0">
      <dt>Turn light on / Turn light off</dt><dd>Lights the lamp with your chosen colour and brightness, and switches it off again. Only one of the two shows at a time.</dd>
      <dt>Stop</dt><dd>Appears while a sunrise, wind-down or mode is running. It ends that and returns to the normal schedule.</dd>
      <dt>Set time from phone</dt><dd>Gives the lamp the current time. Needed after each power-on.</dd>
      <dt>Test chime</dt><dd>Plays the wake-up sound once (buzzer must be switched on in Settings).</dd>
      <dt>Preview (20s)</dt><dd>Plays the full sunrise or wind-down in 20 seconds.</dd>
      <dt>Modes tab</dt><dd>Quick-start tools: breathing pacer, focus light, candlelight, power nap and party mode.</dd>
      <dt>Settings tab</dt><dd>Customise each mode (colours, brightness, timers, custom breathing pattern) and set up the buzzer.</dd>
    </dl>
  </div>
</main>

</div><div id="toast"></div>
<nav>
  <button data-v="Home" class="active"><span class="ic">H</span>Home</button>
  <button data-v="Sun"><span class="ic">S</span>Sunrise</button>
  <button data-v="Wd"><span class="ic">E</span>Evening</button>
  <button data-v="Modes"><span class="ic">M</span>Modes</button>
  <button data-v="Set"><span class="ic">&#9881;</span>Settings</button>
  <button data-v="Help"><span class="ic">?</span>Help</button>
</nav>
<script>
const $=s=>document.querySelector(s),$$=s=>document.querySelectorAll(s),pad=n=>String(n).padStart(2,'0');
const DN=['Mon','Tue','Wed','Thu','Fri','Sat','Sun'],COLS=['#FFB26B','#FF6B57','#FF5C93','#6C5CE7','#3D9BFF','#12C2A5','#FFF1D6'];
const BN=['Box','Calming','4-7-8','Custom'],BL=['Breathe in','Hold','Breathe out','Hold'];
const MODE_NAME={sunrise:'Sunrise',winddown:'Wind-down',breathe:'Breathing pacer',focus:'Focus light',candle:'Candlelight',nap_dim:'Power nap',nap_wake:'Nap wake-up',party:'Party mode',manual:'Manual light'};
const NEXT_TXT={winddown:'Wind-down in progress',sunrise:'Sunrise in progress',breathe:'Breathing pacer running',focus:'Focus light on',candle:'Candlelight on',party:'Party mode on',manual:'Light is on (manual)',nap_dim:'Power nap running',nap_wake:'Waking you up gently'};
let st=null,lastEdit=0,timers={},sunMask=127,wdMask=127,mcolor='#ffb26b',openCard=null,fails=0,first=true;
let bs={phase:0,endAt:0,dur:[4,4,4,4],shown:-1};
['input','change'].forEach(ev=>document.addEventListener(ev,()=>{lastEdit=Date.now()},true));
const api=(p,d)=>fetch(p,d?{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(d)}:{}).then(r=>r.json());
function toast(m){const t=$('#toast');t.textContent=m;t.classList.add('show');clearTimeout(toast.t);toast.t=setTimeout(()=>t.classList.remove('show'),2000)}
function later(k,fn,ms=450){lastEdit=Date.now();clearTimeout(timers[k]);timers[k]=setTimeout(fn,ms)}
const tzNow=()=>-new Date().getTimezoneOffset();
const toMin=v=>{const a=(v||'06:30').split(':');return (+a[0])*60+(+a[1])};
const fail=()=>toast('Could not reach the lamp');

const VIEWS=['Home','Sun','Wd','Modes','Set','Help'];
$$('nav button').forEach(b=>b.onclick=()=>{
  $$('nav button').forEach(x=>x.classList.remove('active'));b.classList.add('active');
  VIEWS.forEach(v=>$('#v'+v).hidden=(v!==b.dataset.v));window.scrollTo(0,0);
});

function buildCal(id,mask,cls,onToggle){
  const w=$(id);w.innerHTML='';
  const now=new Date(),day=(now.getDay()+6)%7,monday=new Date(now);monday.setDate(now.getDate()-day);
  for(let i=0;i<7;i++){
    const d=new Date(monday);d.setDate(monday.getDate()+i);
    const b=document.createElement('button');
    b.innerHTML='<span class="d">'+DN[i]+'</span><span class="n">'+d.getDate()+'</span>';
    if(i===day)b.classList.add('today');
    if(mask()>>i&1)b.classList.add('on',cls);
    b.onclick=()=>{onToggle(i)};
    w.append(b);
  }
}
function drawCals(){
  buildCal('#calSun',()=>sunMask,'',i=>{sunMask^=1<<i;drawCals();later('s',saveSettings)});
  buildCal('#calWd',()=>wdMask,'wd',i=>{wdMask^=1<<i;drawCals();later('w',saveWd)});
}
function labels(){
  $('#rampV').textContent=$('#ramp').value+' min';$('#holdV').textContent=$('#hold').value+' min';$('#brightV').textContent=$('#bright').value+'%';
  $('#wdDurV').textContent=$('#wdDur').value+' min';$('#wdBrightV').textContent=$('#wdBright').value+'%';
  $('#mbV').textContent=$('#mb').value+'%';$('#focusBV').textContent=$('#focusB').value+'%';
  $('#napV').textContent=$('#napLen').value+' min';$('#partyV').textContent=$('#partySpd').value;
}
function saveSettings(){api('/api/settings',{wake:toMin($('#wake').value),ramp:$('#ramp').value,hold:$('#hold').value,bright:$('#bright').value,days:sunMask,en:$('#en').checked?1:0,buzzer:$('#buzzer').checked?1:0}).then(()=>toast('Saved')).catch(fail)}
function saveWd(){api('/api/winddown',{wdStart:toMin($('#wdStart').value),wdDuration:$('#wdDur').value,wdBright:$('#wdBright').value,wdDays:wdMask,wdEn:$('#wdEn').checked?1:0}).then(()=>toast('Saved')).catch(fail)}
function sendManual(on){api('/api/manual',{on:on?1:0,color:mcolor.slice(1),bright:$('#mb').value,ultra:$('#ultra').checked?1:0}).then(poll).catch(fail)}
function markSw(){$$('#sws button').forEach(b=>b.classList.toggle('sel',b.dataset.c===mcolor.toLowerCase()))}

/* ---------- settings tab (built from this table) ---------- */
const pct=v=>v+'%',sec=v=>v+' s',mins=v=>v+' min',auto=v=>+v===0?'Until I stop it':v+' min';
const CFG=[
{t:'Sound and cues',c:'--teal',intro:'Cue sounds help you follow the breathing pacer and tell you when a timer ends. Wire a passive buzzer with + to <b class="bp">GPIO 25</b> and - to GND.',items:[
 {k:'hasBuzz',type:'sw',l:'Buzzer connected',h:'Switch this on after wiring the buzzer. Until then the lamp stays silent.'},
 {k:'cues',type:'sw',l:'Cue sounds and end chimes',h:'Breathing in/out cues, timer-finished chime and the nap wake-up chime.'},
 {type:'btns',o:[['Wake chime',0],['In cue',1],['Out cue',2]],h:'Each test button plays that sound once.'}]},
{t:'Breathing pacer',c:'--sky',intro:'Choose the pattern on the Modes tab. These settings change how it looks and how long it runs.',items:[
 {k:'bCue',type:'sw',l:'Colour cues',h:'The light changes colour with each phase: blue = in, purple = hold, amber = out. Handy when there is no buzzer.'},
 {k:'bColor',type:'pick',l:'Light colour (used when colour cues are off)',o:[[0,'Sky'],[1,'Mint'],[2,'Lilac'],[3,'Rose'],[4,'Amber']]},
 {k:'bBright',type:'range',l:'Brightness',min:10,max:100,step:5,fmt:pct},
 {k:'bAuto',type:'range',l:'Session length',min:0,max:30,step:1,fmt:auto,h:'Plays the finished chime and stops when time is up.'},
 {type:'sub',l:'Custom pattern (seconds)'},
 {k:'bc0',type:'range',l:'Breathe in',min:1,max:12,step:1,fmt:sec},
 {k:'bc1',type:'range',l:'Hold after breathing in',min:0,max:12,step:1,fmt:sec},
 {k:'bc2',type:'range',l:'Breathe out',min:1,max:15,step:1,fmt:sec},
 {k:'bc3',type:'range',l:'Hold after breathing out',min:0,max:12,step:1,fmt:sec,h:'Used when you pick Custom on the Modes tab.'}]},
{t:'Focus light',c:'--amber',intro:'Colour and brightness are on the Modes tab while it is running.',items:[
 {k:'fAuto',type:'range',l:'Auto-off timer',min:0,max:120,step:5,fmt:auto,h:'Chimes and switches off when time is up. Try 25 min for a focus sprint.'}]},
{t:'Candlelight',c:'--coral',items:[
 {k:'cWarm',type:'pick',l:'Flame colour',o:[[0,'Deep amber'],[1,'Classic'],[2,'Soft white']]},
 {k:'cBright',type:'range',l:'Brightness',min:10,max:100,step:5,fmt:pct},
 {k:'cFlicker',type:'range',l:'Flicker strength',min:1,max:10,step:1,h:'Low = a calm steady flame. High = a draughty candle.'},
 {k:'cAuto',type:'range',l:'Auto-off timer',min:0,max:120,step:5,fmt:auto}]},
{t:'Power nap',c:'--night',intro:'Set the nap length on the Modes tab.',items:[
 {k:'nDim',type:'range',l:'Light level while napping',min:2,max:30,step:1,fmt:pct,h:'Keep it low enough to sleep, bright enough to find your phone.'},
 {k:'nWake',type:'range',l:'Gentle wake-up length',min:1,max:10,step:1,fmt:mins,h:'The sunrise starts this long before the nap ends.'}]},
{t:'Party mode',c:'--pink',items:[
 {k:'pPal',type:'pick',l:'Colour palette',o:[[0,'Rainbow'],[1,'Warm'],[2,'Cool']]},
 {k:'pBright',type:'range',l:'Brightness',min:10,max:100,step:5,fmt:pct},
 {k:'pAuto',type:'range',l:'Auto-off timer',min:0,max:60,step:5,fmt:auto}]}
];
const CFGI={};
function itemHtml(it){
  const hint=it.h?'<div class="hint">'+it.h+'</div>':'';
  if(it.type==='sw')return '<div class="top set"><div><div class="lbl">'+it.l+'</div>'+hint+'</div><label class="sw"><input type="checkbox" data-k="'+it.k+'" aria-label="'+it.l+'"><span></span></label></div>';
  if(it.type==='range')return '<div class="row"><span>'+it.l+'</span><b data-v="'+it.k+'"></b></div><input type="range" data-k="'+it.k+'" min="'+it.min+'" max="'+it.max+'" step="'+it.step+'" aria-label="'+it.l+'">'+hint;
  if(it.type==='pick')return '<div class="row"><span>'+it.l+'</span></div><div class="swatches" data-k="'+it.k+'">'+it.o.map(o=>'<button data-val="'+o[0]+'">'+o[1]+'</button>').join('')+'</div>'+hint;
  if(it.type==='btns')return '<div class="btns" style="margin-top:12px">'+it.o.map(o=>'<button class="btn ghost sm" data-test="'+o[1]+'">'+o[0]+'</button>').join('')+'</div>'+hint;
  if(it.type==='sub')return '<div class="sub2">'+it.l+'</div>';
  return '';
}
function cfgLabel(k,v){const it=CFGI[k],b=document.querySelector('[data-v="'+k+'"]');if(b&&it)b.textContent=it.fmt?it.fmt(v):v}
function cfgSend(k,v){api('/api/cfg',{[k]:v}).then(()=>toast('Saved')).catch(fail)}
function markPick(w,v){w.querySelectorAll('button').forEach(b=>b.classList.toggle('on',b.dataset.val==v))}
function buildCfg(){
  const host=$('#cfgHost');
  CFG.forEach(c=>{
    c.items.forEach(it=>{if(it.k)CFGI[it.k]=it});
    const d=document.createElement('div');d.className='card';
    d.innerHTML='<h2><i style="background:var('+c.c+')"></i>'+c.t+'</h2>'+(c.intro?'<p class="mut">'+c.intro+'</p>':'')+c.items.map(itemHtml).join('');
    host.append(d);
  });
  host.querySelectorAll('input[data-k]').forEach(el=>{
    const k=el.dataset.k,isSw=el.type==='checkbox';
    el.addEventListener(isSw?'change':'input',()=>{
      const v=isSw?(el.checked?1:0):el.value;
      cfgLabel(k,v);later('c'+k,()=>cfgSend(k,v),isSw?100:450);
    });
  });
  host.querySelectorAll('.swatches[data-k]').forEach(w=>w.querySelectorAll('button').forEach(b=>b.onclick=()=>{
    markPick(w,b.dataset.val);lastEdit=Date.now();cfgSend(w.dataset.k,b.dataset.val);
  }));
  host.querySelectorAll('[data-test]').forEach(b=>b.onclick=()=>
    api('/api/buzzertest',{t:b.dataset.test}).then(r=>toast(r.ok?'Playing':'Switch on "Buzzer connected" first')).catch(fail));
}
function cfgSync(){
  $$('#cfgHost input[data-k]').forEach(el=>{
    const k=el.dataset.k,v=st[k];if(v===undefined)return;
    if(el.type==='checkbox')el.checked=!!v;else if(document.activeElement!==el)el.value=v;
    cfgLabel(k,el.type==='checkbox'?v:el.value);
  });
  $$('#cfgHost .swatches[data-k]').forEach(w=>markPick(w,st[w.dataset.k]));
  $$('.bp').forEach(e=>e.textContent='GPIO '+st.buzzPin);
}

/* ---------- state -> screen ---------- */
function setV(el,v){if(el&&document.activeElement!==el)el.value=v}
function sync(){
  setV($('#wake'),pad(st.wake/60|0)+':'+pad(st.wake%60));
  ['ramp','hold','bright'].forEach(k=>setV($('#'+k),st[k]));
  $('#en').checked=st.en;$('#buzzer').checked=st.buzzer;sunMask=st.days;
  setV($('#wdStart'),pad(st.wdStart/60|0)+':'+pad(st.wdStart%60));
  setV($('#wdDur'),st.wdDuration);setV($('#wdBright'),st.wdBright);$('#wdEn').checked=st.wdEn;wdMask=st.wdDays;
  drawCals();
  setV($('#mb'),st.mbright);$('#ultra').checked=st.ultraDim;
  if(first){mcolor=st.mcolor;first=false}markSw();
  setV($('#focusB'),st.focusBright);setV($('#napLen'),st.napDuration);setV($('#partySpd'),st.partySpeed);
  cfgSync();labels();
}
function fmtMin(m){const h=Math.floor(m/60),mm=m%60;return pad(h)+':'+pad(mm)}
function nextSunText(){
  if(!st.synced)return 'Tap "Set time from phone" to start the alarm';
  if(!st.en)return 'Sunrise alarm is off';
  const p=st.time.split(':'),now=(+p[0])*60+(+p[1]);
  for(let d=0;d<8;d++){const i=(st.dow+d)%7;if(st.days>>i&1&&(d>0||st.wake>now)){
    const w=d==0?'Today':d==1?'Tomorrow':DN[i];
    return 'Next sunrise: '+w+' at '+fmtMin(st.wake)+', glow starts '+fmtMin((st.wake-st.ramp+1440)%1440)}}
  return 'No sunrise days selected'
}
function countdownText(){
  if(st.mode==='sunrise')return st.progress>=0.999?'Holding at full brightness':'Full brightness in '+pad(Math.floor(st.secLeft/60))+':'+pad(st.secLeft%60);
  if(st.mode==='winddown')return 'Winding down\u2026';
  if(st.mode==='nap_dim')return 'Gentle wake-up in '+Math.ceil(st.secLeft/60)+' min';
  if(st.mode==='nap_wake')return 'Waking up gently\u2026';
  if(!st.synced)return '';
  if(st.en&&!st.active){
    const p=st.time.split(':'),nowS=(+p[0])*3600+(+p[1])*60+(+p[2]);
    for(let d=0;d<8;d++){const i=(st.dow+d)%7;if(st.days>>i&1&&(d>0||st.wake*60>nowS)){
      let secs=(d*86400)+(st.wake*60)-(nowS);if(secs<0)secs+=86400;
      const h=Math.floor(secs/3600),m=Math.floor((secs%3600)/60);
      return 'Wake in '+(h>0?h+'h ':'')+m+'m';
    }}
  }
  return '';
}
function modeKey(m){if(m==='nap_dim'||m==='nap_wake')return 'nap';return m}
function bNext(p){for(let i=1;i<=4;i++){const q=(p+i)%4;if(bs.dur[q]>0)return q}return p}
function bAnim(rem){
  const c=$('#bCircle'),p=bs.phase,full=(p===0||p===1)?1:.45;
  c.dataset.p=p;
  if(bs.shown<0){const start=p===0?.45:p===2?1:full;c.style.transition='none';c.style.transform='scale('+start+')';void c.offsetWidth}
  c.style.transition='transform '+rem+'s linear';c.style.transform='scale('+full+')';
}
function bTick(){
  if(!st||st.mode!=='breathe')return;
  const now=Date.now();let g=0;
  while(now>=bs.endAt&&g++<8){bs.phase=bNext(bs.phase);bs.endAt+=bs.dur[bs.phase]*1000}
  $('#breathPhase').textContent=BL[bs.phase];
  $('#breathCount').textContent=Math.max(1,Math.ceil((bs.endAt-now)/1000));
  if(bs.shown!==bs.phase){bAnim(Math.max(.1,(bs.endAt-now)/1000));bs.shown=bs.phase}
}
function render(){
  if(Date.now()-lastEdit>3000)sync();
  $('#dot').removeAttribute('style');
  const t=st.time.split(':');
  $('#clock').innerHTML=st.synced?t[0]+':'+t[1]+'<small>:'+t[2]+'</small>':'--:--';
  $('#date').textContent=st.synced?st.date:'Time not set yet';
  $('#next').textContent=NEXT_TXT[st.mode]||nextSunText();
  $('#countdown').textContent=countdownText();
  $('#orb').className='orb'+(st.mode==='winddown'?' wd':(st.mode==='breathe'?' breathe':''));
  $('#orb').style.setProperty('--p',st.manualOn?st.mbright/100:st.active?st.progress:0);
  $('#live').hidden=!(st.active&&!st.manualOn);
  $('#liveT').textContent=(MODE_NAME[st.mode]||'Running')+(st.mode==='sunrise'||st.mode==='winddown'||st.mode==='nap_wake'?' '+Math.round(st.progress*100)+'%':'');

  const on=st.manualOn;
  $('#manualOn').hidden=on;$('#manualOff').hidden=!on;
  $('#lightState').className='statebar'+(on||st.active?' on':'');
  $('#lightStateT').textContent=on?'Light is ON (manual)':(st.active?(MODE_NAME[st.mode]||'Lamp')+' is running':'Light is off');
  $('#manualHint').textContent=on?'Turn light off switches the lamp off and returns it to its normal schedule. Colour and brightness changes apply instantly.':'Turn light on lights the lamp with the colour and brightness above. It stays on until you turn it off.';

  $('#dUptime').textContent=st.uptime;$('#dHeap').textContent=st.heap;$('#dReset').textContent=st.resetReason;
  $('#dClients').textContent=st.clients;$('#dSsid').textContent=st.ssid;$('#apNameHelp').textContent=st.ssid;
  $('#pillT').textContent=st.clients>0?('Online, '+st.clients+' connected'):'Online';

  $$('.mode').forEach(b=>b.classList.toggle('on',b.dataset.m===modeKey(st.mode)||b.dataset.m===openCard));
  ['Breathe','Focus','Candle','Nap','Party'].forEach(k=>{const kk=k.toLowerCase();$('#c'+k).hidden=!(modeKey(st.mode)===kk||openCard===kk)});
  if(st.mode==='breathe'){
    const endAt=Date.now()+st.bleft;
    if(bs.shown<0||st.breathPhase!==bs.phase||Math.abs(endAt-bs.endAt)>700){bs.phase=st.breathPhase;bs.endAt=endAt;bs.shown=-1}
    bs.dur=st.bdur;
    $$('#breathPresets button').forEach((b,i)=>b.classList.toggle('on',i===st.breathPreset));
    let h='The lamp brightens as you breathe in and fades as you breathe out.';
    if(st.bCue)h+=' Colours: blue = in, purple = hold, amber = out.';
    h+=(st.hasBuzz&&st.cues)?' Buzzer: rising chirp = in, falling chirp = out, tick = hold.':' Add a buzzer in Settings for sound cues.';
    $('#breathHint').textContent=h;
    bTick();
  }else bs.shown=-1;
  if(st.mode==='focus')$$('#focusColors button').forEach((b,i)=>b.classList.toggle('on',i===st.focusColorIdx));
  const napRun=(st.mode==='nap_dim'||st.mode==='nap_wake');
  $('#startNap').hidden=napRun;$('#stopNap').hidden=!napRun;
  $('#napInfo').textContent='The lamp dims low for your nap, then a '+st.nWake+'-minute gentle sunrise wakes you'+(st.hasBuzz&&st.cues?', followed by a chime.':'.');
}
async function poll(){
  let d;try{d=await api('/api/state');fails=0}catch(e){if(++fails>=2){$('#pillT').textContent='Offline';$('#dot').style.background='#E5484D';$('#dot').style.boxShadow='0 0 0 4px rgba(229,72,77,.18)'}return}
  st=d;render();
}

/* ---------- wiring ---------- */
['ramp','hold','bright'].forEach(i=>$('#'+i).addEventListener('input',()=>{labels();later('s',saveSettings)}));
$('#wake').addEventListener('input',()=>later('s',saveSettings,700));
$('#en').addEventListener('change',()=>later('s',saveSettings,100));
$('#buzzer').addEventListener('change',()=>later('s',saveSettings,100));
['wdDur','wdBright'].forEach(i=>$('#'+i).addEventListener('input',()=>{labels();later('w',saveWd)}));
$('#wdStart').addEventListener('input',()=>later('w',saveWd,700));
$('#wdEn').addEventListener('change',()=>later('w',saveWd,100));
$('#mb').addEventListener('input',()=>{labels();later('m',()=>{if(st&&st.manualOn)sendManual(true);else api('/api/cfg',{mb:$('#mb').value}).catch(fail)})});
$('#ultra').addEventListener('change',()=>later('m',()=>{if(st&&st.manualOn)sendManual(true);else api('/api/cfg',{ultra:$('#ultra').checked?1:0}).catch(fail)},100));
const sw=$('#sws');COLS.forEach(c=>{const b=document.createElement('button');b.style.background=c;b.dataset.c=c.toLowerCase();b.setAttribute('aria-label','Colour '+c);
  b.onclick=()=>{mcolor=c.toLowerCase();markSw();if(st&&st.manualOn)sendManual(true)};sw.append(b)});
const cp=document.createElement('input');cp.type='color';cp.value='#ffb26b';cp.setAttribute('aria-label','Custom colour');
cp.oninput=()=>{mcolor=cp.value;markSw();later('m',()=>{if(st&&st.manualOn)sendManual(true)},200)};sw.append(cp);
$('#manualOn').onclick=()=>sendManual(true);
$('#manualOff').onclick=()=>sendManual(false);
$('#preview').onclick=()=>api('/api/preview',{}).then(()=>{toast('Previewing sunrise');poll()}).catch(fail);
$('#previewWd').onclick=()=>api('/api/previewwd',{}).then(()=>{toast('Previewing wind-down');poll()}).catch(fail);
$('#stop').onclick=()=>api('/api/stop',{}).then(()=>{toast('Stopped');poll()}).catch(fail);
$('#buzzTest').onclick=()=>api('/api/buzzertest',{t:0}).then(r=>toast(r.ok?'Chime playing':'Switch on "Buzzer connected" in Settings first')).catch(fail);
$('#setTime').onclick=()=>api('/api/time',{epoch:Math.floor(Date.now()/1000),tz:tzNow()}).then(()=>{toast('Time set');poll()}).catch(fail);

$$('.mode').forEach(b=>b.onclick=()=>{
  const m=b.dataset.m;
  if(m==='nap'){openCard='nap';if(st)render();return}
  openCard=null;api('/api/mode',{m}).then(poll).catch(fail);
});
const bp=$('#breathPresets');BN.forEach((n,i)=>{const b=document.createElement('button');b.textContent=n;b.onclick=()=>api('/api/breathpreset',{i}).then(poll).catch(fail);bp.append(b)});
const fc=$('#focusColors');['Warm','Neutral','Cool'].forEach((n,i)=>{const b=document.createElement('button');b.textContent=n;b.onclick=()=>api('/api/focuscolor',{i}).then(poll).catch(fail);fc.append(b)});
$('#focusB').addEventListener('input',()=>{labels();later('f',()=>api('/api/focusbright',{b:$('#focusB').value}))});
$('#stopBreathe').onclick=$('#stopFocus').onclick=$('#stopCandle').onclick=$('#stopParty').onclick=()=>api('/api/stop',{}).then(poll).catch(fail);
$('#napLen').addEventListener('input',()=>{labels();later('n',()=>api('/api/cfg',{nap:$('#napLen').value}))});
$('#startNap').onclick=()=>api('/api/nap',{min:$('#napLen').value}).then(()=>{toast('Nap started');poll()}).catch(fail);
$('#stopNap').onclick=()=>api('/api/stop',{}).then(poll).catch(fail);
$('#partySpd').addEventListener('input',()=>{labels();later('p',()=>api('/api/partyspeed',{s:$('#partySpd').value}))});

buildCfg();
poll();setInterval(poll,1200);setInterval(bTick,150);
</script></body></html>)HTMLDOC";

const char MANIFEST_JSON[] PROGMEM = R"HTMLDOC({
"name":"Sunrise Lamp","short_name":"Sunrise","start_url":"/","scope":"/","display":"standalone",
"background_color":"#ffffff","theme_color":"#ffffff",
"icons":[{"src":"/icon.png","sizes":"192x192","type":"image/png","purpose":"any"}]
})HTMLDOC";

// ---------- time ----------
bool timeValid() { return time(nullptr) > 1735689600; }

// ---------- settings persistence ----------
void loadAll() {
  prefs.begin("sunrise", false);
  S.wake=prefs.getUShort("wake",390); S.ramp=prefs.getUChar("ramp",25); S.hold=prefs.getUChar("hold",10);
  S.bright=prefs.getUChar("bright",70); S.days=prefs.getUChar("days",127); S.en=prefs.getBool("en",true);
  S.buzzer=prefs.getBool("buzz",true);
  S.wdStart=prefs.getUShort("wds",1320); S.wdDuration=prefs.getUChar("wdd",30); S.wdBright=prefs.getUChar("wdb",45);
  S.wdDays=prefs.getUChar("wddays",127); S.wdEn=prefs.getBool("wden",false);
  S.tz=prefs.getShort("tz",0);

  M.hasBuzz=prefs.getBool("hasbuz",false); M.cues=prefs.getBool("cues",true);
  M.bBright=prefs.getUChar("bbr",60); M.bColor=prefs.getUChar("bcol",0); M.bCue=prefs.getBool("bcc",true); M.bAuto=prefs.getUChar("bao",5);
  for(int i=0;i<4;i++){ char k[4]; snprintf(k,sizeof k,"bc%d",i); M.bc[i]=prefs.getUChar(k,M.bc[i]); }
  M.fAuto=prefs.getUChar("fao",0);
  M.cWarm=prefs.getUChar("cwm",1); M.cBright=prefs.getUChar("cbr",75); M.cFlicker=prefs.getUChar("cfl",5); M.cAuto=prefs.getUChar("cao",0);
  M.nDim=prefs.getUChar("ndl",7); M.nWake=prefs.getUChar("nwk",3);
  M.pPal=prefs.getUChar("ppal",0); M.pBright=prefs.getUChar("pbr",70); M.pAuto=prefs.getUChar("pao",0);
  breathPresetIdx=constrain(prefs.getUChar("bpre",0),0,3);
  focusColorIdx=constrain(prefs.getUChar("fcol",1),0,2); focusBright=prefs.getUChar("fbr",70);
  partySpeed=prefs.getUChar("psp",4); napDuration=prefs.getUChar("nap",20);
}
void saveSunSettings(){prefs.putUShort("wake",S.wake);prefs.putUChar("ramp",S.ramp);prefs.putUChar("hold",S.hold);prefs.putUChar("bright",S.bright);prefs.putUChar("days",S.days);prefs.putBool("en",S.en);prefs.putBool("buzz",S.buzzer);}
void saveWdSettings(){prefs.putUShort("wds",S.wdStart);prefs.putUChar("wdd",S.wdDuration);prefs.putUChar("wdb",S.wdBright);prefs.putUChar("wddays",S.wdDays);prefs.putBool("wden",S.wdEn);}
void saveModeCfg(){
  prefs.putBool("hasbuz",M.hasBuzz); prefs.putBool("cues",M.cues);
  prefs.putUChar("bbr",M.bBright); prefs.putUChar("bcol",M.bColor); prefs.putBool("bcc",M.bCue); prefs.putUChar("bao",M.bAuto);
  for(int i=0;i<4;i++){ char k[4]; snprintf(k,sizeof k,"bc%d",i); prefs.putUChar(k,M.bc[i]); }
  prefs.putUChar("fao",M.fAuto);
  prefs.putUChar("cwm",M.cWarm); prefs.putUChar("cbr",M.cBright); prefs.putUChar("cfl",M.cFlicker); prefs.putUChar("cao",M.cAuto);
  prefs.putUChar("ndl",M.nDim); prefs.putUChar("nwk",M.nWake);
  prefs.putUChar("ppal",M.pPal); prefs.putUChar("pbr",M.pBright); prefs.putUChar("pao",M.pAuto);
  prefs.putUChar("bpre",breathPresetIdx); prefs.putUChar("fcol",focusColorIdx); prefs.putUChar("fbr",focusBright);
  prefs.putUChar("psp",partySpeed); prefs.putUChar("nap",(uint8_t)napDuration);
}

// ---------- colour curves ----------
const KF SUN_KF[] = { {0.00f,0,0,0},{0.12f,30,0,0},{0.35f,170,18,0},{0.60f,255,80,0},{0.85f,255,150,40},{1.00f,255,205,130} };
CRGB sunColor(float p){
  p=constrain(p,0.0f,1.0f);
  for(int i=0;i<5;i++) if(p<=SUN_KF[i+1].p){
    float u=(p-SUN_KF[i].p)/(SUN_KF[i+1].p-SUN_KF[i].p);
    return CRGB(SUN_KF[i].r+(SUN_KF[i+1].r-SUN_KF[i].r)*u, SUN_KF[i].g+(SUN_KF[i+1].g-SUN_KF[i].g)*u, SUN_KF[i].b+(SUN_KF[i+1].b-SUN_KF[i].b)*u);
  }
  return CRGB(SUN_KF[5].r,SUN_KF[5].g,SUN_KF[5].b);
}
CRGB windDownColor(){ return CRGB(255,190,120); }

// ---------- sounds ----------
// ids: 0 wake chime, 1 breathe-in cue, 2 breathe-out cue, 3 hold tick, 4 timer finished
void playSound(uint8_t id){
  if(!M.hasBuzz) return;
  if(chimePlaying && seqPtr==SEQ_WAKE && id!=0) return;   // never cut off the wake-up chime
  switch(id){
    case 1:  seqPtr=SEQ_IN;   seqLen=sizeof(SEQ_IN)/sizeof(SEQ_IN[0]);     break;
    case 2:  seqPtr=SEQ_OUT;  seqLen=sizeof(SEQ_OUT)/sizeof(SEQ_OUT[0]);   break;
    case 3:  seqPtr=SEQ_HOLD; seqLen=sizeof(SEQ_HOLD)/sizeof(SEQ_HOLD[0]); break;
    case 4:  seqPtr=SEQ_DONE; seqLen=sizeof(SEQ_DONE)/sizeof(SEQ_DONE[0]); break;
    default: seqPtr=SEQ_WAKE; seqLen=sizeof(SEQ_WAKE)/sizeof(SEQ_WAKE[0]); break;
  }
  chimePlaying=true; chimeIdx=0; chimeNextAt=millis();
}
void triggerChime(){ playSound(0); }
void updateBuzzer(){
  if(!chimePlaying) return;
  if(!M.hasBuzz){ chimePlaying=false; noTone(BUZZER_PIN); return; }
  if(millis()<chimeNextAt) return;
  if(chimeIdx>=seqLen){ chimePlaying=false; noTone(BUZZER_PIN); return; }
  const ChimeStep &s=seqPtr[chimeIdx];
  if(s.freq>0) tone(BUZZER_PIN,s.freq,s.dur); else noTone(BUZZER_PIN);
  chimeNextAt=millis()+s.dur+s.gap; chimeIdx++;
}

// ---------- schedules ----------
void updateSunrise(){
  sunActive=false; sunProgress=0; sunFade=1;
  if(mode==PREVIEW_SUN){ float p=(millis()-previewStart)/20000.0f; if(p>=1.0f) mode=AUTO; else {sunActive=true;sunProgress=p;return;} }
  if(mode==PREVIEW_WD) return;
  if(!S.en || !timeValid()) return;
  time_t now=time(nullptr); struct tm t; localtime_r(&now,&t);
  long nowS=t.tm_hour*3600L+t.tm_min*60L+t.tm_sec;
  long rampS=S.ramp*60L, holdS=S.hold*60L, wakeS=S.wake*60L;
  long startS=((wakeS-rampS)%86400+86400)%86400;
  long el=((nowS-startS)%86400+86400)%86400;
  if(el>=rampS+holdS) return;
  time_t startT=now-el; time_t wakeT=startT+rampS; struct tm w; localtime_r(&wakeT,&w);
  if(!(S.days&(1<<((w.tm_wday+6)%7)))) return;
  if(dismissedSun==startT) return;
  // the alarm takes over if a mode/manual light was left running when the sunrise begins
  if(mode!=AUTO){ if(el<5){ mode=AUTO; manualOn=false; } else return; }
  curSunStart=startT; sunActive=true;
  sunProgress = el<rampS ? (float)el/rampS : 1.0f;
  if(el>=rampS){ long left=rampS+holdS-el; if(left<30) sunFade=left/30.0f; }   // fade only after the ramp
  if(S.buzzer && el>=rampS-1 && chimedStart!=startT){ chimedStart=startT; triggerChime(); }
}
void updateWindDown(){
  wdActive=false; wdProgress=0;
  if(mode==PREVIEW_WD){ float p=(millis()-previewStart)/20000.0f; if(p>=1.0f) mode=AUTO; else {wdActive=true;wdProgress=p;return;} }
  if(mode!=AUTO) return;
  if(!S.wdEn || !timeValid()) return;
  time_t now=time(nullptr); struct tm t; localtime_r(&now,&t);
  long nowS=t.tm_hour*3600L+t.tm_min*60L+t.tm_sec;
  long durS=S.wdDuration*60L, startS=S.wdStart*60L;
  long el=((nowS-startS)%86400+86400)%86400;
  if(el>=durS) return;
  time_t startT=now-el; struct tm w; localtime_r(&startT,&w);
  if(!(S.wdDays&(1<<((w.tm_wday+6)%7)))) return;
  if(dismissedWd==startT) return;
  curWdStart=startT; wdActive=true;
  wdProgress=(float)el/durS;
}

// ---------- breathing pacer ----------
uint8_t breathDurSec(uint8_t phase){ return breathPresetIdx<3 ? BREATH_PRESETS[breathPresetIdx][phase] : M.bc[phase]; }

void breathCue(){
  if(!M.cues) return;
  playSound(breathPhase==0 ? 1 : (breathPhase==2 ? 2 : 3));
}
void startBreathing(){ breathPhase=0; breathPhaseStart=millis(); breathCue(); }
void advanceBreath(){
  for(uint8_t k=0;k<4;k++){ breathPhase=(breathPhase+1)&3; if(breathDurSec(breathPhase)>0) break; }
  breathPhaseStart=millis(); breathCue();
}
uint32_t breathLeftMs(){
  if(mode!=BREATHE) return 0;
  uint32_t d=(uint32_t)breathDurSec(breathPhase)*1000UL, el=millis()-breathPhaseStart;
  return el>=d ? 0 : d-el;
}
void updateBreathing(float &outLevel){
  uint32_t durMs=(uint32_t)breathDurSec(breathPhase)*1000UL;
  uint32_t el=millis()-breathPhaseStart;
  if(durMs==0 || el>=durMs){ advanceBreath(); el=0; durMs=(uint32_t)breathDurSec(breathPhase)*1000UL; }
  float u = durMs>0 ? constrain((float)el/durMs,0.0f,1.0f) : 1.0f;
  float floorL=0.12f;
  switch(breathPhase){
    case 0: outLevel = floorL + (1.0f-floorL)*u; break;            // inhale: floor -> full
    case 1: outLevel = 1.0f; break;                                  // hold full
    case 2: outLevel = 1.0f - (1.0f-floorL)*u; break;                // exhale: full -> floor
    default: outLevel = floorL; break;                               // hold floor
  }
}

// ---------- power nap ----------
long napDimSeconds(){ long d=(long)napDuration-(long)M.nWake; if(d<1) d=1; return d*60L; }
void updateNap(CRGB &c,uint8_t &b){
  uint32_t el=(millis()-napPhaseStart)/1000UL;
  if(mode==NAP_DIM){
    c=CRGB(255,180,110); b=(uint8_t)((uint16_t)M.nDim*255/100);
    if(el>=(uint32_t)napDimSeconds()){ mode=NAP_WAKE; napPhaseStart=millis(); napChimed=false; }
  } else if(mode==NAP_WAKE){
    float p=constrain((float)el/((float)M.nWake*60.0f),0.0f,1.0f);
    float p2=0.15f+0.85f*p;                      // start from a low glow, not from black
    c=sunColor(p2); b=(uint8_t)(p2*255.0f);
    if(p>=0.999f){
      if(!napChimed){ if(M.cues) playSound(0); napChimed=true; }
      if(el>=(uint32_t)M.nWake*60UL+30){ mode=AUTO; }
    }
  }
}

// ---------- auto-off timers for modes ----------
void checkAutoOff(){
  uint16_t mins=0;
  if(mode==BREATHE) mins=M.bAuto;
  else if(mode==FOCUS) mins=M.fAuto;
  else if(mode==CANDLE) mins=M.cAuto;
  else if(mode==PARTY) mins=M.pAuto;
  if(mins>0 && millis()-modeStartedAt >= (uint32_t)mins*60000UL){
    mode=AUTO;
    if(M.cues) playSound(4);
  }
}

// ---------- LEDs ----------
// Only talks to the strip when something changed (or once a second to heal glitches),
// which avoids needless flicker while WiFi is busy.
void showLeds(const CRGB &c,uint8_t b){
  static CRGB lc; static uint8_t lb=0; static uint32_t ls=0; static bool first=true;
  if(!first && c.r==lc.r && c.g==lc.g && c.b==lc.b && b==lb && millis()-ls<1000) return;
  first=false; lc=c; lb=b; ls=millis();
  fill_solid(leds,NUM_LEDS,c); FastLED.setBrightness(b); FastLED.show();
}

void render(){
  static uint32_t last=0; if(millis()-last<25) return; last=millis();
  updateSunrise(); updateWindDown(); updateBuzzer(); checkAutoOff();
  if(millis()<flashUntil){ showLeds(CRGB(0,255,0),beatsin8(20,40,120)); return; }

  CRGB c=CRGB::Black; uint8_t b=255;
  if(mode==MANUAL && manualOn){
    c=manualColor;
    if(ultraDim) b=2+(uint8_t)((uint16_t)manualBright*18/100);      // steady 2..20, no on/off pulsing
    else b=(uint8_t)((uint16_t)manualBright*255/100);
  } else if(mode==BREATHE){
    float level; updateBreathing(level);
    c = M.bCue ? PHASE_COL[breathPhase] : BREATH_BASE[M.bColor<5?M.bColor:0];
    b=(uint8_t)(level*((uint16_t)M.bBright*255/100));
  } else if(mode==FOCUS){
    c=FOCUS_COLORS[focusColorIdx]; b=(uint8_t)((uint16_t)focusBright*255/100);
  } else if(mode==CANDLE){
    uint8_t n=inoise8(millis()/3); int flick=(int)n-128;
    int base=(int)M.cBright*255/100;
    int spread=base*(int)M.cFlicker/12;
    c=CANDLE_COLORS[M.cWarm<3?M.cWarm:1];
    b=(uint8_t)constrain(base+flick*spread/128,20,255);
  } else if(mode==NAP_DIM || mode==NAP_WAKE){
    updateNap(c,b);
  } else if(mode==PARTY){
    partyHue += partySpeed;
    uint8_t h=partyHue;
    if(M.pPal==1) h=scale8(triwave8(partyHue),50);                  // warm: red -> yellow
    else if(M.pPal==2) h=(uint8_t)(120+scale8(triwave8(partyHue),100)); // cool: aqua -> purple
    c=CHSV(h,255,255); b=(uint8_t)((uint16_t)M.pBright*255/100);
  } else if(sunActive){ c=sunColor(sunProgress); b=(uint8_t)((uint16_t)S.bright*255/100*sunFade); }
  else if(wdActive){ c=windDownColor(); b=(uint8_t)(S.wdBright*(1.0f-wdProgress)*2.55f); }

  showLeds(c,b);
}

// ---------- diagnostics ----------
const char* resetReasonText(){
  switch(esp_reset_reason()){
    case ESP_RST_POWERON: return "Power-on";
    case ESP_RST_SW: return "Software reset";
    case ESP_RST_PANIC: return "Crash (panic)";
    case ESP_RST_INT_WDT: return "Watchdog (internal)";
    case ESP_RST_TASK_WDT: return "Watchdog (task)";
    case ESP_RST_WDT: return "Watchdog";
    case ESP_RST_BROWNOUT: return "Brownout (power dip)";
    case ESP_RST_DEEPSLEEP: return "Woke from sleep";
    default: return "Other / unknown";
  }
}

// ---------- HTTP handlers ----------
void sendOk(){ server.send(200,"application/json","{\"ok\":true}"); }

String currentModeStr(){
  if(mode==MANUAL && manualOn) return "manual";
  if(mode==BREATHE) return "breathe";
  if(mode==FOCUS) return "focus";
  if(mode==CANDLE) return "candle";
  if(mode==NAP_DIM) return "nap_dim";
  if(mode==NAP_WAKE) return "nap_wake";
  if(mode==PARTY) return "party";
  if(sunActive) return "sunrise";
  if(wdActive) return "winddown";
  return "off";
}

long secondsLeft(){
  if(mode==PREVIEW_SUN) return max(0L,(long)((1.0f-sunProgress)*20.0f));
  if(sunActive){ long rampS=S.ramp*60L; return max(0L,(long)((1.0f-sunProgress)*rampS)); }
  if(mode==NAP_DIM){ long el=(millis()-napPhaseStart)/1000; return max(0L,napDimSeconds()-el); }
  return 0;
}

// tiny JSON helpers
void jN(String &j,const char*k,long v){ j+=",\""; j+=k; j+="\":"; j+=v; }
void jB(String &j,const char*k,bool v){ j+=",\""; j+=k; j+="\":"; j+=(v?"true":"false"); }
void jS(String &j,const char*k,const char*v){ j+=",\""; j+=k; j+="\":\""; j+=v; j+="\""; }

void handleState(){
  bool tv=timeValid();
  char tb[12]="--:--:--", db[20]=""; int dow=0;
  if(tv){ time_t n=time(nullptr); struct tm t; localtime_r(&n,&t);
    strftime(tb,sizeof tb,"%H:%M:%S",&t); strftime(db,sizeof db,"%a, %d %b",&t); dow=(t.tm_wday+6)%7; }
  char hx[8]; snprintf(hx,sizeof hx,"#%02x%02x%02x",manualColor.r,manualColor.g,manualColor.b);
  float prog = sunActive?sunProgress:(wdActive?wdProgress:(mode==NAP_WAKE?constrain((float)((millis()-napPhaseStart)/1000)/(M.nWake*60.0f),0.0f,1.0f):0));
  bool active=(sunActive||wdActive||mode==BREATHE||mode==FOCUS||mode==CANDLE||mode==NAP_DIM||mode==NAP_WAKE||mode==PARTY);
  String j; j.reserve(2600);
  j="{\"synced\":"; j+=(tv?"true":"false");
  jS(j,"time",tb); jS(j,"date",db); jN(j,"dow",dow);
  jB(j,"active",active); jS(j,"mode",currentModeStr().c_str());
  j+=",\"progress\":"; j+=String(prog,3);
  jN(j,"secLeft",secondsLeft());
  jN(j,"wake",S.wake); jN(j,"ramp",S.ramp); jN(j,"hold",S.hold); jN(j,"bright",S.bright); jN(j,"days",S.days);
  jB(j,"en",S.en); jB(j,"buzzer",S.buzzer);
  jN(j,"wdStart",S.wdStart); jN(j,"wdDuration",S.wdDuration); jN(j,"wdBright",S.wdBright); jN(j,"wdDays",S.wdDays); jB(j,"wdEn",S.wdEn);
  jB(j,"manualOn",mode==MANUAL&&manualOn); jS(j,"mcolor",hx); jN(j,"mbright",manualBright); jB(j,"ultraDim",ultraDim);
  jN(j,"breathPreset",breathPresetIdx); jN(j,"breathPhase",breathPhase); jN(j,"bleft",breathLeftMs());
  j+=",\"bdur\":["; for(int i=0;i<4;i++){ if(i) j+=","; j+=(long)breathDurSec(i); } j+="]";
  jN(j,"focusColorIdx",focusColorIdx); jN(j,"focusBright",focusBright);
  jN(j,"napDuration",napDuration); jN(j,"partySpeed",partySpeed);
  jB(j,"hasBuzz",M.hasBuzz); jN(j,"buzzPin",BUZZER_PIN); jB(j,"cues",M.cues);
  jN(j,"bBright",M.bBright); jN(j,"bColor",M.bColor); jB(j,"bCue",M.bCue); jN(j,"bAuto",M.bAuto);
  jN(j,"bc0",M.bc[0]); jN(j,"bc1",M.bc[1]); jN(j,"bc2",M.bc[2]); jN(j,"bc3",M.bc[3]);
  jN(j,"fAuto",M.fAuto);
  jN(j,"cWarm",M.cWarm); jN(j,"cBright",M.cBright); jN(j,"cFlicker",M.cFlicker); jN(j,"cAuto",M.cAuto);
  jN(j,"nDim",M.nDim); jN(j,"nWake",M.nWake);
  jN(j,"pPal",M.pPal); jN(j,"pBright",M.pBright); jN(j,"pAuto",M.pAuto);
  { uint32_t s=millis()/1000; char u[24]; snprintf(u,sizeof u,"%luh %lum",(unsigned long)(s/3600),(unsigned long)((s%3600)/60)); jS(j,"uptime",u); }
  { char hb[16]; snprintf(hb,sizeof hb,"%u KB",(unsigned)(ESP.getFreeHeap()/1024)); jS(j,"heap",hb); }
  jS(j,"resetReason",resetReasonText());
  jN(j,"clients",WiFi.softAPgetStationNum());
  jS(j,"ssid",AP_NAME);
  j+="}";
  server.send(200,"application/json",j);
}

void handleSettings(){
  if(server.hasArg("wake")) S.wake=constrain(server.arg("wake").toInt(),0,1439);
  if(server.hasArg("ramp")) S.ramp=constrain(server.arg("ramp").toInt(),5,60);
  if(server.hasArg("hold")) S.hold=constrain(server.arg("hold").toInt(),0,60);
  if(server.hasArg("bright")) S.bright=constrain(server.arg("bright").toInt(),5,100);
  if(server.hasArg("days")) S.days=constrain(server.arg("days").toInt(),0,127);
  if(server.hasArg("en")) S.en=server.arg("en").toInt()!=0;
  if(server.hasArg("buzzer")) S.buzzer=server.arg("buzzer").toInt()!=0;
  saveSunSettings(); sendOk();
}
void handleWindDown(){
  if(server.hasArg("wdStart")) S.wdStart=constrain(server.arg("wdStart").toInt(),0,1439);
  if(server.hasArg("wdDuration")) S.wdDuration=constrain(server.arg("wdDuration").toInt(),5,90);
  if(server.hasArg("wdBright")) S.wdBright=constrain(server.arg("wdBright").toInt(),5,100);
  if(server.hasArg("wdDays")) S.wdDays=constrain(server.arg("wdDays").toInt(),0,127);
  if(server.hasArg("wdEn")) S.wdEn=server.arg("wdEn").toInt()!=0;
  saveWdSettings(); sendOk();
}
void handleManual(){
  bool on=server.arg("on").toInt()!=0;
  if(server.hasArg("color")){ uint32_t v=strtoul(server.arg("color").c_str(),nullptr,16); manualColor=CRGB((v>>16)&255,(v>>8)&255,v&255); }
  if(server.hasArg("bright")) manualBright=constrain(server.arg("bright").toInt(),1,100);
  if(server.hasArg("ultra")) ultraDim=server.arg("ultra").toInt()!=0;
  manualOn=on; mode=on?MANUAL:AUTO; sendOk();
}
void handlePreviewSun(){ manualOn=false; mode=PREVIEW_SUN; previewStart=millis(); sendOk(); }
void handlePreviewWd(){ manualOn=false; mode=PREVIEW_WD; previewStart=millis(); sendOk(); }
void handleStop(){
  if(mode==PREVIEW_SUN||mode==PREVIEW_WD){ mode=AUTO; }
  else if(mode==MANUAL||mode==BREATHE||mode==FOCUS||mode==CANDLE||mode==NAP_DIM||mode==NAP_WAKE||mode==PARTY){ mode=AUTO; manualOn=false; }
  else if(sunActive) dismissedSun=curSunStart;
  else if(wdActive) dismissedWd=curWdStart;
  sendOk();
}
void handleTime(){
  if(server.hasArg("tz")){ S.tz=constrain(server.arg("tz").toInt(),-720,840); prefs.putShort("tz",S.tz); }
  if(server.hasArg("epoch")){
    long epoch=server.arg("epoch").toInt()+(long)S.tz*60;
    struct timeval tv; tv.tv_sec=(time_t)epoch; tv.tv_usec=0; settimeofday(&tv,nullptr);
    flashUntil=millis()+1500;
  }
  sendOk();
}
void handleBuzzTest(){
  if(!M.hasBuzz){ server.send(200,"application/json","{\"ok\":false}"); return; }
  int t=server.hasArg("t")?server.arg("t").toInt():0;
  playSound(t<0||t>4?0:(uint8_t)t);
  sendOk();
}

void handleMode(){
  String m=server.arg("m"); manualOn=false;
  if(m=="breathe"){ mode=BREATHE; startBreathing(); modeStartedAt=millis(); }
  else if(m=="focus"){ mode=FOCUS; modeStartedAt=millis(); }
  else if(m=="candle"){ mode=CANDLE; modeStartedAt=millis(); }
  else if(m=="party"){ mode=PARTY; modeStartedAt=millis(); }
  sendOk();
}
void handleBreathPreset(){
  if(server.hasArg("i")) breathPresetIdx=constrain(server.arg("i").toInt(),0,3);
  if(mode==BREATHE) startBreathing(); else { breathPhase=0; breathPhaseStart=millis(); }
  saveModeCfg(); sendOk();
}
void handleFocusColor(){ if(server.hasArg("i")) focusColorIdx=constrain(server.arg("i").toInt(),0,2); saveModeCfg(); sendOk(); }
void handleFocusBright(){ if(server.hasArg("b")) focusBright=constrain(server.arg("b").toInt(),10,100); saveModeCfg(); sendOk(); }
void handlePartySpeed(){ if(server.hasArg("s")) partySpeed=constrain(server.arg("s").toInt(),1,10); saveModeCfg(); sendOk(); }
void handleNap(){
  if(server.hasArg("min")) napDuration=constrain(server.arg("min").toInt(),5,60);
  manualOn=false; mode=NAP_DIM; napPhaseStart=millis(); napChimed=false;
  saveModeCfg(); sendOk();
}

#define ARG_NUM(name,var,lo,hi) if(server.hasArg(name)) var=constrain(server.arg(name).toInt(),lo,hi)
#define ARG_BOOL(name,var) if(server.hasArg(name)) var=(server.arg(name).toInt()!=0)
// one endpoint for every customisable value on the Settings tab
void handleCfg(){
  ARG_BOOL("hasBuzz",M.hasBuzz); ARG_BOOL("cues",M.cues);
  ARG_NUM("bBright",M.bBright,10,100); ARG_NUM("bColor",M.bColor,0,4); ARG_BOOL("bCue",M.bCue); ARG_NUM("bAuto",M.bAuto,0,30);
  for(int i=0;i<4;i++){ char k[4]; snprintf(k,sizeof k,"bc%d",i); if(server.hasArg(k)) M.bc[i]=constrain(server.arg(k).toInt(),(i==0||i==2)?1:0,15); }
  ARG_NUM("fAuto",M.fAuto,0,120);
  ARG_NUM("cWarm",M.cWarm,0,2); ARG_NUM("cBright",M.cBright,10,100); ARG_NUM("cFlicker",M.cFlicker,1,10); ARG_NUM("cAuto",M.cAuto,0,120);
  ARG_NUM("nDim",M.nDim,2,30); ARG_NUM("nWake",M.nWake,1,10);
  ARG_NUM("pPal",M.pPal,0,2); ARG_NUM("pBright",M.pBright,10,100); ARG_NUM("pAuto",M.pAuto,0,60);
  ARG_NUM("mb",manualBright,1,100); ARG_BOOL("ultra",ultraDim);
  ARG_NUM("nap",napDuration,5,60);
  if(!M.hasBuzz){ chimePlaying=false; noTone(BUZZER_PIN); }
  saveModeCfg(); sendOk();
}

void handleNotFound(){ server.sendHeader("Location","http://192.168.4.1/",true); server.send(302,"text/plain",""); }

void setupRoutes(){
  server.on("/",HTTP_GET,[](){ server.sendHeader("Cache-Control","no-cache"); server.send_P(200,"text/html",INDEX_HTML); });
  server.on("/manifest.json",HTTP_GET,[](){ server.send_P(200,"application/manifest+json",MANIFEST_JSON); });
  server.on("/icon.png",HTTP_GET,[](){ server.sendHeader("Cache-Control","max-age=86400"); server.send_P(200,"image/png",(PGM_P)ICON_PNG,sizeof(ICON_PNG)); });
  server.on("/api/state",HTTP_GET,handleState);
  server.on("/api/settings",HTTP_POST,handleSettings);
  server.on("/api/winddown",HTTP_POST,handleWindDown);
  server.on("/api/manual",HTTP_POST,handleManual);
  server.on("/api/preview",HTTP_POST,handlePreviewSun);
  server.on("/api/previewwd",HTTP_POST,handlePreviewWd);
  server.on("/api/stop",HTTP_POST,handleStop);
  server.on("/api/time",HTTP_POST,handleTime);
  server.on("/api/buzzertest",HTTP_POST,handleBuzzTest);
  server.on("/api/mode",HTTP_POST,handleMode);
  server.on("/api/breathpreset",HTTP_POST,handleBreathPreset);
  server.on("/api/focuscolor",HTTP_POST,handleFocusColor);
  server.on("/api/focusbright",HTTP_POST,handleFocusBright);
  server.on("/api/partyspeed",HTTP_POST,handlePartySpeed);
  server.on("/api/nap",HTTP_POST,handleNap);
  server.on("/api/cfg",HTTP_POST,handleCfg);
  server.onNotFound(handleNotFound);
  server.begin();
}

// ---------- main ----------
void setup(){
  Serial.begin(115200);
  FastLED.addLeds<LED_TYPE,LED_PIN,COLOR_ORDER>(leds,NUM_LEDS).setCorrection(TypicalLEDStrip);
  FastLED.setMaxPowerInVoltsAndMilliamps(5,MAX_MA);
  FastLED.setDither(BINARY_DITHER);
  FastLED.clear(true);
  pinMode(BUZZER_PIN,OUTPUT); noTone(BUZZER_PIN);
  loadAll();

  WiFi.mode(WIFI_AP);
  if(strlen(AP_PASS)>=8) WiFi.softAP(AP_NAME,AP_PASS); else WiFi.softAP(AP_NAME);
  delay(100);
  dns.start(53,"*",WiFi.softAPIP());
  Serial.printf("Hotspot '%s' up. Connect your phone to it, then open http://%s\n",AP_NAME,WiFi.softAPIP().toString().c_str());

  setupRoutes();
}

void loop(){
  server.handleClient();
  dns.processNextRequest();
  render();
}
