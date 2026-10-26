#include <SPI.h>
#include <LoRa.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>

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
const int  LORA_MAX_PAYLOAD = 96;         // bytes; longest packet the boat builds

// Time on air, Semtech AN1200.13: CR 4/5, explicit header, CRC on, 8-symbol
// preamble, LDRO when symbol > 16 ms (same rule as LoRa.setLdoFlag()).
// SF9/125 kHz, 96 B -> 4.096 ms/symbol, 12.25 + 118 symbols ~= 533 ms.
constexpr uint32_t loraAirtimeMs(int sf, long bw, int payloadLen) {
  uint32_t tsymUs = (uint32_t)((1ULL << sf) * 1000000ULL / bw);
  int de = tsymUs > 16000 ? 1 : 0;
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

WiFiManager wm;
IPAddress backendIP;
bool backendResolved = false;

unsigned long lastMdnsCheck = 0;
// Re-check mDNS periodically instead of once — the laptop's IP can change
// (DHCP renewal, sleep/wake, reconnecting to a different AP) and we don't
// want to keep POSTing to a stale, dead address forever.
const unsigned long MDNS_RECHECK_INTERVAL = 30000;

void setup() {
  Serial.begin(115200);

  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) {
    Serial.println("LoRa init failed. Check wiring.");
    while (1);
  }
  // Must come after begin(): begin() resets the chip to SF7 and sets 17 dBm.
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setTxPower(LORA_TX_POWER);
  LoRa.enableCrc();
  Serial.println("LoRa init OK, listening...");
  printRadioConfig();

  // Opens "Gateway-Setup" hotspot with a form if no saved WiFi is found
  bool connected = wm.autoConnect("Gateway-Setup");
  if (!connected) {
    Serial.println("WiFi failed, restarting...");
    ESP.restart();
  }
  Serial.println("WiFi connected: " + WiFi.localIP().toString());

  if (!MDNS.begin("gateway1")) {
    Serial.println("mDNS setup failed");
  }

  resolveBackend();
}

void loop() {
  // Re-resolve on a timer, not just once, in case the backend's IP changes
  if (millis() - lastMdnsCheck > MDNS_RECHECK_INTERVAL) {
    resolveBackend();
  }

  int packetSize = LoRa.parsePacket();
  if (packetSize) {
    String received = "";
    while (LoRa.available()) {
      received += (char)LoRa.read();
    }

    int rssi = LoRa.packetRssi();
    Serial.println("Received: " + received + " | RSSI: " + String(rssi));

    if (backendResolved && WiFi.status() == WL_CONNECTED) {
      forwardToBackend(received, rssi);
    } else {
      Serial.println("Backend not reachable, skipping forward (add SD buffering later if this happens often)");
    }
  }
}

void resolveBackend() {
  lastMdnsCheck = millis();
  IPAddress ip = MDNS.queryHost("boatserver");
  if (ip.toString() != "0.0.0.0") {
    if (!backendResolved || ip != backendIP) {
      Serial.println("Backend found at: " + ip.toString());
    }
    backendIP = ip;
    backendResolved = true;
  } else {
    backendResolved = false;
  }
}

void forwardToBackend(String payload, int rssi) {
  HTTPClient http;
  String url = "http://" + backendIP.toString() + ":5000/data";

  http.begin(url);
  http.setTimeout(8000);
  http.addHeader("Content-Type", "application/json");

  String json = "{\"raw\":\"" + payload + "\",\"rssi\":" + String(rssi) + "}";
  int responseCode = http.POST(json);

  if (responseCode <= 0) {
    Serial.println("Forward failed: " + http.errorToString(responseCode) + " (url=" + url + ")");
    // Force a re-resolve next loop in case the IP went stale
    backendResolved = false;
  } else {
    Serial.println("Forward OK: " + String(responseCode));
  }

  http.end();
}


// LoRa 0.8.0 keeps its register getters private, so read back over SPI
// directly (same settings the library uses) to show what the chip really has.
uint8_t loraReadReg(uint8_t addr) {
  SPI.beginTransaction(SPISettings(8E6, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_SS, LOW);
  SPI.transfer(addr & 0x7f);
  uint8_t v = SPI.transfer(0x00);
  digitalWrite(LORA_SS, HIGH);
  SPI.endTransaction();
  return v;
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
