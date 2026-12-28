// PLAYER POD v6  -  flash this to BOTH pods (change PLAYER_ID to 2 on the second one)
// Works only with the v6 hub.
#include <esp_now.h>
#include <WiFi.h>
#include <esp_wifi.h>

#define WIFI_CHANNEL 6
#define PLAYER_ID 1  // CHANGE TO 2 FOR POD 2
#define NUM_BTN 4

// The hub's address. The hub prints it in Serial Monitor when it starts.
uint8_t hubAddress[] = {0xF4, 0x65, 0x0B, 0x58, 0x49, 0x9C};

//                             1:ORANGE 2:BLUE 3:RED 4:GREEN
const uint8_t buttonPins[NUM_BTN] = {18, 19, 21, 22};  // button between this pin and GND
const uint8_t ledPins[NUM_BTN]    = {25, 26, 27, 32};  // pin -> 220 ohm -> LED -> GND

// Messages from the hub
enum { CMD_MOLE = 1, CMD_CLEAR = 2, CMD_FLASH = 3, CMD_CHASE = 5, CMD_LISTEN = 6, CMD_LAMPS = 7, CMD_OFF = 8 };
struct __attribute__((packed)) CommandPacket {
  uint8_t type;
  uint8_t id;
  uint8_t target;     // button 0-3, or a set of lamps for CMD_LAMPS
  uint8_t bomb;
  uint16_t timeoutMs;
};

// Messages to the hub
enum { MSG_HELLO = 0, MSG_PRESS = 1, MSG_HIT = 2 };
struct __attribute__((packed)) PodPacket {
  uint8_t version;    // 6
  uint8_t type;
  uint8_t player;
  uint8_t id;
  uint8_t button;
  uint8_t seq;        // goes up by one for every press, so the hub can ignore copies
  uint32_t reactionMs;
};

// Commands are queued by the radio and handled in loop()
CommandPacket cmdQ[16];
volatile uint8_t cHead = 0, cTail = 0;

// One per button, because several moles can be up at once
struct Lamp { bool on, bomb; uint8_t id; uint16_t stay; unsigned long litMs, litUs; };
Lamp lamps[NUM_BTN] = {};

enum Mode { IDLE, MOLE, FLASH, LISTEN, CHASE };
Mode mode = IDLE;
uint8_t lampMask = 0, curId = 0, seqNo = 0;
uint16_t curTimeout = 0;
unsigned long litMs = 0, lastHello = 0;
unsigned long echoUntil = 0;
uint8_t echoBtn = 0;

bool stableDown[NUM_BTN] = {false}, lastRaw[NUM_BTN] = {false};
unsigned long rawChangedMs[NUM_BTN] = {0};
unsigned long firstTouchUs[NUM_BTN] = {0};
bool touched[NUM_BTN] = {false};
const unsigned long DEBOUNCE_MS = 15;

void showMask(uint8_t m) {
  for (int i = 0; i < NUM_BTN; i++) digitalWrite(ledPins[i], (m >> i) & 1 ? HIGH : LOW);
}

void lampsOff() { for (int i = 0; i < NUM_BTN; i++) lamps[i].on = false; }

void sendPacket(uint8_t type, uint8_t btn, uint32_t rt) {
  PodPacket p = {6, type, PLAYER_ID, curId, btn, seqNo, rt};
  esp_now_send(hubAddress, (uint8_t *)&p, sizeof(p));
  if (type != MSG_HELLO) esp_now_send(hubAddress, (uint8_t *)&p, sizeof(p));  // a copy, in case one is lost
}

void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len != sizeof(CommandPacket)) return;
  uint8_t next = (cHead + 1) % 16;
  if (next == cTail) return;
  memcpy(&cmdQ[cHead], data, sizeof(CommandPacket));
  cHead = next;
}

void handleCommand(const CommandPacket &c) {
  switch (c.type) {
    case CMD_MOLE:
      if (c.target >= NUM_BTN) break;
      if (mode != MOLE) { lampsOff(); showMask(0); mode = MOLE; }
      digitalWrite(ledPins[c.target], HIGH);
      lamps[c.target] = {true, c.bomb != 0, c.id, c.timeoutMs, millis(), micros()};   // the reaction clock starts here
      break;
    case CMD_OFF:
      if (mode == MOLE && c.target < NUM_BTN && lamps[c.target].id == c.id) lamps[c.target].on = false;
      break;
    case CMD_FLASH:
      mode = FLASH; curTimeout = c.timeoutMs; litMs = millis();
      showMask(1 << c.target);
      break;
    case CMD_LISTEN: mode = LISTEN; curId = c.id; echoUntil = 0; showMask(0); break;
    case CMD_CHASE:  mode = CHASE; break;
    case CMD_LAMPS:  mode = IDLE; lampMask = c.target; showMask(lampMask); break;
    case CMD_CLEAR:  mode = IDLE; lampMask = 0; showMask(0); break;
  }
}

void onPress(uint8_t i) {
  seqNo++;
  if (mode == MOLE) {
    long us = 0;
    curId = 0;                       // 0 = pressed an empty hole
    if (lamps[i].on) {
      us = (long)(firstTouchUs[i] - lamps[i].litUs);
      if (us < 0) return;            // already pressed before the lamp came on
      curId = lamps[i].id;
    }
    sendPacket(MSG_HIT, i, us / 1000);
    return;
  }
  if (mode == LISTEN) {              // Memory: light the button that was pressed
    echoBtn = i; echoUntil = millis() + 160; showMask(1 << i);
  }
  sendPacket(MSG_PRESS, i, 0);
}

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < NUM_BTN; i++) {
    pinMode(buttonPins[i], INPUT_PULLUP);
    pinMode(ledPins[i], OUTPUT);
  }
  // Start-up check: lamps light in order, orange to green
  for (int i = 0; i < NUM_BTN; i++) { showMask(1 << i); delay(250); }
  showMask(0);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
  Serial.print("Pod address: ");
  Serial.println(WiFi.macAddress());

  if (esp_now_init() != ESP_OK) { Serial.println("ESP-NOW failed"); return; }
  esp_now_register_recv_cb(onRecv);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, hubAddress, 6);
  peer.channel = WIFI_CHANNEL;
  peer.encrypt = false;
  esp_now_add_peer(&peer);
}

void loop() {
  while (cTail != cHead) {
    CommandPacket c = cmdQ[cTail];
    cTail = (cTail + 1) % 16;
    handleCommand(c);
  }
  unsigned long now = millis();

  if (now - lastHello >= 1000) { lastHello = now; sendPacket(MSG_HELLO, 0, 0); }  // tells the TV this pod is on

  // Lamps. Everything stays under 3 flashes a second, for people with photosensitive epilepsy.
  if (mode == MOLE) {
    uint8_t m = 0;
    for (int i = 0; i < NUM_BTN; i++) {
      if (lamps[i].on && now - lamps[i].litMs >= lamps[i].stay) lamps[i].on = false;
      if (lamps[i].on && (!lamps[i].bomb || (now - lamps[i].litMs) % 340 < 80)) m |= 1 << i;   // short blips = bomb
    }
    showMask(m);
  } else if (mode == FLASH) {
    if (now - litMs >= curTimeout) { mode = IDLE; lampMask = 0; showMask(0); }
  } else if (mode == LISTEN) {
    if (echoUntil && now >= echoUntil) { echoUntil = 0; showMask(0); }
  } else if (mode == CHASE) {
    const uint8_t seq[6] = {0, 1, 2, 3, 2, 1};
    showMask(1 << seq[(now / 130) % 6]);
  }

  for (int i = 0; i < NUM_BTN; i++) {
    bool raw = digitalRead(buttonPins[i]) == LOW;
    if (raw != lastRaw[i]) {
      lastRaw[i] = raw;
      rawChangedMs[i] = now;
      if (raw && !stableDown[i] && !touched[i]) { touched[i] = true; firstTouchUs[i] = micros(); }
    }
    if (now - rawChangedMs[i] >= DEBOUNCE_MS) {
      if (!raw) touched[i] = false;
      if (raw != stableDown[i]) {
        stableDown[i] = raw;
        if (raw) onPress(i);
      }
    }
  }
}