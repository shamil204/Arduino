#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <DNSServer.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <Preferences.h>

#define WIFI_CHANNEL 6   // Keep 6 to match your pods right now (or set both Hub & Pods to 11)
#define NUM_HOLES 4      // 4 buttons per pod

const char* AP_SSID = "MOLE-SMASH-ARCADE";
const char* AP_PASS = "12345678";
const char* CUSTOM_URL = "http://molesmash.com";

uint8_t p1Address[] = {0xF4, 0x65, 0x0B, 0x57, 0x7D, 0xB8};
uint8_t p2Address[] = {0xF4, 0x65, 0x0B, 0x56, 0xE0, 0xEC};

struct __attribute__((packed)) CommandPacket {
  uint8_t msgType;      // 1: SPAWN_MOLE / LISTEN, 2: CLEAR_ALL, 4: KEEPALIVE, 5: VICTORY_CHASE
  uint8_t moleId;
  uint8_t targetButton;
  uint8_t colorCode;    // 0: green, 1: blue, 2: yellow, 3: red (BOMB)
  uint16_t timeoutMs;
};

struct __attribute__((packed)) ResultPacket {
  uint8_t player;
  uint8_t moleId;
  uint8_t buttonPressed;
  bool isCorrect;
  uint32_t reactionMs;
};

// Defined here (above all functions) so arduino-cli's auto-generated prototype for runWebCmd compiles cleanly
struct WebCmd { uint8_t type; uint8_t a; uint8_t b; };   // 1 ready, 2 select, 3 toggle, 4 reset

CommandPacket cmdOut;
DNSServer dnsServer;
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
Preferences prefs;

// Per-client iOS captive portal tracking
IPAddress authIPs[8];
uint8_t authCount = 0;

bool isClientAuth(IPAddress ip) {
  for (uint8_t i = 0; i < authCount; i++) {
    if (authIPs[i] == ip) return true;
  }
  return false;
}

void markClientAuth(IPAddress ip) {
  if (isClientAuth(ip)) return;
  authIPs[authCount % 8] = ip;
  authCount++;
}

const char IOS_SUCCESS_HTML[] PROGMEM =
  "<HTML><HEAD><TITLE>Success</TITLE></HEAD><BODY>Success</BODY></HTML>";

const char IOS_LANDING_HTML[] PROGMEM = R"rawliteral(
<!doctype html>
<html>
<head>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Arcade Wi-Fi</title>
  <style>
    body {
      margin: 0; height: 100vh; display: flex; flex-direction: column;
      align-items: center; justify-content: center; text-align: center;
      background: #141a15; color: #fff; font-family: -apple-system, sans-serif; padding: 24px;
    }
    button {
      font-size: 22px; font-weight: 800; padding: 18px 32px; border-radius: 14px;
      border: 3px solid #f5b82e; background: #39ff7a; color: #062410; cursor: pointer;
    }
    #msg { margin-top: 22px; font-size: 18px; line-height: 1.5; color: #ffd97d; max-width: 340px; }
  </style>
</head>
<body>
  <button id="play">1. UNLOCK WI-FI</button>
  <div id="msg">Tap above so iOS keeps Wi-Fi connected, then tap <b>Done</b> and open <b>Safari</b> to <b>molesmash.com</b></div>
  <script>
    document.getElementById('play').addEventListener('click', async () => {
      const btn = document.getElementById('play');
      btn.textContent = 'UNLOCKING...';
      try {
        await fetch('http://192.168.4.1/hotspot-detect.html?auth=1', { mode: 'no-cors' });
        btn.style.background = '#38bdf8';
        btn.textContent = 'WI-FI UNLOCKED!';
        document.getElementById('msg').innerHTML =
          'Now tap <b>Done</b> in the top-right corner, open <b>Safari</b>, and go to <b>http://molesmash.com</b>!';
      } catch (e) {
        btn.textContent = 'RETRY';
      }
    });
  </script>
</body>
</html>
)rawliteral";

// ESP-NOW RX Ring Buffer
#define QSIZE 32
ResultPacket rxQueue[QSIZE];
volatile uint8_t qHead = 0, qTail = 0;

// Game Selection & State Machine
enum GameMode { GAME_MOLE = 0, GAME_MEMORY = 1 };
GameMode selectedGame = GAME_MOLE;

enum ScreenState {
  SCR_ATTRACT,
  SCR_COUNTDOWN,
  SCR_PLAYING,     // Mole Smash active
  SCR_MEM_SHOW,    // Memory game flashing sequence
  SCR_MEM_INPUT,   // Memory game 5.0s player repeat window
  SCR_TALLY,
  SCR_RESULTS
};
ScreenState screen = SCR_ATTRACT;

bool ready[3] = {false, false, false};
bool pSeen[3] = {false, false, false};
int score[3] = {0, 0, 0};
int streak[3] = {0, 0, 0};

struct PlayerStats {
  uint32_t sumMs;
  uint16_t hits;
  uint32_t bestMs;
  uint8_t bombs;
};
PlayerStats pStats[3];

// Mole Smash variables
uint8_t moleId = 0;
bool moleActive = false;
bool moleResolved = false;
uint8_t curTarget = 0;
uint8_t curColor = 0;
uint16_t curTimeout = 1350;

// Memory Game variables
uint8_t memRound = 0;
const uint8_t MEM_MAX_ROUNDS = 5;
uint8_t memSeq[10];
uint8_t memLen = 0;
uint8_t memShowIdx = 0;
bool memShowLit = false;
unsigned long memStepTimer = 0;
unsigned long memInputDeadline = 0;
uint8_t memPlayerPos[3] = {0, 0, 0};
bool memPlayerDone[3] = {false, false, false};
bool memPlayerFailed[3] = {false, false, false};
uint32_t memFinishMs[3] = {0, 0, 0};

unsigned long stateTimer = 0;
unsigned long resultsHardDeadline = 0;
unsigned long matchEndTime = 0;
unsigned long nextMoleTime = 0;
unsigned long moleLitTime = 0;
unsigned long lastKeepAlive = 0;
unsigned long lastMenuPressMs[3] = {0, 0, 0};
unsigned long lastGameSwitchMs = 0;

struct NameEntry {
  bool active;
  bool done;
  uint8_t player;
  uint8_t letters[3];
  uint8_t pos;
  int finalScore;
  uint32_t bestMs;
} nameEntry = {false, false, 1, {0, 0, 0}, 0, 0, 0};

struct HighScore {
  char name[4];
  int score;
  uint32_t bestMs;
};
HighScore leaderboard[8];
uint8_t lbCount = 0;

const char* COLOR_NAMES[4] = {"green", "blue", "yellow", "red"};
const int COLOR_POINTS[4] = {3, 3, 3, -6};
const char* TAUNTS[5] = {"TOO SLOW!", "CATCH ME!", "WAKE UP!", "OVER HERE!", "TRY ME!"};
const char* BOMB_TAUNTS[3] = {"MWAHAHA!", "FREE PTS!", "HIT ME!"};

// ---- Embedded Arcade Dashboard HTML ----
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="apple-mobile-web-app-status-bar-style" content="black-translucent">
<title>ARCADE DUO // MOLE & MEMORY</title>
<style>
:root{
  --wood:#3a1f0d;--wood-dark:#211005;--brass:#f5b82e;
  --turf-hi:#3c8d2f;--turf-lo:#1c4d16;
  --p1:#00d4ff;--p2:#ff3e8a;--ok:#39ff7a;--bomb:#ff2e43;
}
*{box-sizing:border-box;user-select:none}
body{
  margin:0;height:100svh;overflow:hidden;display:flex;flex-direction:column;
  background:radial-gradient(ellipse at 50% 45%,var(--turf-hi) 0%,#26611d 55%,var(--turf-lo) 100%);
  color:#fff;font-family:"Impact","Arial Black","Trebuchet MS",sans-serif;
  border:12px solid var(--wood);box-shadow:inset 0 0 80px #000b;
  padding:env(safe-area-inset-top) env(safe-area-inset-right) env(safe-area-inset-bottom) env(safe-area-inset-left);
}
@media (max-height: 500px) and (orientation: landscape) {
  body { border-width: 4px; }
  #hud { padding: 2px 10px; font-size: 10px; border-bottom-width: 2px; }
  .screen { padding: 4px 10px; justify-content: space-evenly; }
  .marquee { padding: 2px 14px; margin-bottom: 4px; border-width: 3px; border-radius: 10px; }
  .marquee h1 { font-size: 18px; }
  .game-picker { gap: 8px; margin-bottom: 4px; }
  .game-card { padding: 4px 12px; font-size: 12px; border-width: 2px; }
  .row { gap: 10px; }
  .cabinet-box { padding: 6px 8px; border-width: 2px; border-radius: 10px; }
  .p-title { font-size: 18px !important; }
  table { margin-top: 2px; font-size: 11px; }
  th, td { padding: 2px 5px; }
  .ready-pill { margin-top: 6px; padding: 4px 8px; font-size: 11px; }
  .legend { margin-top: 4px; padding: 3px 10px; font-size: 10px; gap: 8px; }
  .arena { height: 145px; gap: 12px; }
  .hole-wrap { height: 140px; }
  .hole-mask { height: 92px; }
  .mole-svg { width: 78px; height: 86px; }
  #feed { height: 48px; padding: 3px 10px; }
  .res-score { font-size: 38px; }
}
body.boom{animation:cabinetShake .36s cubic-bezier(.36,.07,.19,.97)}
@keyframes cabinetShake{
  0%,100%{transform:translate(0,0)}
  15%{transform:translate(-16px,10px)}
  35%{transform:translate(15px,-10px)}
  55%{transform:translate(-12px,-8px)}
  75%{transform:translate(10px,8px)}
}
#hud{
  display:flex;gap:20px;align-items:center;padding:6px 20px;
  font-family:"Trebuchet MS",sans-serif;font-size:13px;font-weight:700;letter-spacing:.05em;
  background:var(--wood-dark);color:#c9b49a;border-bottom:4px solid var(--brass);
}
.dot{display:inline-block;width:10px;height:10px;border-radius:50%;background:#594636;margin-right:6px;vertical-align:middle}
.dot.on{background:var(--ok);box-shadow:0 0 10px var(--ok)}
#pace{margin-left:auto;color:#ffd97d}
.screen{display:none;flex:1;min-height:0;padding:14px 28px;flex-direction:column;align-items:center;justify-content:center;text-align:center}
.screen.show{display:flex}
.marquee{
  background:linear-gradient(180deg,#ff3b30 0%,#b8140b 100%);
  border:5px solid var(--brass);border-radius:16px;padding:8px 34px;margin-bottom:12px;
  box-shadow:0 8px 0 #590804,0 14px 30px #0009;transform:rotate(-1deg);
}
.marquee h1{
  margin:0;font-size:clamp(26px,4.4vw,58px);letter-spacing:.06em;color:#fff7d6;
  text-shadow:0 4px 0 #590804,0 0 20px #ffcc0088;
}
.game-picker{
  display:flex;gap:18px;margin-bottom:14px;width:100%;max-width:960px;justify-content:center;
}
.game-card{
  flex:1;padding:10px 18px;border-radius:14px;background:rgba(12,18,14,.88);
  border:4px solid #475569;color:#94a3b8;font-size:clamp(16px,2.2vw,26px);
  letter-spacing:.04em;transition:all .12s;cursor:pointer;
}
.game-card small{display:block;font-family:"Trebuchet MS",sans-serif;font-size:12px;font-weight:800;margin-top:2px}
.game-card.selected{
  border-color:var(--brass);background:linear-gradient(180deg,#2d220a 0%,#171307 100%);
  color:#ffd23f;transform:scale(1.04);box-shadow:0 0 24px #f5b82e66;
}
.row{display:flex;gap:24px;width:100%;max-width:1320px;align-items:stretch}
.cabinet-box{
  flex:1;min-width:0;padding:18px;background:rgba(15,22,16,.88);
  border:4px solid #6b4226;border-radius:16px;box-shadow:0 10px 0 #090d0a,0 16px 32px #0008;
  display:flex;flex-direction:column;justify-content:center;
}
.cabinet-box.ready,.cabinet-box.win{
  border-color:var(--ok);background:rgba(16,42,24,.94);
  box-shadow:0 10px 0 #0b3b1b,0 0 36px #39ff7a66;
}
.p-title{font-size:clamp(24px,3.2vw,44px);letter-spacing:.05em;text-shadow:0 3px 0 #000}
.ready-pill{
  margin-top:12px;padding:10px 16px;border-radius:10px;
  background:#232c25;color:#9eb3a2;font-family:"Trebuchet MS",sans-serif;font-weight:900;font-size:clamp(13px,1.5vw,19px);
  border:2px solid #3c4d40;
}
.ready .ready-pill{background:var(--ok);color:#062410;border-color:#fff;transform:scale(1.04)}
table{width:100%;margin-top:6px;border-collapse:collapse;font-family:"Trebuchet MS",sans-serif;font-size:clamp(13px,1.6vw,18px)}
th{color:var(--brass);text-transform:uppercase;font-size:12px;letter-spacing:.08em}
th,td{padding:6px 10px;text-align:left;border-bottom:1px solid #2d3d30}
.legend{
  margin-top:14px;display:flex;gap:16px;flex-wrap:wrap;justify-content:center;
  background:rgba(12,18,13,.88);padding:8px 22px;border-radius:999px;border:3px solid var(--brass);
  font-family:"Trebuchet MS",sans-serif;font-weight:800;font-size:clamp(12px,1.4vw,16px);
}
.badge{padding:3px 10px;border-radius:6px;color:#111;font-weight:900}
.big-cd{font-size:clamp(100px,22vw,280px);line-height:1;color:#ffd23f;text-shadow:0 10px 0 #7a4900,0 20px 40px #000c}
#playing{justify-content:space-between;padding:12px 28px 18px}
.scoreboard{
  display:flex;justify-content:space-between;align-items:center;width:100%;max-width:1220px;
  background:linear-gradient(180deg,#232830 0%,#12151a 100%);
  padding:8px 30px;border-radius:16px;border:4px solid var(--brass);box-shadow:0 8px 0 #0008;
}
.p-hud{display:flex;align-items:baseline;gap:12px}
.p-pts{font-size:clamp(32px,4.5vw,60px);text-shadow:0 4px 0 #000}
.streak-tag{font-size:15px;padding:3px 9px;border-radius:6px;background:#ff9f1c;color:#111;display:none}
.streak-tag.show{display:inline-block}
.streak-tag.ok{background:#39ff7a;color:#062410}
.streak-tag.bad{background:#ff2e43;color:#fff}
#clock{
  font-size:clamp(36px,5.2vw,68px);color:#ffd23f;
  background:#090b0e;padding:2px 22px;border-radius:12px;border:3px solid #38404d;
  text-shadow:0 0 18px #ffd23f66;
}
#clock.urgent{color:#ff3b4a;border-color:#ff3b4a;animation:pulseUrgent .35s infinite alternate}
@keyframes pulseUrgent{from{transform:scale(1)}to{transform:scale(1.06)}}
#phaseBanner{
  font-size:clamp(22px,3.2vw,40px);letter-spacing:.06em;padding:6px 26px;border-radius:12px;
  background:rgba(12,16,22,.92);border:3px solid var(--brass);color:#ffd23f;display:none;
}
#phaseBanner.show{display:inline-block}
.arena{
  display:flex;justify-content:center;align-items:flex-end;
  gap:clamp(18px,3vw,42px);width:100%;max-width:1280px;height:300px;
}
.hole-wrap{
  position:relative;width:clamp(145px,18vw,230px);height:285px;
  display:flex;flex-direction:column;align-items:center;justify-content:flex-end;
}
.taunt{
  position:absolute;top:2px;background:#fff;color:#141414;padding:6px 14px;border-radius:12px;
  font-size:15px;letter-spacing:.04em;white-space:nowrap;border:3px solid #141414;
  opacity:0;transform:translateY(12px) scale(.85);transition:all .08s ease-out;
  box-shadow:0 5px 0 #0006;z-index:12;
}
.taunt::after{content:'';position:absolute;bottom:-8px;left:50%;margin-left:-7px;border-width:8px 7px 0;border-style:solid;border-color:#141414 transparent transparent}
.hole-wrap.active .taunt{opacity:1;transform:translateY(0) scale(1)}
.hole-wrap.active.bomb .taunt{background:var(--bomb);color:#fff;border-color:#fff}
.hole-mask{
  position:relative;width:100%;height:190px;overflow:hidden;
  display:flex;justify-content:center;align-items:flex-end;z-index:3;
}
.mole-svg{
  width:144px;height:160px;transform:translateY(175px);
  transition:transform .075s cubic-bezier(.18,1.45,.38,1);
  filter:drop-shadow(0 8px 6px #0009);
}
.hole-wrap.active .mole-svg{transform:translateY(12px)}
.hole-wrap.active.bomb .mole-svg{animation:bombJiggle .1s infinite}
.hole-wrap.whacked .mole-svg{transform:translateY(175px) scaleY(.35);transition:transform .05s}
@keyframes bombJiggle{0%,100%{transform:translateY(12px) rotate(-6deg)}50%{transform:translateY(12px) rotate(6deg)}}
.bonk-fx{
  position:absolute;top:55px;font-size:34px;color:#ffd23f;text-shadow:0 3px 0 #000;
  opacity:0;transform:scale(.4);pointer-events:none;z-index:15;
}
.hole-wrap.whacked .bonk-fx{opacity:1;transform:scale(1.25);transition:all .09s ease-out}
.mound{
  width:104%;height:52px;margin-top:-22px;z-index:2;border-radius:50%;
  background:radial-gradient(ellipse at 50% 35%,#140b05 0%,#140b05 46%,#6e4423 50%,#452912 100%);
  border:4px solid #2b180a;box-shadow:0 12px 18px #000a;
}
.hole-wrap.active .mound{box-shadow:0 0 26px var(--c,#fff),0 12px 18px #000a}
.hole-plate{
  margin-top:8px;padding:5px 18px;border-radius:10px;
  background:#151a21;color:#8fa3b8;border:3px solid #2e3847;
  font-size:18px;letter-spacing:.05em;transition:all .08s;
}
.hole-wrap.active .hole-plate{
  background:var(--c,#fff);color:#0b0e12;border-color:#fff;
  box-shadow:0 0 20px var(--c,#fff);transform:scale(1.1);
}
#feed{
  width:100%;max-width:1100px;height:112px;background:rgba(10,14,18,.9);
  border:3px solid #475569;border-radius:12px;padding:8px 18px;overflow:hidden;
  display:flex;flex-direction:column;justify-content:flex-end;text-align:left;gap:4px;
  font-family:"Trebuchet MS",sans-serif;
}
.log-line{font-size:clamp(14px,1.6vw,19px);font-weight:800;animation:slideIn .12s ease-out}
.log-hit{color:#39ff7a}.log-bomb{color:#ff4d5e;font-size:clamp(16px,1.8vw,22px)}.log-miss{color:#ffd23f}.log-esc{color:#94a3b8}
@keyframes slideIn{from{opacity:0;transform:translateX(-14px)}to{opacity:1;transform:translateX(0)}}
.res-score{font-size:clamp(54px,8.5vw,118px);line-height:1;text-shadow:0 6px 0 #000}
.stats{margin-top:8px;font-family:"Trebuchet MS",sans-serif;font-size:clamp(13px,1.5vw,18px);line-height:1.55;color:#d1e3d4}
#win{margin:10px 0 4px;font-size:clamp(28px,4.6vw,58px);color:#ffd23f;text-shadow:0 5px 0 #5e3a00}
#initialsBox{
  display:none;margin:8px 0;padding:12px 26px;background:#10151c;
  border:3px solid var(--brass);border-radius:14px;box-shadow:0 8px 24px #0009;
}
#initialsBox.show{display:block}
.char-row{display:flex;gap:14px;justify-content:center;margin:8px 0}
.char-slot{
  width:56px;height:66px;display:flex;align-items:center;justify-content:center;
  font-size:42px;background:#1e2633;border:3px solid #475569;border-radius:10px;color:#fff;
}
.char-slot.cur{border-color:var(--ok);background:#163824;color:var(--ok);transform:scale(1.1);box-shadow:0 0 18px #39ff7a66}
.init-hint{font-family:"Trebuchet MS",sans-serif;font-size:13px;color:#ffd97d;font-weight:800}
#barwrap{width:min(700px,80%);height:30px;border:4px solid var(--brass);border-radius:8px;overflow:hidden;margin:24px 0;background:#111}
#bar{height:100%;width:0;background:var(--ok)}
.flash{
  position:fixed;top:0;bottom:0;width:50%;pointer-events:none;opacity:0;
  box-shadow:inset 0 0 0 22px var(--c,#fff),inset 0 0 180px 36px var(--c,#fff);
  display:flex;align-items:center;justify-content:center;
  font-size:clamp(54px,9vw,125px);color:var(--c,#fff);text-shadow:0 6px 24px #000;z-index:30;
}
#f1{left:0}#f2{right:0}
#snd{position:fixed;bottom:14px;left:22px;font-family:"Trebuchet MS",sans-serif;font-size:12px;color:#d6c7b2;background:#0008;padding:4px 10px;border-radius:6px}
</style>
</head>
<body>
<div id="hud">
  <span><span class="dot on"></span>ARCADE DUO</span>
  <span><span class="dot" id="d1"></span>POD 1</span>
  <span><span class="dot" id="d2"></span>POD 2</span>
  <span id="pace">BTN 1: SWITCH GAME | BTN 2-4: READY</span>
</div>

<section class="screen show" id="attract">
  <div class="marquee"><h1>ARCADE DUO SHOWDOWN</h1></div>
  <div class="game-picker">
    <div class="game-card selected" id="g0">
1. MOLE SMASH BLITZ
      <small>30s Reaction Reflexes &bull; Avoid Blinking Bombs!</small>
    </div>
    <div class="game-card" id="g1">
2. MEMORY SEQUENCE
      <small>Watch the Light Pattern &bull; 5s Countdown to Repeat!</small>
    </div>
  </div>
  <div class="row">
    <div class="cabinet-box" id="c1">
      <div class="p-title" style="color:var(--p1)">PLAYER 1</div>
      <div class="ready-pill" id="s1">BTN 2-4 TO READY</div>
    </div>
    <div class="cabinet-box" style="flex:1.6">
      <div class="p-title" style="color:var(--brass);font-size:26px">TOP SMASHERS</div>
      <table><thead><tr><th>#</th><th>PLAYER</th><th>SCORE</th><th>BEST</th></tr></thead><tbody id="lb"></tbody></table>
    </div>
    <div class="cabinet-box" id="c2">
      <div class="p-title" style="color:var(--p2)">PLAYER 2</div>
      <div class="ready-pill" id="s2">BTN 2-4 TO READY</div>
    </div>
  </div>
  <div class="legend" id="legendBar">
    <span><span class="badge" style="background:#39ff7a">+3</span> STEADY LIGHT = HIT!</span>
    <span><span class="badge" style="background:#ff2e43;color:#fff">-6</span> BLINKING = BOMB!</span>
  </div>
</section>

<section class="screen" id="countdown"><div class="big-cd" id="cd">3</div></section>

<section class="screen" id="playing">
  <div class="scoreboard">
    <div class="p-hud">
      <span class="p-pts" style="color:var(--p1)">P1: <span id="ls1">0</span></span>
      <span class="streak-tag" id="st1">3x!</span>
    </div>
    <div id="clock">30.0s</div>
    <div class="p-hud">
      <span class="streak-tag" id="st2">3x!</span>
      <span class="p-pts" style="color:var(--p2)">P2: <span id="ls2">0</span></span>
    </div>
  </div>
  <div id="phaseBanner">WATCH THE PATTERN!</div>
  <div class="arena" id="arena"></div>
  <div id="feed"></div>
</section>

<section class="screen" id="tally">
  <div class="marquee"><h1>GAME OVER!</h1></div>
  <div id="barwrap"><div id="bar"></div></div>
  <div class="ready-pill">COMPUTING FINAL SCORES...</div>
</section>

<section class="screen" id="results">
  <div class="row">
    <div class="cabinet-box" id="rc1"><div class="p-title" style="color:var(--p1)">PLAYER 1</div><div class="res-score" id="rs1">0</div><div class="stats" id="rt1"></div></div>
    <div class="cabinet-box" id="rc2"><div class="p-title" style="color:var(--p2)">PLAYER 2</div><div class="res-score" id="rs2">0</div><div class="stats" id="rt2"></div></div>
  </div>
  <div id="win"></div>
  <div id="initialsBox">
    <div class="init-hint" id="initTitle">NEW HIGH SCORE! PLAYER 1 — ENTER INITIALS!</div>
    <div class="char-row">
      <div class="char-slot" id="ch0">A</div>
      <div class="char-slot" id="ch1">A</div>
      <div class="char-slot" id="ch2">A</div>
    </div>
    <div class="init-hint">BTN 1: PREV LETTER &nbsp;|&nbsp; BTN 2: NEXT LETTER &nbsp;|&nbsp; BTN 3: CONFIRM SLOT</div>
  </div>
  <div class="ready-pill" id="rp"></div>
  <div style="width:min(480px,70%);height:7px;background:#1e2620;border-radius:4px;overflow:hidden;margin-top:10px">
    <div id="retBar" style="height:100%;width:100%;background:var(--brass)"></div>
  </div>
</section>

<div class="flash" id="f1"></div><div class="flash" id="f2"></div>
<div id="snd">Tap screen once to unlock arcade sound</div>

<script>
const $ = id => document.getElementById(id);
const COL = { green: '#39ff7a', blue: '#38bdf8', yellow: '#ffd23f', red: '#ff2e43', wrong: '#94a3b8' };
const HOLE_COLS = ['#39ff7a', '#38bdf8', '#ffd23f', '#ff3e8a'];
const HOLE_NOTES = [523.25, 659.25, 783.99, 1046.5];
let holeCount = 4;

function moleSVG(isBomb) {
  return `<svg class="mole-svg" viewBox="0 0 160 180">
    <ellipse cx="80" cy="122" rx="54" ry="58" fill="${isBomb ? '#4a1c24' : '#7c4d2b'}" stroke="#1e1108" stroke-width="5"/>
    <ellipse cx="80" cy="132" rx="34" ry="40" fill="${isBomb ? '#75333e' : '#b88456'}"/>
    ${isBomb ? `
      <circle cx="62" cy="84" r="10" fill="#fff" stroke="#1e1108" stroke-width="3"/>
      <circle cx="98" cy="84" r="10" fill="#fff" stroke="#1e1108" stroke-width="3"/>
      <circle cx="64" cy="84" r="4" fill="#ff1e38"/>
      <circle cx="96" cy="84" r="4" fill="#ff1e38"/>
      <path d="M50 70 L72 78 M110 70 L88 78" stroke="#1e1108" stroke-width="5" stroke-linecap="round"/>
    ` : `
      <circle cx="62" cy="86" r="11" fill="#fff" stroke="#1e1108" stroke-width="3"/>
      <circle cx="98" cy="86" r="11" fill="#fff" stroke="#1e1108" stroke-width="3"/>
      <circle cx="64" cy="86" r="5" fill="#111"/>
      <circle cx="96" cy="86" r="5" fill="#111"/>
      <circle cx="66" cy="83" r="2" fill="#fff"/>
      <circle cx="98" cy="83" r="2" fill="#fff"/>
    `}
    <ellipse cx="80" cy="105" rx="22" ry="15" fill="#f4a29e" stroke="#1e1108" stroke-width="4"/>
    <ellipse cx="80" cy="99" rx="10" ry="6" fill="#d9534f"/>
    <rect x="73" y="118" width="6" height="9" rx="2" fill="#fff" stroke="#1e1108" stroke-width="2"/>
    <rect x="81" y="118" width="6" height="9" rx="2" fill="#fff" stroke="#1e1108" stroke-width="2"/>
    ${isBomb ? `
      <circle cx="116" cy="134" r="24" fill="#1e2229" stroke="#000" stroke-width="4"/>
      <circle cx="109" cy="126" r="5" fill="#525b6b"/>
      <path d="M126 112 Q138 96 146 102" fill="none" stroke="#d9a05b" stroke-width="4"/>
      <circle cx="147" cy="102" r="7" fill="#ffd23f"/>
      <circle cx="147" cy="102" r="4" fill="#ff2e43"/>
    ` : `
      <path d="M42 66 C42 36, 118 36, 118 66 Z" fill="#ffd23f" stroke="#1e1108" stroke-width="4"/>
      <rect x="36" y="62" width="88" height="8" rx="4" fill="#f59e0b" stroke="#1e1108" stroke-width="3"/>
    `}
  </svg>`;
}

function buildArena(n) {
  holeCount = n;
  const arena = $('arena');
  arena.innerHTML = '';
  for (let i = 1; i <= n; i++) {
    arena.innerHTML += `
      <div class="hole-wrap" id="h${i}">
        <div class="taunt" id="t${i}"></div>
        <div class="bonk-fx" id="b${i}">POW!</div>
        <div class="hole-mask" id="mask${i}">${moleSVG(false)}</div>
        <div class="mound"></div>
        <div class="hole-plate" id="n${i}">HOLE ${i}</div>
      </div>`;
  }
}
buildArena(4);

let ac = null, screenNow = '', prevReady = { 1: false, 2: false }, prevGame = 0;
let bgmTimer = null, bgmStep = 0, urgentMode = false;
let clockInterval = null, roundEndClientMs = 0;

['click', 'touchstart', 'keydown'].forEach(ev => addEventListener(ev, () => {
  if (!ac) { ac = new (window.AudioContext || window.webkitAudioContext)(); const s = $('snd'); if (s) s.remove(); }
}));

function beep(f, d = .1, type = 'square', v = .07, when = 0) {
  if (!ac) return;
  const o = ac.createOscillator(), g = ac.createGain(), t = ac.currentTime + when;
  o.type = type; o.frequency.value = f;
  g.gain.setValueAtTime(v, t); g.gain.exponentialRampToValueAtTime(.0001, t + d);
  o.connect(g).connect(ac.destination); o.start(t); o.stop(t + d);
}

const BASS_NOTES = [110, 110, 130.8, 146.8, 110, 110, 164.8, 146.8];
function startSuspenseMusic() {
  stopSuspenseMusic();
  bgmStep = 0; urgentMode = false;
  const tickBgm = () => {
    if (screenNow !== 'playing') return;
    const mult = urgentMode ? 1.26 : 1.0;
    beep(BASS_NOTES[bgmStep % BASS_NOTES.length] * mult, urgentMode ? .09 : .12, 'triangle', urgentMode ? .065 : .045);
    if (bgmStep % 2 === 1) beep(urgentMode ? 880 : 660, .03, 'square', .02);
    bgmStep++;
    bgmTimer = setTimeout(tickBgm, urgentMode ? 145 : 220);
  };
  tickBgm();
}
function stopSuspenseMusic() { if (bgmTimer) { clearTimeout(bgmTimer); bgmTimer = null; } }

function startLocalClock(durationMs) {
  stopLocalClock();
  roundEndClientMs = performance.now() + durationMs;
  $('clock').classList.remove('urgent');
  urgentMode = false;
  clockInterval = setInterval(() => {
    const rem = Math.max(0, roundEndClientMs - performance.now());
    $('clock').textContent = (rem / 1000).toFixed(1) + 's';
    if (rem <= (durationMs <= 6000 ? 2000 : 8000) && !urgentMode) {
      urgentMode = true;
      $('clock').classList.add('urgent');
    }
    if (rem <= 0) stopLocalClock();
  }, 80);
}
function stopLocalClock() { if (clockInterval) { clearInterval(clockInterval); clockInterval = null; } }

function bombLaugh() { [440, 370, 310, 240].forEach((f, i) => beep(f, .085, 'sawtooth', .09, i * .08)); }
const TONE = { green: 1250, blue: 940, yellow: 720 };
function hitSound(c) {
  if (c === 'red') { beep(95, .45, 'sawtooth', .16); beep(65, .5, 'square', .14, .05); }
  else if (c === 'wrong') beep(190, .18, 'sawtooth', .12);
  else { beep(TONE[c], .07); beep(TONE[c] * 1.25, .08, 'triangle', .07, .04); }
}
function fanfare() {
  [523.25, 659.25, 783.99, 1046.5, 783.99, 1046.5].forEach((f, i) => beep(f, i === 5 ? .38 : .14, 'square', .09, i * .12));
}

function addLog(text, cls = 'log-hit') {
  const feed = $('feed');
  const div = document.createElement('div');
  div.className = 'log-line ' + cls;
  div.textContent = text;
  feed.appendChild(div);
  while (feed.children.length > 4) feed.removeChild(feed.firstChild);
}

function clearHoles() {
  for (let i = 1; i <= holeCount; i++) {
    const h = $('h' + i);
    if (!h) continue;
    h.classList.remove('active', 'bomb', 'whacked');
    h.style.removeProperty('--c');
    $('n' + i).textContent = 'HOLE ' + i;
  }
}

function flash(p, colour, label) {
  const el = $('f' + p);
  el.style.setProperty('--c', COL[colour] || '#39ff7a');
  el.textContent = label;
  el.style.transition = 'none'; el.style.opacity = 1;
  requestAnimationFrame(() => requestAnimationFrame(() => { el.style.transition = 'opacity .38s'; el.style.opacity = 0; }));
}

function updateHudScores(sc, st, memStatus) {
  if (sc) { $('ls1').textContent = sc[1]; $('ls2').textContent = sc[2]; }
  [1, 2].forEach(p => {
    const el = $('st' + p);
    el.classList.remove('show', 'ok', 'bad');
    if (memStatus && memStatus[p]) {
      el.textContent = memStatus[p];
      el.classList.add('show', memStatus[p] === 'WRONG!' ? 'bad' : 'ok');
    } else if (st && st[p] >= 3) {
      el.textContent = st[p] + 'x STREAK!';
      el.classList.add('show');
    }
  });
}

function updateGamePicker(g) {
  $('g0').classList.toggle('selected', g === 0);
  $('g1').classList.toggle('selected', g === 1);
  if (g !== prevGame) { beep(g === 0 ? 523 : 784, .08); prevGame = g; }
  $('legendBar').innerHTML = g === 0
    ? '<span><span class="badge" style="background:#39ff7a">+3</span> STEADY LIGHT = HIT!</span><span><span class="badge" style="background:#ff2e43;color:#fff">-6</span> BLINKING = BOMB!</span>'
    : '<span><span class="badge" style="background:#38bdf8">STEP 1</span> WATCH THE SEQUENCE</span><span><span class="badge" style="background:#39ff7a">STEP 2</span> REPEAT IN 5.0s</span><span><span class="badge" style="background:#ff2e43;color:#fff">WRONG</span> 0 PTS FOR ROUND!</span>';
}

function startReturnBar(seconds) {
  const rb = $('retBar');
  rb.style.transition = 'none'; rb.style.width = '100%';
  requestAnimationFrame(() => requestAnimationFrame(() => { rb.style.transition = 'width ' + seconds + 's linear'; rb.style.width = '0%'; }));
}

function renderInitials(ne) {
  const box = $('initialsBox');
  if (!ne || ne.done) { box.classList.remove('show'); return; }
  box.classList.add('show');
  $('initTitle').textContent = 'NEW HIGH SCORE! PLAYER ' + ne.player + ' — ENTER INITIALS!';
  for (let i = 0; i < 3; i++) {
    const slot = $('ch' + i);
    slot.textContent = ne.chars[i];
    slot.classList.toggle('cur', i === ne.pos);
  }
  if (ne.resetBar) startReturnBar(ne.resetBar);
}

function setReady(r, ne) {
  [1, 2].forEach(p => {
    $('c' + p).classList.toggle('ready', r[p]);
    $('s' + p).textContent = r[p] ? 'READY!' : 'BTN 2-4 TO READY';
  });
  $('rp').textContent = (ne && !ne.done)
    ? 'WAITING FOR PLAYER ' + ne.player + ' TO ENTER INITIALS...'
    : 'NEXT: ' + (prevGame === 0 ? 'MOLE SMASH' : 'MEMORY') + '  |  BTN 1: SWITCH GAME  |  BTN 2-4: PLAY (P1: ' + (r[1] ? 'READY!' : 'WAIT') + ' / P2: ' + (r[2] ? 'READY!' : 'WAIT') + ')';
}

function runCountdown() {
  let n = 3;
  const tick = () => {
    if (n > 0) { $('cd').textContent = n; beep(440, .09); n--; setTimeout(tick, 520); }
    else { $('cd').textContent = 'GO!'; beep(880, .2); }
  };
  tick();
}

function runTally() {
  const bar = $('bar');
  bar.style.transition = 'none'; bar.style.width = '0';
  requestAnimationFrame(() => requestAnimationFrame(() => { bar.style.transition = 'width 1.25s linear'; bar.style.width = '100%'; }));
}

let wsConn;
function connectWS() {
  wsConn = new WebSocket('ws://192.168.4.1/ws');
  wsConn.onmessage = ev => {
    const msg = JSON.parse(ev.data);
    if (msg.holes && msg.holes !== holeCount) buildArena(msg.holes);

    if (msg.type === 'state') {
      const domId = (msg.screen === 'mem_show' || msg.screen === 'mem_input') ? 'playing' : msg.screen;
      document.querySelectorAll('.screen').forEach(e => e.classList.toggle('show', e.id === domId));
      if (typeof msg.game === 'number') updateGamePicker(msg.game);
      renderInitials(msg.nameEntry);
      setReady(msg.ready, msg.nameEntry);
      if (msg.p1Seen) $('d1').classList.add('on');
      if (msg.p2Seen) $('d2').classList.add('on');
      updateHudScores(msg.score, msg.streak, msg.memStatus);
      [1, 2].forEach(p => { if (msg.ready[p] && !prevReady[p]) { beep(660, .06); beep(990, .09, 'square', .07, .06); } });
      prevReady = { ...msg.ready };

      if (msg.screen !== screenNow) {
        const wasPlaying = (screenNow === 'playing' || screenNow === 'mem_show' || screenNow === 'mem_input');
        screenNow = msg.screen;
        if (msg.screen === 'countdown') { stopSuspenseMusic(); stopLocalClock(); runCountdown(); }
        if (msg.screen === 'tally') { stopSuspenseMusic(); stopLocalClock(); runTally(); }
        if (msg.screen === 'attract') { stopSuspenseMusic(); stopLocalClock(); $('phaseBanner').classList.remove('show'); }

        if (msg.screen === 'playing') {
          $('phaseBanner').classList.remove('show');
          $('clock').textContent = '30.0s';
          $('feed').innerHTML = '';
          clearHoles();
          addLog('SMASH SOLID LIGHTS! AVOID BLINKING BOMBS!', 'log-esc');
          startSuspenseMusic();
          startLocalClock(30000);
        } else if (msg.screen === 'mem_show') {
          stopSuspenseMusic();
          stopLocalClock();
          clearHoles();
          if (!wasPlaying) $('feed').innerHTML = '';
          $('clock').textContent = 'WATCH';
          $('clock').classList.remove('urgent');
          $('phaseBanner').textContent = 'ROUND ' + msg.round + ' — WATCH THE PATTERN!';
          $('phaseBanner').classList.add('show');
        } else if (msg.screen === 'mem_input') {
          clearHoles();
          $('phaseBanner').textContent = 'REPEAT PATTERN NOW! (5.0s)';
          $('phaseBanner').classList.add('show');
          startLocalClock(5000);
          beep(880, .12, 'triangle', .09);
        }
      }
    } else if (msg.type === 'mem_flash') {
      clearHoles();
      const h = $('h' + msg.button);
      if (!h) return;
      const col = HOLE_COLS[(msg.button - 1) % 4];
      h.style.setProperty('--c', col);
      $('mask' + msg.button).innerHTML = moleSVG(false);
      $('t' + msg.button).textContent = 'STEP ' + msg.step + '!';
      $('n' + msg.button).textContent = 'HOLE ' + msg.button;
      h.classList.add('active');
      beep(HOLE_NOTES[(msg.button - 1) % 4], .22, 'triangle', .1);
    } else if (msg.type === 'mem_clear') {
      clearHoles();
    } else if (msg.type === 'target_lit') {
      clearHoles();
      const h = $('h' + msg.button);
      if (!h) return;
      const isBomb = msg.colour === 'red';
      h.style.setProperty('--c', COL[msg.colour]);
      $('mask' + msg.button).innerHTML = moleSVG(isBomb);
      $('t' + msg.button).textContent = msg.taunt;
      $('n' + msg.button).textContent = isBomb ? 'BOMB -6' : ('+' + msg.points + ' PTS');
      h.classList.add('active');
      if (isBomb) { h.classList.add('bomb'); bombLaugh(); }
    } else if (msg.type === 'player_hit') {
      if (screenNow === 'playing') clearHoles();
      updateHudScores(msg.score, msg.streak, msg.memStatus);
      const hole = $('h' + msg.button);
      if (hole && screenNow === 'playing') {
        $('b' + msg.button).textContent = msg.eventType === 'bomb' ? 'BOOM!' : 'BONK!';
        hole.classList.add('active', 'whacked');
        setTimeout(() => clearHoles(), 115);
      }
      if (msg.eventType === 'bomb') {
        document.body.classList.remove('boom'); void document.body.offsetWidth; document.body.classList.add('boom');
      }
      const lbl = msg.flashLabel || (msg.colour === 'red' ? 'BOOM -6' : (msg.delta > 0 ? '+' + msg.delta : String(msg.delta)));
      flash(msg.player, msg.colour, lbl);
      hitSound(msg.colour);
      if (msg.logMsg) {
        const cls = (msg.eventType === 'bomb' || msg.eventType === 'mem_wrong') ? 'log-bomb' : (msg.eventType === 'miss' ? 'log-miss' : 'log-hit');
        addLog(msg.logMsg, cls);
      }
    } else if (msg.type === 'mole_escaped') {
      clearHoles();
      if (msg.score) updateHudScores(msg.score, null, null);
      if (msg.logMsg) addLog(msg.logMsg, 'log-esc');
    } else if (msg.type === 'leaderboard') {
      $('lb').innerHTML = msg.list.length ? msg.list.map((x, i) => '<tr><td>' + (i + 1) + '</td><td>' + x.name + '</td><td>' + x.score + ' pts</td><td>' + x.bestMs + ' ms</td></tr>').join('')
        : '<tr><td colspan="4">No records yet. Smash to claim #1!</td></tr>';
    } else if (msg.type === 'results') {
      $('phaseBanner').classList.remove('show');
      [1, 2].forEach(p => {
        const x = msg['p' + p];
        $('rs' + p).textContent = x.score;
        $('rt' + p).innerHTML = x.summary || 'No valid hits';
        $('rc' + p).classList.toggle('win', msg.winner === p);
      });
      $('win').textContent = msg.winner ? 'PLAYER ' + msg.winner + ' WINS!' : 'DRAW GAME!';
      fanfare();
      startReturnBar(msg.hasEntry ? 15 : 10);
    }
  };
  wsConn.onclose = () => setTimeout(connectWS, 1000);
}
connectWS();

$('g0').onclick = () => wsConn && wsConn.readyState === 1 && wsConn.send(JSON.stringify({ cmd: 'select_game', game: 0 }));
$('g1').onclick = () => wsConn && wsConn.readyState === 1 && wsConn.send(JSON.stringify({ cmd: 'select_game', game: 1 }));

addEventListener('keydown', e => {
  if (!wsConn || wsConn.readyState !== 1) return;
  if (e.key === 'g' || e.key === 'G') wsConn.send(JSON.stringify({ cmd: 'toggle_game' }));
  if (e.key === '1' || e.key === '2') wsConn.send(JSON.stringify({ cmd: 'ready', player: Number(e.key), button: 2 }));
  if (e.key === 'r' || e.key === 'R') wsConn.send(JSON.stringify({ cmd: 'reset' }));
});
</script>
</body>
</html>
)rawliteral";

// ---- Helpers ----
void sendWsSafe(const String &payload) {
  if (ws.count() > 0 && ws.availableForWriteAll()) {
    ws.textAll(payload);
  }
}

void addPeer(uint8_t *mac) {
  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, mac, 6);
  peerInfo.channel = WIFI_CHANNEL;
  peerInfo.ifidx = WIFI_IF_STA;   // FIX 1: talk to the pods from the station side
  peerInfo.encrypt = false;
  esp_now_add_peer(&peerInfo);
}

void sendToPods(uint8_t msgType, uint8_t mId = 0, uint8_t target = 0, uint8_t col = 0, uint16_t tOut = 0) {
  cmdOut = {msgType, mId, target, col, tOut};
  esp_now_send(p1Address, (uint8_t *)&cmdOut, sizeof(cmdOut));
  esp_now_send(p2Address, (uint8_t *)&cmdOut, sizeof(cmdOut));
}

void loadLeaderboard() {
  prefs.begin("molesmash", true);
  lbCount = prefs.getUChar("count", 0);
  if (lbCount > 8) lbCount = 8;
  for (uint8_t i = 0; i < lbCount; i++) {
    String nm = prefs.getString(("n" + String(i)).c_str(), "AAA");
    strncpy(leaderboard[i].name, nm.c_str(), 3);
    leaderboard[i].name[3] = '\0';
    leaderboard[i].score = prefs.getInt(("s" + String(i)).c_str(), 0);
    leaderboard[i].bestMs = prefs.getUInt(("m" + String(i)).c_str(), 999);
  }
  prefs.end();
}

bool qualifiesForLeaderboard(int sc, uint32_t ms) {
  if (sc <= 0) return false;
  if (lbCount < 8) return true;
  HighScore lowest = leaderboard[lbCount - 1];
  return (sc > lowest.score) || (sc == lowest.score && ms < lowest.bestMs);
}

void saveHighScore(const char* name, int sc, uint32_t ms) {
  HighScore entry;
  strncpy(entry.name, name, 3);
  entry.name[3] = '\0';
  entry.score = sc;
  entry.bestMs = ms;

  HighScore temp[9];
  for (uint8_t i = 0; i < lbCount; i++) temp[i] = leaderboard[i];
  temp[lbCount] = entry;
  uint8_t total = lbCount + 1;

  for (uint8_t i = 0; i < total; i++) {
    for (uint8_t j = i + 1; j < total; j++) {
      if (temp[j].score > temp[i].score || (temp[j].score == temp[i].score && temp[j].bestMs < temp[i].bestMs)) {
        HighScore swap = temp[i];
        temp[i] = temp[j];
        temp[j] = swap;
      }
    }
  }
  lbCount = total > 8 ? 8 : total;
  prefs.begin("molesmash", false);
  prefs.putUChar("count", lbCount);
  for (uint8_t i = 0; i < lbCount; i++) {
    leaderboard[i] = temp[i];
    prefs.putString(("n" + String(i)).c_str(), leaderboard[i].name);
    prefs.putInt(("s" + String(i)).c_str(), leaderboard[i].score);
    prefs.putUInt(("m" + String(i)).c_str(), leaderboard[i].bestMs);
  }
  prefs.end();
}

void broadcastLeaderboard() {
  if (ws.count() == 0) return;
  JsonDocument doc;
  doc["type"] = "leaderboard";
  JsonArray arr = doc["list"].to<JsonArray>();
  for (uint8_t i = 0; i < lbCount; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["name"] = leaderboard[i].name;
    o["score"] = leaderboard[i].score;
    o["bestMs"] = leaderboard[i].bestMs;
  }
  String out;
  serializeJson(doc, out);
  ws.textAll(out);
}

const char* screenName() {
  switch (screen) {
    case SCR_COUNTDOWN: return "countdown";
    case SCR_PLAYING: return "playing";
    case SCR_MEM_SHOW: return "mem_show";
    case SCR_MEM_INPUT: return "mem_input";
    case SCR_TALLY: return "tally";
    case SCR_RESULTS: return "results";
    default: return "attract";
  }
}

void broadcastState(uint8_t resetBarSeconds = 0) {
  if (ws.count() == 0) return;
  JsonDocument doc;
  doc["type"] = "state";
  doc["holes"] = NUM_HOLES;
  doc["game"] = (int)selectedGame;
  doc["screen"] = screenName();
  doc["round"] = memRound;
  doc["p1Seen"] = pSeen[1];
  doc["p2Seen"] = pSeen[2];

  JsonObject r = doc["ready"].to<JsonObject>();
  r["1"] = ready[1];
  r["2"] = ready[2];

  JsonObject sc = doc["score"].to<JsonObject>();
  sc["1"] = score[1];
  sc["2"] = score[2];

  JsonObject st = doc["streak"].to<JsonObject>();
  st["1"] = streak[1];
  st["2"] = streak[2];

  if (screen == SCR_MEM_SHOW || screen == SCR_MEM_INPUT) {
    JsonObject ms = doc["memStatus"].to<JsonObject>();
    for (int p = 1; p <= 2; p++) {
      if (memPlayerFailed[p]) ms[String(p)] = "WRONG!";
      else if (memPlayerDone[p]) ms[String(p)] = "CLEARED!";
      else if (screen == SCR_MEM_INPUT) ms[String(p)] = String(memPlayerPos[p]) + "/" + String(memLen);
    }
  }

  if (nameEntry.active) {
    JsonObject ne = doc["nameEntry"].to<JsonObject>();
    ne["player"] = nameEntry.player;
    ne["pos"] = nameEntry.pos;
    ne["done"] = nameEntry.done;
    if (resetBarSeconds > 0) ne["resetBar"] = resetBarSeconds;
    JsonArray ch = ne["chars"].to<JsonArray>();
    for (int i = 0; i < 3; i++) {
      char s[2] = {(char)('A' + nameEntry.letters[i]), '\0'};
      ch.add(s);
    }
  }
  String out;
  serializeJson(doc, out);
  ws.textAll(out);
}

void resetToAttract() {
  screen = SCR_ATTRACT;
  ready[1] = ready[2] = false;
  nameEntry.active = false;
  moleActive = false;
  sendToPods(2);
  broadcastState();
}

void startMatch() {
  score[1] = score[2] = 0;
  streak[1] = streak[2] = 0;
  pStats[1] = {0, 0, 9999, 0};
  pStats[2] = {0, 0, 9999, 0};
  nameEntry.active = false;
  moleId = 0;
  memRound = 0;
  screen = SCR_COUNTDOWN;
  stateTimer = millis() + 1800;
  sendToPods(2);
  broadcastState();
}

// ---- MEMORY GAME ENGINE ----
void startMemoryRound() {
  memRound++;
  memLen = memRound + 2; // Round 1 = 3 flashes, Round 5 = 7 flashes
  if (memLen > 8) memLen = 8;
  for (uint8_t i = 0; i < memLen; i++) {
    memSeq[i] = random(0, NUM_HOLES);
  }
  memShowIdx = 0;
  memShowLit = false;
  memPlayerPos[1] = memPlayerPos[2] = 0;
  memPlayerDone[1] = memPlayerDone[2] = false;
  memPlayerFailed[1] = memPlayerFailed[2] = false;
  memFinishMs[1] = memFinishMs[2] = 0;

  screen = SCR_MEM_SHOW;
  memStepTimer = millis() + (memRound == 1 ? 1000UL : 2000UL);  // FIX 6: time to look up before the next pattern
  sendToPods(2);
  broadcastState();
}

void beginMemoryInputPhase() {
  screen = SCR_MEM_INPUT;
  memInputDeadline = millis() + 5000UL;
  moleId = (moleId % 250) + 1;
  sendToPods(1, moleId, 255, 0, 5000);
  broadcastState();
}

void rearmPodListener() {
  long rem = (long)(memInputDeadline - millis());
  if (rem <= 0) return;   // time is already up
  if (rem > 5000L) rem = 5000L;
  moleId = (moleId % 250) + 1;
  sendToPods(1, moleId, 255, 0, (uint16_t)rem);
}

void concludeMemoryRound() {
  sendToPods(2);
  char logBuf[96];
  snprintf(logBuf, sizeof(logBuf), "ROUND %d COMPLETE! P1: %d pts | P2: %d pts", memRound, score[1], score[2]);

  JsonDocument doc;
  doc["type"] = "mole_escaped";
  doc["logMsg"] = logBuf;
  JsonObject sc = doc["score"].to<JsonObject>();
  sc["1"] = score[1];
  sc["2"] = score[2];
  String out;
  serializeJson(doc, out);
  sendWsSafe(out);

  if (memRound >= MEM_MAX_ROUNDS) {
    screen = SCR_TALLY;
    stateTimer = millis() + 1300UL;
    broadcastState();
  } else {
    startMemoryRound();
  }
}

// ---- MOLE SMASH ENGINE (Open-House Pacing) ----
void spawnNextMole() {
  if (screen != SCR_PLAYING || millis() >= matchEndTime) return;
  moleId = (moleId % 250) + 1;
  curTarget = random(0, NUM_HOLES);

  long elapsed = 30000L - (long)(matchEndTime - millis());
  int bombChance = elapsed > 18000 ? 30 : 20;
  if (random(0, 100) < bombChance) curColor = 3;
  else curColor = 0;   // steady light = hit, always worth the same

  uint16_t baseWin = elapsed > 18000 ? 1150 : 1450;
  curTimeout = baseWin;
  if (curTimeout < 900) curTimeout = 900;

  moleActive = true;
  moleResolved = false;
  moleLitTime = millis();
  sendToPods(1, moleId, curTarget, curColor, curTimeout);

  JsonDocument doc;
  doc["type"] = "target_lit";
  doc["button"] = curTarget + 1;
  doc["colour"] = COLOR_NAMES[curColor];
  doc["points"] = COLOR_POINTS[curColor];
  doc["taunt"] = curColor == 3 ? BOMB_TAUNTS[random(0, 3)] : TAUNTS[random(0, 5)];
  String out;
  serializeJson(doc, out);
  sendWsSafe(out);
}

void finishMatch() {
  uint8_t winner = (score[1] == score[2]) ? 0 : (score[1] > score[2] ? 1 : 2);
  cmdOut = {5, 0, 0, 0, 0};
  if (winner == 1) esp_now_send(p1Address, (uint8_t *)&cmdOut, sizeof(cmdOut));
  else if (winner == 2) esp_now_send(p2Address, (uint8_t *)&cmdOut, sizeof(cmdOut));
  else sendToPods(5);

  uint8_t champ = winner ? winner : (pStats[1].hits >= pStats[2].hits ? 1 : 2);
  uint32_t champMetric = pStats[champ].hits ? pStats[champ].bestMs : 999;
  if (score[champ] > 0 && qualifiesForLeaderboard(score[champ], champMetric)) {
    nameEntry = {true, false, champ, {0, 0, 0}, 0, score[champ], champMetric};
  } else {
    nameEntry.active = false;
  }

  screen = SCR_RESULTS;
  ready[1] = ready[2] = false;
  unsigned long now = millis();
  stateTimer = now + (nameEntry.active ? 15000UL : 10000UL);
  resultsHardDeadline = now + 25000UL;

  if (ws.count() > 0) {
    JsonDocument doc;
    doc["type"] = "results";
    doc["winner"] = winner;
    doc["hasEntry"] = nameEntry.active;
    for (int p = 1; p <= 2; p++) {
      JsonObject po = doc["p" + String(p)].to<JsonObject>();
      po["score"] = score[p];
      char sumBuf[96];
      if (selectedGame == GAME_MOLE) {
        if (pStats[p].hits) {
          snprintf(sumBuf, sizeof(sumBuf), "Hits: %d | Avg: %lu ms<br>Best: %lu ms | Bombs: %d",
                   pStats[p].hits, (unsigned long)(pStats[p].sumMs / pStats[p].hits),
                   (unsigned long)pStats[p].bestMs, pStats[p].bombs);
        } else {
          snprintf(sumBuf, sizeof(sumBuf), "No valid hits");
        }
      } else {
        snprintf(sumBuf, sizeof(sumBuf), "Rounds Cleared: %d / %d<br>Mode: 5s Memory Sequence",
                 pStats[p].hits, MEM_MAX_ROUNDS);
      }
      po["summary"] = sumBuf;
    }
    String out;
    serializeJson(doc, out);
    ws.textAll(out);
  }
  broadcastState();
}

void handleMenuPress(uint8_t p, uint8_t btn) {
  if (p < 1 || p > 2) return;
  unsigned long now = millis();
  if (now < lastMenuPressMs[p]) return;
  lastMenuPressMs[p] = now + 280UL;

  if (screen == SCR_RESULTS && nameEntry.active && !nameEntry.done && p == nameEntry.player) {
    stateTimer = now + 15000UL;
    resultsHardDeadline = now + 25000UL;

    if (btn == 0) {
      nameEntry.letters[nameEntry.pos] = (nameEntry.letters[nameEntry.pos] + 25) % 26;
      broadcastState(15);
    } else if (btn == 1) {
      nameEntry.letters[nameEntry.pos] = (nameEntry.letters[nameEntry.pos] + 1) % 26;
      broadcastState(15);
    } else if (btn == 2) {
      nameEntry.pos++;
      if (nameEntry.pos >= 3) {
        nameEntry.done = true;
        lastMenuPressMs[p] = now + 900UL;
        char initStr[4] = {
          (char)('A' + nameEntry.letters[0]),
          (char)('A' + nameEntry.letters[1]),
          (char)('A' + nameEntry.letters[2]),
          '\0'
        };
        saveHighScore(initStr, nameEntry.finalScore, nameEntry.bestMs);
        broadcastLeaderboard();
        stateTimer = now + 6000UL;
        resultsHardDeadline = now + 15000UL;
        broadcastState(6);
      } else {
        broadcastState(15);
      }
    }
    return;
  }

  if (screen != SCR_ATTRACT && screen != SCR_RESULTS) return;

  // Button 1 (index 0) switches between Game 1 (Mole Smash) and Game 2 (Memory Sequence)
  // FIX 3: one switch per 400 ms across BOTH pods, and nobody can wipe the other player's READY
  if (btn == 0) {
    if (ready[p]) {                 // pressing Button 1 when ready cancels your own READY
      ready[p] = false;
      broadcastState();
      return;
    }
    if (ready[1] || ready[2]) return;
    if (now - lastGameSwitchMs < 400UL) return;
    lastGameSwitchMs = now;
    selectedGame = (selectedGame == GAME_MOLE) ? GAME_MEMORY : GAME_MOLE;
    broadcastState();
    return;
  }

  // Buttons 2, 3, or 4 ready up the player
  if (ready[p]) return;
  ready[p] = true;
  broadcastState();
  if (ready[1] && ready[2]) startMatch();
}

void handleMemoryPress(const ResultPacket &pkt) {
  uint8_t p = pkt.player;
  if (p < 1 || p > 2) return;
  if (memPlayerDone[p] || memPlayerFailed[p]) return;

  rearmPodListener();

  uint8_t expectedBtn = memSeq[memPlayerPos[p]];
  if (pkt.buttonPressed == expectedBtn) {
    memPlayerPos[p]++;
    bool completedAll = (memPlayerPos[p] >= memLen);
    char logBuf[96];

    if (completedAll) {
      memPlayerDone[p] = true;
      long rem = (long)(memInputDeadline - millis());
      if (rem < 0) rem = 0;
      if (rem > 5000L) rem = 5000L;
      uint32_t elapsed = (uint32_t)(5000L - rem);
      memFinishMs[p] = elapsed;
      int pts = (memLen * 2) + (elapsed <= 2500 ? 3 : 0);
      score[p] += pts;
      pStats[p].hits++;
      if (elapsed < pStats[p].bestMs) pStats[p].bestMs = elapsed;
      snprintf(logBuf, sizeof(logBuf), "PERFECT! P%d repeated %d lights in %lums (+%d pts)!", p, memLen, (unsigned long)elapsed, pts);
    } else {
      snprintf(logBuf, sizeof(logBuf), "P%d step %d/%d OK!", p, memPlayerPos[p], memLen);
    }

    JsonDocument doc;
    doc["type"] = "player_hit";
    doc["player"] = p;
    doc["colour"] = "green";
    doc["delta"] = completedAll ? (memLen * 2) : 0;
    doc["flashLabel"] = completedAll ? "CLEARED!" : (String(memPlayerPos[p]) + "/" + String(memLen));
    doc["button"] = pkt.buttonPressed + 1;
    doc["eventType"] = "hit";
    doc["logMsg"] = logBuf;

    JsonObject sc = doc["score"].to<JsonObject>();
    sc["1"] = score[1];
    sc["2"] = score[2];

    JsonObject ms = doc["memStatus"].to<JsonObject>();
    for (int i = 1; i <= 2; i++) {
      if (memPlayerFailed[i]) ms[String(i)] = "WRONG!";
      else if (memPlayerDone[i]) ms[String(i)] = "CLEARED!";
      else ms[String(i)] = String(memPlayerPos[i]) + "/" + String(memLen);
    }

    String out;
    serializeJson(doc, out);
    sendWsSafe(out);
  } else {
    memPlayerFailed[p] = true;
    char logBuf[96];
    snprintf(logBuf, sizeof(logBuf), "WRONG! P%d hit Hole %d instead of Hole %d (0 pts)", p, pkt.buttonPressed + 1, expectedBtn + 1);

    JsonDocument doc;
    doc["type"] = "player_hit";
    doc["player"] = p;
    doc["colour"] = "red";
    doc["delta"] = 0;
    doc["flashLabel"] = "WRONG 0 PTS";
    doc["button"] = pkt.buttonPressed + 1;
    doc["eventType"] = "mem_wrong";
    doc["logMsg"] = logBuf;

    JsonObject sc = doc["score"].to<JsonObject>();
    sc["1"] = score[1];
    sc["2"] = score[2];

    JsonObject ms = doc["memStatus"].to<JsonObject>();
    for (int i = 1; i <= 2; i++) {
      if (memPlayerFailed[i]) ms[String(i)] = "WRONG!";
      else if (memPlayerDone[i]) ms[String(i)] = "CLEARED!";
      else ms[String(i)] = String(memPlayerPos[i]) + "/" + String(memLen);
    }

    String out;
    serializeJson(doc, out);
    sendWsSafe(out);
  }

  if ((memPlayerDone[1] || memPlayerFailed[1]) && (memPlayerDone[2] || memPlayerFailed[2])) {
    concludeMemoryRound();
  }
}

void handlePacket(const ResultPacket &pkt) {
  if (pkt.player >= 1 && pkt.player <= 2 && !pSeen[pkt.player]) {
    pSeen[pkt.player] = true;
    Serial.printf("Pod %d connected\n", pkt.player);
  }
  // FIX 5: in the Memory repeat phase every press counts, even if the pod missed the hub's "listen again" message
  if (screen == SCR_MEM_INPUT) {
    static unsigned long lastMs[3] = {0, 0, 0};
    static uint8_t lastBtn[3] = {255, 255, 255};
    if (pkt.player < 1 || pkt.player > 2) return;
    unsigned long t = millis();
    if (pkt.buttonPressed == lastBtn[pkt.player] && t - lastMs[pkt.player] < 60UL) return;  // pods send menu presses twice
    lastBtn[pkt.player] = pkt.buttonPressed;
    lastMs[pkt.player] = t;
    handleMemoryPress(pkt);
    return;
  }

  if (pkt.moleId == 0) {
    handleMenuPress(pkt.player, pkt.buttonPressed);
    return;
  }

  if (screen != SCR_PLAYING || !moleActive || moleResolved || pkt.moleId != moleId) return;
  moleResolved = true;
  moleActive = false;
  sendToPods(2);

  uint8_t p = pkt.player;
  int delta = 0;
  const char* flashCol = COLOR_NAMES[curColor];
  const char* evType = "hit";
  char logBuf[96];

  if (!pkt.isCorrect) {
    delta = -1;
    streak[p] = 0;
    flashCol = "wrong";
    evType = "miss";
    snprintf(logBuf, sizeof(logBuf), "MISS! Player %d hit the wrong hole (-1)", p);
  } else if (curColor == 3) {
    delta = -6;
    streak[p] = 0;
    pStats[p].bombs++;
    evType = "bomb";
    snprintf(logBuf, sizeof(logBuf), "KABOOM! Player %d hit a blinking BOMB! (-6)", p);
  } else {
    streak[p]++;
    int bonus = streak[p] >= 3 ? 1 : 0;
    delta = COLOR_POINTS[curColor] + bonus;
    pStats[p].hits++;
    pStats[p].sumMs += pkt.reactionMs;
    if (pkt.reactionMs < pStats[p].bestMs) pStats[p].bestMs = pkt.reactionMs;
    if (bonus) snprintf(logBuf, sizeof(logBuf), "BONK! P%d smashed Mole in %lums (+%d) [%dx STREAK!]", p, (unsigned long)pkt.reactionMs, delta, streak[p]);
    else snprintf(logBuf, sizeof(logBuf), "BONK! P%d smashed Mole in %lums (+%d)", p, (unsigned long)pkt.reactionMs, delta);
  }

  score[p] += delta;

  JsonDocument doc;
  doc["type"] = "player_hit";
  doc["player"] = p;
  doc["colour"] = flashCol;
  doc["delta"] = delta;
  doc["button"] = curTarget + 1;
  doc["eventType"] = evType;
  doc["logMsg"] = logBuf;

  JsonObject sc = doc["score"].to<JsonObject>();
  sc["1"] = score[1];
  sc["2"] = score[2];

  JsonObject st = doc["streak"].to<JsonObject>();
  st["1"] = streak[1];
  st["2"] = streak[2];

  String out;
  serializeJson(doc, out);
  sendWsSafe(out);

  nextMoleTime = millis() + random(320, 480);
}

void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  if (len != sizeof(ResultPacket)) return;
  uint8_t next = (qHead + 1) % QSIZE;
  if (next == qTail) return;
  memcpy(&rxQueue[qHead], incomingData, sizeof(ResultPacket));
  // FIX 2: tell the players apart by board address, so two pods with the same PLAYER_ID still work
  if (memcmp(info->src_addr, p1Address, 6) == 0) rxQueue[qHead].player = 1;
  else if (memcmp(info->src_addr, p2Address, 6) == 0) rxQueue[qHead].player = 2;
  qHead = next;
}

// FIX 4: web page commands arrive on another task, so queue them and let loop() run them
WebCmd webQueue[8];
volatile uint8_t wHead = 0, wTail = 0;
volatile bool wsNeedsSync = false;

void pushWebCmd(uint8_t type, uint8_t a = 0, uint8_t b = 0) {
  uint8_t next = (wHead + 1) % 8;
  if (next == wTail) return;
  webQueue[wHead] = {type, a, b};
  wHead = next;
}

void runWebCmd(const WebCmd &c) {
  if (c.type == 1) handleMenuPress(c.a, c.b);
  else if (c.type == 2) {
    if (screen == SCR_ATTRACT || screen == SCR_RESULTS) {
      selectedGame = c.a == 1 ? GAME_MEMORY : GAME_MOLE;
      ready[1] = ready[2] = false;
      broadcastState();
    }
  } else if (c.type == 3) handleMenuPress(1, 0);
  else if (c.type == 4) resetToAttract();
}

void onWsEvent(AsyncWebSocket *srv, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
  if (type == WS_EVT_CONNECT) {
    client->client()->setNoDelay(true);
    wsNeedsSync = true;
  } else if (type == WS_EVT_DATA) {
    JsonDocument doc;
    if (deserializeJson(doc, data, len) != DeserializationError::Ok) return;
    const char* cmd = doc["cmd"] | "";
    if (strcmp(cmd, "ready") == 0) pushWebCmd(1, doc["player"] | 1, doc["button"] | 2);
    else if (strcmp(cmd, "select_game") == 0) pushWebCmd(2, doc["game"] | 0);
    else if (strcmp(cmd, "toggle_game") == 0) pushWebCmd(3);
    else if (strcmp(cmd, "reset") == 0) pushWebCmd(4);
  }
}

bool isIOSRequest(AsyncWebServerRequest *req) {
  if (!req->hasHeader("User-Agent")) return false;
  String userAgent = req->header("User-Agent");
  userAgent.toLowerCase();
  return userAgent.indexOf("iphone") >= 0 ||
         userAgent.indexOf("ipad") >= 0 ||
         userAgent.indexOf("ipod") >= 0;
}

void handleCaptiveProbe(AsyncWebServerRequest *req) {
  IPAddress clientIP = req->client()->remoteIP();
  if (req->hasParam("auth") && req->getParam("auth")->value() == "1") {
    markClientAuth(clientIP);
    req->send_P(200, "text/html", IOS_SUCCESS_HTML);
  } else if (isClientAuth(clientIP)) {
    req->send_P(200, "text/html", IOS_SUCCESS_HTML);
  } else if (isIOSRequest(req)) {
    req->send_P(200, "text/html", IOS_LANDING_HTML);
  } else {
    req->redirect(CUSTOM_URL);
  }
}

void setup() {
  Serial.begin(115200);
  delay(800);
  Serial.println("\n--- BOOTING ARCADE DUO HUB ---");

  randomSeed(esp_random());
  loadLeaderboard();

  WiFi.disconnect(true);
  delay(100);
  // FIX 1: the pods send to this board's STATION address, so the station side must be on too.
  // With WIFI_AP alone, button presses never arrive and commands to the pods fail.
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(false);   // never leave channel 6 to look for a router
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);

  IPAddress local_IP(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);
  WiFi.softAPConfig(local_IP, gateway, subnet);

  bool apOk = WiFi.softAP(AP_SSID, AP_PASS, WIFI_CHANNEL, 0, 4);   // TV + 2 phones + 1 spare
  esp_wifi_set_inactive_time(WIFI_IF_AP, 60);

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", local_IP);

  Serial.printf("Wi-Fi hotspot: %s\n", apOk ? "OK" : "FAILED");
  Serial.print("hubAddress in the pod code must be: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW Init FAILED!");
    return;
  }
  esp_now_register_recv_cb(OnDataRecv);
  addPeer(p1Address);
  addPeer(p2Address);

  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->send_P(200, "text/html", INDEX_HTML);
  });
  server.on("/hotspot-detect.html", HTTP_GET, [](AsyncWebServerRequest *req) {
    handleCaptiveProbe(req);
  });
  server.on("/library/test/success.html", HTTP_GET, [](AsyncWebServerRequest *req) {
    handleCaptiveProbe(req);
  });
  server.on("/generate_204", HTTP_GET, [](AsyncWebServerRequest *req) {
    handleCaptiveProbe(req);
  });
  server.onNotFound([](AsyncWebServerRequest *req) {
    req->redirect(CUSTOM_URL);
  });
  server.begin();
  Serial.println("Arcade Duo Server Ready at http://molesmash.com");
}

void loop() {
  dnsServer.processNextRequest();
  ws.cleanupClients(4);
  unsigned long now = millis();

  while (qTail != qHead) {
    handlePacket(rxQueue[qTail]);
    qTail = (qTail + 1) % QSIZE;
  }

  while (wTail != wHead) {
    runWebCmd(webQueue[wTail]);
    wTail = (wTail + 1) % 8;
  }
  if (wsNeedsSync) {
    wsNeedsSync = false;
    broadcastLeaderboard();
    broadcastState();
  }
  now = millis();

  if ((screen == SCR_ATTRACT || screen == SCR_RESULTS) && (now - lastKeepAlive >= 500)) {
    lastKeepAlive = now;
    sendToPods(4);
  }

  if (screen == SCR_COUNTDOWN && now >= stateTimer) {
    if (selectedGame == GAME_MOLE) {
      screen = SCR_PLAYING;
      matchEndTime = now + 30000UL;
      broadcastState();
      spawnNextMole();
    } else {
      startMemoryRound();
    }
  }
  else if (screen == SCR_MEM_SHOW) {
    if (now >= memStepTimer) {
      if (!memShowLit) {
        if (memShowIdx >= memLen) {
          beginMemoryInputPhase();
        } else {
          uint8_t btn = memSeq[memShowIdx];
          memShowLit = true;
          memStepTimer = now + 520;
          sendToPods(1, 0, btn, 0, 520);

          JsonDocument doc;
          doc["type"] = "mem_flash";
          doc["button"] = btn + 1;
          doc["step"] = memShowIdx + 1;
          String out;
          serializeJson(doc, out);
          sendWsSafe(out);
        }
      } else {
        memShowLit = false;
        memShowIdx++;
        memStepTimer = now + 240;
        sendToPods(2);
        sendWsSafe("{\"type\":\"mem_clear\"}");
      }
    }
  }
  else if (screen == SCR_MEM_INPUT) {
    if (now >= memInputDeadline) {
      concludeMemoryRound();
    }
  }
  else if (screen == SCR_PLAYING) {
    if (now >= matchEndTime) {
      moleActive = false;
      sendToPods(2);
      screen = SCR_TALLY;
      stateTimer = now + 1300UL;
      broadcastState();
    } else {
      if (moleActive && !moleResolved && (now - moleLitTime >= curTimeout)) {
        moleResolved = true;
        moleActive = false;
        sendToPods(2);

        JsonDocument doc;
        doc["type"] = "mole_escaped";
        if (curColor == 3) {
          score[1] += 1;
          score[2] += 1;
          doc["logMsg"] = "DODGED! Both players avoided the bomb (+1 each)";
          JsonObject sc = doc["score"].to<JsonObject>();
          sc["1"] = score[1];
          sc["2"] = score[2];
        } else {
          char eBuf[64];
          snprintf(eBuf, sizeof(eBuf), "ESCAPED! Mole #%d ducked back down", curTarget + 1);
          doc["logMsg"] = eBuf;
        }
        String out;
        serializeJson(doc, out);
        sendWsSafe(out);
        nextMoleTime = now + 320;
      }

      if (!moleActive && now >= nextMoleTime) {
        spawnNextMole();
      }
    }
  }
  else if (screen == SCR_TALLY && now >= stateTimer) {
    finishMatch();
  }
  else if (screen == SCR_RESULTS) {
    if ((now >= stateTimer && !ready[1] && !ready[2]) || (now >= resultsHardDeadline)) {
      resetToAttract();
    }
  }
}