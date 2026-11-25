// Relay ESP32 (optional): extends range by re-sending boat packets it hears
// as "RELAY_ID|<boat packet>". Same LoRa module and pins as the gateway; no
// GPS, no Wi-Fi. The gateway strips the prefix; the backend drops the copy if
// it also heard the boat directly. Never re-sends a relayed packet (no loops).
#include <SPI.h>
#include <LoRa.h>

#define LORA_SS   5
#define LORA_RST  14
#define LORA_DIO0 4

#define RELAY_ID "R1"  // letters/digits only, max 8; one per relay

// ===== Shared radio config: MUST be identical in boat, gateway and relay =====
#define LORA_FREQ 433E6
const int  LORA_SF       = 9;
const long LORA_BW       = 125000;
const int  LORA_TX_POWER = 17;
const unsigned long SEND_INTERVAL = 2000;
const int  LORA_MAX_PAYLOAD = 116;

constexpr uint32_t loraAirtimeMs(int sf, long bw, int payloadLen) {
  uint32_t tsymUs = (uint32_t)((1ULL << sf) * 1000000ULL / bw);
  int de = 1000 / (bw / (1L << sf)) > 16 ? 1 : 0;
  int num = 8 * payloadLen - 4 * sf + 28 + 16;
  int den = 4 * (sf - 2 * de);
  int n = num > 0 ? (num + den - 1) / den : 0;
  uint32_t quarterSymbols = 49 + (8 + n * 5) * 4;
  return (uint32_t)(quarterSymbols * (uint64_t)tsymUs / 4 / 1000);
}
static_assert(loraAirtimeMs(9, 125000, 96) == 533, "airtime formula self-check");
static_assert(loraAirtimeMs(12, 125000, 96) == 3940, "airtime formula self-check (LDRO)");
const uint32_t LORA_AIRTIME_MS = loraAirtimeMs(LORA_SF, LORA_BW, LORA_MAX_PAYLOAD);
static_assert(LORA_AIRTIME_MS * 2 < SEND_INTERVAL,
              "airtime x2 safety factor must be below SEND_INTERVAL: lower SF or raise interval");

// ===== end shared radio config =====

// The relay transmits right after the boat, so both airtimes share one interval.
const int RELAY_PREFIX_LEN = sizeof(RELAY_ID "|") - 1;
const int RELAY_MAX_PAYLOAD = LORA_MAX_PAYLOAD + RELAY_PREFIX_LEN;
static_assert(LORA_AIRTIME_MS + loraAirtimeMs(LORA_SF, LORA_BW, RELAY_MAX_PAYLOAD) < SEND_INTERVAL,
              "boat airtime + relay airtime must fit inside SEND_INTERVAL");

uint32_t relayedCount = 0;
uint32_t skippedCount = 0;
unsigned long lastStatus = 0;

void setup() {
  Serial.begin(115200);

  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) {
    Serial.println("LoRa init failed. Check wiring. Rebooting in 5 s.");
    delay(5000);
    ESP.restart();
  }
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setTxPower(LORA_TX_POWER);
  LoRa.enableCrc();
  // Max RX symbol timeout so the radio keeps listening (same as gateway).
  loraWriteReg(0x1E, loraReadReg(0x1E) | 0x03);
  loraWriteReg(0x1F, 0xFF);
  Serial.println("Relay " RELAY_ID " listening...");
  printRadioConfig();
}

void loop() {
  int packetSize = LoRa.parsePacket();
  if (packetSize) {
    String received = "";
    while (LoRa.available()) received += (char)LoRa.read();
    int rssi = LoRa.packetRssi();

    if (shouldRelay(received)) {
      LoRa.beginPacket();
      LoRa.print(RELAY_ID "|");
      LoRa.print(received);
      LoRa.endPacket();  // blocking: deaf while sending (~0.6 s @ SF9)
      relayedCount++;
      Serial.println("Relayed: " + received + " | heard at RSSI " + String(rssi));
    } else {
      skippedCount++;
      Serial.println("Not relayed: " + received);
    }
  }

  if (millis() - lastStatus >= 10000) {
    lastStatus = millis();
    Serial.printf("STATUS relayed=%lu skipped=%lu\n",
                  (unsigned long)relayedCount, (unsigned long)skippedCount);
  }
}

// Only plain boat packets ("B<digits>,..."), never already-relayed ones.
bool shouldRelay(const String &p) {
  if (p.length() < 3 || p.length() > LORA_MAX_PAYLOAD) return false;
  if (p[0] != 'B' || p.indexOf('|') >= 0) return false;
  int comma = p.indexOf(',');
  if (comma < 2) return false;
  for (int i = 1; i < comma; i++) {
    if (!isDigit(p[i])) return false;
  }
  return true;
}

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
