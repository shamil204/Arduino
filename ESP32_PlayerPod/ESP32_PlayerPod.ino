#include <esp_now.h>
#include <WiFi.h>
#include <esp_wifi.h>

#define WIFI_CHANNEL 6
#define PLAYER_ID 2  // CHANGE TO 2 FOR POD 2

uint8_t hubAddress[] = {0xF4, 0x65, 0x0B, 0x58, 0x49, 0x9C};

const uint8_t buttonPins[5] = {18, 19, 21, 22, 23};
const uint8_t ledPins[5]    = {25, 26, 27, 32, 33};

struct __attribute__((packed)) CommandPacket {
  uint8_t msgType;      // 1: SPAWN_MOLE, 2: CLEAR_ALL, 4: KEEPALIVE, 5: VICTORY_CHASE
  uint8_t moleId;
  uint8_t targetButton; // 0 to 4
  uint8_t colorCode;    // 0: green, 1: blue, 2: yellow, 3: red (BOMB)
  uint16_t timeoutMs;
};

struct __attribute__((packed)) ResultPacket {
  uint8_t player;
  uint8_t moleId;       // 0 = idle/menu press (buttonPressed carries 0..4!)
  uint8_t buttonPressed;
  bool isCorrect;
  uint32_t reactionMs;
};

ResultPacket myResult;

volatile bool moleActive = false;
volatile bool isReadyLatched = false;
volatile bool victoryChase = false;
volatile uint8_t currentMoleId = 0;
volatile uint8_t currentTarget = 0;
volatile uint8_t currentColor = 0;
volatile unsigned long ledTurnOnTime = 0;
volatile unsigned long litMillis = 0;
volatile uint16_t activeTimeout = 1200;

bool stableBtn[5] = {false, false, false, false, false};
bool lastRawBtn[5] = {false, false, false, false, false};
unsigned long lastDebounceTime[5] = {0, 0, 0, 0, 0};
unsigned long lastIdleSend = 0;
const unsigned long DEBOUNCE_MS = 18;

void setAllLeds(bool on) {
  for (int i = 0; i < 5; i++) digitalWrite(ledPins[i], on ? HIGH : LOW);
}

void setTargetLed(uint8_t idx, bool on) {
  for (int i = 0; i < 5; i++) digitalWrite(ledPins[i], (i == idx && on) ? HIGH : LOW);
}

void sendMenuPress(uint8_t btnIdx) {
  myResult = {PLAYER_ID, 0, btnIdx, false, 0};
  esp_now_send(hubAddress, (uint8_t *)&myResult, sizeof(myResult));
  esp_now_send(hubAddress, (uint8_t *)&myResult, sizeof(myResult));
}

void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  if (len != sizeof(CommandPacket)) return;
  CommandPacket cmd;
  memcpy(&cmd, incomingData, sizeof(CommandPacket));

  if (cmd.msgType == 1) { // SPAWN_MOLE
    isReadyLatched = false;
    victoryChase = false;
    currentMoleId = cmd.moleId;
    currentTarget = cmd.targetButton;
    currentColor = cmd.colorCode;
    activeTimeout = cmd.timeoutMs;
    setTargetLed(currentTarget, true);
    ledTurnOnTime = micros();
    litMillis = millis();
    moleActive = true;
  } else if (cmd.msgType == 2) { // CLEAR_ALL
    moleActive = false;
    isReadyLatched = false;
    victoryChase = false;
    setAllLeds(false);
  } else if (cmd.msgType == 5) { // VICTORY_CHASE
    moleActive = false;
    isReadyLatched = false;
    victoryChase = true;
  }
}

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 5; i++) {
    pinMode(buttonPins[i], INPUT_PULLUP);
    pinMode(ledPins[i], OUTPUT);
    digitalWrite(ledPins[i], LOW);
  }

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);

  if (esp_now_init() != ESP_OK) return;
  esp_now_register_recv_cb(OnDataRecv);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, hubAddress, 6);
  peerInfo.channel = WIFI_CHANNEL;
  peerInfo.encrypt = false;
  esp_now_add_peer(&peerInfo);

  setAllLeds(true);
  delay(200);
  setAllLeds(false);
}

void loop() {
  unsigned long now = millis();

  // Winner LED light show!
  if (victoryChase) {
    uint8_t step = (now / 75) % 8;
    const uint8_t seq[8] = {0, 1, 2, 3, 4, 3, 2, 1};
    setTargetLed(seq[step], true);
  } else if (moleActive && currentColor == 3) {
    // Under 3 flashes a second: faster flashing can trigger seizures in people with photosensitive epilepsy
    // Short blip, then dark: a bomb looks different from a steady light almost at once
    bool blinkOn = ((now - litMillis) % 340) < 80;
    setTargetLed(currentTarget, blinkOn);
  }

  for (int i = 0; i < 5; i++) {
    bool rawDown = (digitalRead(buttonPins[i]) == LOW);
    if (rawDown != lastRawBtn[i]) {
      lastDebounceTime[i] = now;
      lastRawBtn[i] = rawDown;
    }

    if ((now - lastDebounceTime[i]) >= DEBOUNCE_MS && rawDown != stableBtn[i]) {
      stableBtn[i] = rawDown;

      if (stableBtn[i]) {
        if (!moleActive) {
          if (now - lastIdleSend >= 110) {
            lastIdleSend = now;
            sendMenuPress((uint8_t)i);
          }
        } else {
          unsigned long pressTime = micros();
          moleActive = false;
          setAllLeds(false);

          myResult = {
            PLAYER_ID,
            currentMoleId,
            (uint8_t)i,
            (i == currentTarget),
            (uint32_t)((pressTime - ledTurnOnTime) / 1000)
          };
          // Sent twice in case one message is lost; the hub ignores the copy
          esp_now_send(hubAddress, (uint8_t *)&myResult, sizeof(myResult));
          esp_now_send(hubAddress, (uint8_t *)&myResult, sizeof(myResult));
          return;
        }
      }
    }
  }

  if (moleActive && (now - litMillis >= activeTimeout)) {
    moleActive = false;
    setAllLeds(false);
  }
}