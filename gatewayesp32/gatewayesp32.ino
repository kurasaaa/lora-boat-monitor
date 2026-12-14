#include <SPI.h>
#include <LoRa.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include "secrets.h"  // copy secrets.example.h to secrets.h (gitignored) and edit

#define LORA_SS   5
#define LORA_RST  14
#define LORA_DIO0 4

// ===== Shared radio config: MUST be identical in boatESP32.ino and gatewayesp32.ino =====
// A mismatch in frequency, SF or BW means the gateway receives nothing.
#define LORA_FREQ 433E6                   // change to 915E6 if using a 915MHz module
const int  LORA_SF       = 9;
const long LORA_BW       = 125000;
const int  LORA_TX_POWER = 17;            // dBm; check against NTC limits for the band/module
const unsigned long SEND_INTERVAL = 2000; // boat periodic TX interval, ms
const int  LORA_MAX_PAYLOAD = 116;        // bytes; longest packet the boat builds (worst case 115)

// Time on air, Semtech AN1200.13: CR 4/5, explicit header, CRC on, 8-symbol
// preamble, LDRO exactly as LoRa.setLdoFlag() decides it.
// SF9/125 kHz, 116 B -> 4.096 ms/symbol, 12.25 + 138 symbols ~= 615 ms.
constexpr uint32_t loraAirtimeMs(int sf, long bw, int payloadLen) {
  uint32_t tsymUs = (uint32_t)((1ULL << sf) * 1000000ULL / bw);
  int de = 1000 / (bw / (1L << sf)) > 16 ? 1 : 0; // library's integer math (SF11/125k: 16 -> off)
  int num = 8 * payloadLen - 4 * sf + 28 + 16;
  int den = 4 * (sf - 2 * de);
  int n = num > 0 ? (num + den - 1) / den : 0;
  uint32_t quarterSymbols = 49 + (8 + n * 5) * 4; // (12.25 preamble + payload symbols) x4
  return (uint32_t)(quarterSymbols * (uint64_t)tsymUs / 4 / 1000);
}
static_assert(loraAirtimeMs(9, 125000, 96) == 533, "airtime formula self-check");
static_assert(loraAirtimeMs(12, 125000, 96) == 3940, "airtime formula self-check (LDRO)");
const uint32_t LORA_AIRTIME_MS = loraAirtimeMs(LORA_SF, LORA_BW, LORA_MAX_PAYLOAD);
static_assert(LORA_AIRTIME_MS * 2 < SEND_INTERVAL,
              "airtime x2 safety factor must be below SEND_INTERVAL: lower SF or raise interval");
// ===== end shared radio config =====

static_assert(sizeof(GATEWAY_AP_PASSWORD) - 1 >= 8, "GATEWAY_AP_PASSWORD needs >= 8 chars (WPA2)");

WiFiManager wm;
IPAddress backendIP;
bool backendResolved = false;
bool mdnsStarted = false;

// Everything below that blocks loop() (HTTP connect + read, mDNS query) must
// stay under the RX symbol timeout so the radio is still listening after it.
const uint16_t HTTP_TIMEOUT_MS = 1500;
const uint32_t MDNS_TIMEOUT_MS = 500;
const uint32_t PROBE_TIMEOUT_MS = 500;  // TCP connect only, used while the backend is down
const int DRAIN_PER_LOOP = 1;           // POSTs per loop() once the backend is up
const uint32_t RX_SYMB_TIMEOUT_MS = 1023UL * (1UL << LORA_SF) * 1000 / LORA_BW; // ~4190 ms @ SF9
static_assert(DRAIN_PER_LOOP * 2 * HTTP_TIMEOUT_MS < RX_SYMB_TIMEOUT_MS,
              "worst-case drain (connect + read per POST) must fit inside the RX symbol timeout");
static_assert(MDNS_TIMEOUT_MS + PROBE_TIMEOUT_MS < RX_SYMB_TIMEOUT_MS,
              "worst-case probe must fit inside the RX symbol timeout");

// Outage handling: after a connection failure (code <= 0) the backend is
// "down". While down, packets are only enqueued (no POSTs); when the backoff
// timer expires a cheap probe runs (mDNS if unresolved, then a TCP connect).
// Only a successful probe resumes draining. Backoff 1/2/5/10 s, reset on success.
const unsigned long BACKOFF_MS[] = {1000, 2000, 5000, 10000};
int failStreak = 0;
bool backendDown = false;
unsigned long lastFailMs = 0;
unsigned long backoffMs = 0;

const unsigned long WIFI_RETRY_MS = 30000;
unsigned long lastWifiRetry = 0;

// "Gateway-Setup" hotspot (password GATEWAY_AP_PASSWORD from secrets.h). It
// opens by itself whenever Wi-Fi is missing: at boot if the saved Wi-Fi fails,
// and while running after Wi-Fi has been gone this long. It is non-blocking:
// LoRa keeps receiving and queuing while it is open, and it closes once Wi-Fi
// works again. Connect a phone to it to pick a new Wi-Fi network.
const char *SETUP_AP_NAME = "Gateway-Setup";
const unsigned long WIFI_LOST_PORTAL_MS = 60000;
// Saving Wi-Fi in the hotspot blocks loop() while it connects: keep it under
// the RX symbol timeout (~4.19 s @ SF9); the connect continues in the background.
const int PORTAL_SAVE_CONNECT_S = 3;
unsigned long wifiLostSince = 0;  // 0 = Wi-Fi up
const unsigned long STATUS_INTERVAL_MS = 10000;
unsigned long lastStatus = 0;

// RAM ring buffer of received packets awaiting forward, drained oldest-first,
// DRAIN_PER_LOOP POSTs per loop() so radio polling continues between POSTs. Every packet
// goes through it; "queued" marks one that had to wait. Contents are LOST on
// gateway power loss or reboot.
struct QueuedPacket {
  String raw;
  int rssi;
  unsigned long rxMs;  // gateway millis() at receive
  bool queued;
  String via;
};
const int QUEUE_CAP = 32;
QueuedPacket queueBuf[QUEUE_CAP];
int qHead = 0, qCount = 0;
int forwardToBackend(const QueuedPacket &p);  // Arduino auto-prototypes land above the struct

uint32_t forwardedCount = 0;  // POST answered 2xx/3xx
uint32_t failedCount = 0;     // POST or probe attempts with connection failure (packet kept)
uint32_t droppedCount = 0;    // overflow: oldest packet discarded
uint32_t rejectedCount = 0;   // backend answered >= 400: packet discarded, backend not marked dead
uint32_t invalidCount = 0;    // radio payload unsafe to embed in JSON

void setup() {
  Serial.begin(115200);

  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) {
    Serial.println("LoRa init failed. Check wiring. Rebooting in 5 s.");
    delay(5000);
    ESP.restart();
  }
  // Must come after begin(): begin() resets the chip to SF7 and sets 17 dBm.
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setTxPower(LORA_TX_POWER);
  LoRa.enableCrc();
  // parsePacket() uses RX_SINGLE: the chip stops listening after RegSymbTimeout
  // symbols with no preamble (default 100, ~410 ms @ SF9) until the next
  // parsePacket(). Max it (1023) so a blocking POST doesn't leave the radio deaf.
  // RX-only setting (0x1E bits 1-0 + 0x1F), so it is not in the shared block.
  loraWriteReg(0x1E, loraReadReg(0x1E) | 0x03);
  loraWriteReg(0x1F, 0xFF);
  Serial.println("LoRa init OK, listening...");
  printRadioConfig();

  // Wi-Fi: try the saved network (10 s, boot only). If it fails, the setup
  // hotspot opens and setup() returns at once, so LoRa reception starts.
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(0);  // stays open until Wi-Fi works; never blocks
  wm.setConnectTimeout(10);
  wm.setSaveConnectTimeout(PORTAL_SAVE_CONNECT_S);
#ifdef WIFI_SSID
  // secrets.h Wi-Fi is used on first boot AND whenever secrets.h was edited and
  // re-uploaded (a plain upload keeps the old saved network). Otherwise a
  // network chosen later in the setup hotspot is not overwritten.
  WiFi.mode(WIFI_STA);
  {
    Preferences prefs;
    prefs.begin("gw", false);
    String applied = prefs.getString("secrets", "");
    String current = String(WIFI_SSID) + "\n" + WIFI_PASS;
    if (wm.getWiFiSSID(true) == "" || applied != current) {
      Serial.printf("Using Wi-Fi from secrets.h: \"%s\"\n", WIFI_SSID);
      wm.preloadWiFi(WIFI_SSID, WIFI_PASS);
      prefs.putString("secrets", current);
    }
    prefs.end();
  }
#endif
  if (!wm.autoConnect(SETUP_AP_NAME, GATEWAY_AP_PASSWORD)) {
    Serial.printf("WiFi not connected: setup hotspot \"%s\" is open (receiving LoRa meanwhile)\n",
                  SETUP_AP_NAME);
  }
  maintainWifi();
}

void loop() {
  pollRadio();
  maintainWifi();
  drainQueue();
  printStatus();
}

void pollRadio() {
  int packetSize = LoRa.parsePacket();
  if (!packetSize) return;

  unsigned long rxMs = millis();
  String received = "";
  while (LoRa.available()) {
    received += (char)LoRa.read();
  }
  int rssi = LoRa.packetRssi();
  Serial.println("Received: " + received + " | RSSI: " + String(rssi));

  // Trust boundary: anyone on this frequency can transmit. The payload is
  // embedded raw in JSON, so only printable ASCII without quote/backslash passes.
  for (unsigned int i = 0; i < received.length(); i++) {
    char c = received[i];
    if (c < 32 || c > 126 || c == '"' || c == '\\') {
      invalidCount++;
      Serial.println("Dropped: payload has characters unsafe for JSON");
      return;
    }
  }
  // A relay ESP32 forwards boat packets as "R1|B1,...". Split off the relay
  // name; the backend stores it as "via" and dedupes the direct copy.
  String via = "";
  int bar = received.indexOf('|');
  if (bar > 0 && bar <= 8) {
    via = received.substring(0, bar);
    received = received.substring(bar + 1);
    Serial.println("  (relayed via " + via + "; RSSI is relay->gateway)");
  }
  enqueue(received, rssi, rxMs, via);
}

void enqueue(const String &raw, int rssi, unsigned long rxMs, const String &via) {
  bool queued = qCount > 0 || backendDown || WiFi.status() != WL_CONNECTED;
  if (qCount == QUEUE_CAP) {
    qHead = (qHead + 1) % QUEUE_CAP;
    qCount--;
    droppedCount++;
    Serial.println("Queue full: dropped oldest packet");
  }
  queueBuf[(qHead + qCount) % QUEUE_CAP] = {raw, rssi, rxMs, queued, via};
  qCount++;
}

void drainQueue() {
  if (qCount == 0 || WiFi.status() != WL_CONNECTED) return;

  if (backendDown) {
    if (millis() - lastFailMs < backoffMs) return;  // enqueue only until the timer expires
    if (!(backendResolved || resolveBackend()) || !probeBackend()) {
      markBackendDown();
      return;
    }
    backendDown = false;
    failStreak = 0;
    Serial.printf("Backend reachable again, draining %d queued\n", qCount);
  } else if (!backendResolved && !resolveBackend()) {
    markBackendDown();
    return;
  }

  for (int n = 0; n < DRAIN_PER_LOOP && qCount > 0; n++) {
    int code = forwardToBackend(queueBuf[qHead]);
    if (code <= 0) {
      markBackendDown();  // packet stays at the head
      return;
    }
    if (code >= 400) {
      // Backend is up but refused this packet; retrying would block the queue.
      rejectedCount++;
    } else {
      forwardedCount++;
    }
    queueBuf[qHead].raw = String();
    queueBuf[qHead].via = String();
    qHead = (qHead + 1) % QUEUE_CAP;
    qCount--;
  }
}

// Connection failure or unresolved name: keep everything queued, mark the
// head as having waited, force a fresh mDNS lookup at the next probe, back off.
void markBackendDown() {
  failedCount++;
  if (qCount > 0) queueBuf[qHead].queued = true;
  backendDown = true;
  backendResolved = false;
  lastFailMs = millis();
  backoffMs = BACKOFF_MS[failStreak];
  if (failStreak < 3) failStreak++;
}

bool probeBackend() {
  WiFiClient client;
  bool ok = client.connect(backendIP, 5000, PROBE_TIMEOUT_MS);
  client.stop();
  if (!ok) Serial.println("Probe failed: backend " + backendIP.toString() + ":5000 not accepting");
  return ok;
}

void maintainWifi() {
  if (wm.getConfigPortalActive()) wm.process();  // serve the hotspot's web page

  if (WiFi.status() == WL_CONNECTED) {
    wifiLostSince = 0;
    if (wm.getConfigPortalActive()) {
      wm.stopConfigPortal();
      Serial.println("WiFi back: setup hotspot closed");
    }
    if (!mdnsStarted) {
      Serial.println("WiFi connected: " + WiFi.localIP().toString());
      WiFi.setSleep(false);  // modem sleep adds latency to every POST
      mdnsStarted = true;
      if (!MDNS.begin("gateway1")) {
        Serial.println("mDNS setup failed");
      }
      resolveBackend();
    }
    return;
  }
  if (mdnsStarted) {
    MDNS.end();  // restart mDNS on the next connection
    mdnsStarted = false;
    backendResolved = false;
  }
  if (wifiLostSince == 0) wifiLostSince = millis() | 1;

  if (!wm.getConfigPortalActive() && millis() - wifiLostSince >= WIFI_LOST_PORTAL_MS) {
    Serial.printf("WiFi lost for %lu s: opening setup hotspot \"%s\"\n",
                  WIFI_LOST_PORTAL_MS / 1000, SETUP_AP_NAME);
    wm.startConfigPortal(SETUP_AP_NAME, GATEWAY_AP_PASSWORD);
  }

  if (millis() - lastWifiRetry < WIFI_RETRY_MS) return;
  // A retry scans channels and would drop a phone that is using the hotspot.
  if (wm.getConfigPortalActive() && WiFi.softAPgetStationNum() > 0) return;
  lastWifiRetry = millis();
  Serial.println("WiFi down, retrying with saved credentials");
  if (!wm.getConfigPortalActive()) WiFi.mode(WIFI_STA);  // WIFI_STA would kill the hotspot
  WiFi.begin();  // non-blocking; uses the saved credentials
}

bool resolveBackend() {
  if (!mdnsStarted) return false;
  IPAddress ip = MDNS.queryHost("boatserver", MDNS_TIMEOUT_MS);
  if (ip == IPAddress(0, 0, 0, 0)) {
    backendResolved = false;
    return false;
  }
  if (!backendResolved || ip != backendIP) {
    Serial.println("Backend found at: " + ip.toString());
  }
  backendIP = ip;
  backendResolved = true;
  return true;
}

int forwardToBackend(const QueuedPacket &p) {
  HTTPClient http;
  String url = "http://" + backendIP.toString() + ":5000/data";

  http.begin(url);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");

  String json = "{\"raw\":\"" + p.raw + "\",\"rssi\":" + String(p.rssi) +
                ",\"rx_ms\":" + String(p.rxMs) +
                ",\"age_ms\":" + String(millis() - p.rxMs) +
                ",\"queued\":" + (p.queued ? "true" : "false") +
                ",\"via\":\"" + p.via + "\"}";
  int responseCode = http.POST(json);

  if (responseCode <= 0) {
    Serial.println("Forward failed: " + http.errorToString(responseCode) + " (url=" + url + ")");
  } else {
    Serial.println("Forward " + String(responseCode) + (p.queued ? " (queued)" : ""));
  }

  http.end();
  return responseCode;
}

void printStatus() {
  if (millis() - lastStatus < STATUS_INTERVAL_MS) return;
  lastStatus = millis();
  Serial.printf("STATUS wifi=%s backend=%s queue=%d/%d fwd=%lu fail=%lu drop=%lu rej=%lu bad=%lu\n",
                WiFi.status() == WL_CONNECTED ? "up" : "down",
                backendDown ? "down" : backendResolved ? backendIP.toString().c_str() : "unresolved",
                qCount, QUEUE_CAP,
                (unsigned long)forwardedCount, (unsigned long)failedCount,
                (unsigned long)droppedCount, (unsigned long)rejectedCount,
                (unsigned long)invalidCount);
}

// LoRa 0.8.0 keeps its register access private, so read/write over SPI
// directly (same settings the library uses).
uint8_t loraReadReg(uint8_t addr) {
  SPI.beginTransaction(SPISettings(8E6, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_SS, LOW);
  SPI.transfer(addr & 0x7f);
  uint8_t v = SPI.transfer(0x00);
  digitalWrite(LORA_SS, HIGH);
  SPI.endTransaction();
  return v;
}

void loraWriteReg(uint8_t addr, uint8_t value) {
  SPI.beginTransaction(SPISettings(8E6, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_SS, LOW);
  SPI.transfer(addr | 0x80);
  SPI.transfer(value);
  digitalWrite(LORA_SS, HIGH);
  SPI.endTransaction();
}

void printRadioConfig() {
  uint8_t mc1 = loraReadReg(0x1D), mc2 = loraReadReg(0x1E);
  const long bwTable[] = {7800, 10400, 15600, 20800, 31250, 41700, 62500, 125000, 250000, 500000};
  int bwIdx = mc1 >> 4;
  Serial.printf("Radio read back: SF%d BW%ld Hz CRC %s (0x1D=0x%02X 0x1E=0x%02X)\n",
                mc2 >> 4, bwIdx < 10 ? bwTable[bwIdx] : -1L, (mc2 & 0x04) ? "on" : "OFF",
                mc1, mc2);
  if ((mc2 >> 4) != LORA_SF) Serial.println("WARNING: SF read back does not match LORA_SF");
}
