#include <SPI.h>
#include <LoRa.h>
#include <WiFiManager.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>

#define LORA_SS   5
#define LORA_RST  14
#define LORA_DIO0 4
#define LORA_FREQ 433E6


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

  LoRa.setTxPower(20);           // your original code never set this — it was running on library defaults
  LoRa.setSpreadingFactor(12);   // library default is SF7
  LoRa.setSignalBandwidth(125E3);


  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) {
    Serial.println("LoRa init failed. Check wiring.");
    while (1);
  }
  Serial.println("LoRa init OK, listening...");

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
