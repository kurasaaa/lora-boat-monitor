#include <TinyGPS++.h>
#include <HardwareSerial.h>
#include <SPI.h>
#include <LoRa.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>

// ===== Pin table (ESP32 DevKit V1, 30-pin) =====
// GPIO | Use                         | Notes
// 26   | GPS RX (ESP32 <- GPS TX)    | UART2
// 27   | GPS TX (ESP32 -> GPS RX)    | UART2
// 5    | LoRa SS                     | VSPI CS
// 18/19/23 | LoRa SCK/MISO/MOSI      | VSPI default bus
// 14   | LoRa RST                    |
// 4    | LoRa DIO0                   |
// 21/22| MPU6050 SDA/SCL             | I2C
// 13   | SOS button to GND           | INPUT_PULLUP, FALLING ISR
// 34   | Battery divider midpoint    | ADC1_CH6, input-only, no internal pull
// 33   | Water sensor sense          | float: INPUT_PULLUP to GND; probe: INPUT_PULLDOWN
// 25   | Water probe drive           | probe build only; HIGH only while sampling
// ===============================================

// Unique name per boat (letters/digits, no commas). Give every boat a different one: B1, B2, ...
#define BOAT_ID "B1"

// ---- GPS setup ----
TinyGPSPlus gps;
HardwareSerial gpsSerial(2);
#define GPS_RX 26   // change to 26 if D16 isn't broken out on your board
#define GPS_TX 27   // change to 27 if D17 isn't broken out on your board

// ---- LoRa setup ----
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

// ===== Phase 2 sensor/alarm config (boat only) =====
// Every value marked PLACEHOLDER is a starting point, not a validated
// threshold: justify it in the study from bench/field data before relying on it.

// Battery (P2.1): 2S Li-ion/LiPo, 8.4 V max. Divider battery+ -> R1 -> GPIO34 -> R2 -> GND.
// Nominal R1 = 220k, R2 = 100k: 8.4 V -> 2.625 V at the pin (below ~3.1 V ADC limit).
const uint8_t BATT_PIN = 34;
const float DIVIDER_RATIO = 3.2f;          // (R1 + R2) / R2 -- fill in from MEASURED resistor values
const float BATT_LOW_V = 6.8f;             // PLACEHOLDER — justify in study (3.4 V/cell for 2S)
const unsigned long BATT_SAMPLE_MS = 5000; // PLACEHOLDER — justify in study
const int BATT_SAMPLES = 16;               // averaged per reading
const int BATT_LOW_CONFIRM = 3;            // consecutive readings to set / clear battLow
const float BATT_UNWIRED_MV = 300.0f;      // pin below this = divider not wired: report battV=-1, never "low"

// Tilt (P2.2): complementary filter, gyro + accelerometer.
constexpr float FILTER_ALPHA = 0.98f;      // PLACEHOLDER — justify in study (time constant ~0.5 s at 100 Hz)
const unsigned long IMU_PERIOD_MS = 10;    // 100 Hz update, independent of SEND_INTERVAL (spec: >= 50 Hz)
const float SEA_ROUGH_DEG = 15.0f;         // PLACEHOLDER — justify in study (calm/rough tilt label)
const float CALIB_MAX_ACCEL_VAR = 0.01f;   // PLACEHOLDER — justify in study; (m/s^2)^2 per axis
const int CALIB_MAX_ATTEMPTS = 5;          // then boot with zero offsets (bounded, never hang)
const bool IMU_LOG = false;                // bench: true prints accel-only vs filtered at 10 Hz
const unsigned long IMU_LOG_MS = 100;

// Capsize/knockdown alarm (P2.3), on the filtered tilt max(|roll|, |pitch|).
constexpr float TILT_ALARM_DEG = 45.0f;          // PLACEHOLDER — justify in study
const unsigned long TILT_ALARM_MS = 10000;   // PLACEHOLDER — justify in study (continuous)
constexpr float TILT_REARM_HYST_DEG = 10.0f;     // PLACEHOLDER — justify in study (re-arm below 35 deg)
const unsigned long TILT_REARM_MS = 5000;    // PLACEHOLDER — justify in study (continuous)

// Water ingress (P2.4). Sensor not chosen yet: 0 = float switch (recommended),
// 1 = two-wire conductive probe. Probe limits: digital read against the
// ~45k internal pull-down with Vih ~0.75 VDD, so it reads wet only below roughly
// 15 kOhm across the electrodes (salt water yes, fresh water likely NOT), and
// salt water corrodes the electrodes even with pulsed drive.
// Float switch: a normally-CLOSED float (opens when lifted, WATER_FLOAT_WET_LEVEL
// HIGH) is fail-safe: a broken wire reads wet. A normally-open one reads dry.
#define WATER_SENSOR_PROBE 0
// Red "water level" module (S/+/-): analog output, ~0 V dry, rising with water
// on the traces. Takes precedence over the two modes above. Power its + from
// 3.3 V, not 5 V (GPIO33 must stay below 3.3 V). A loose S wire floats and can
// read anything, so it is NOT fail-safe like an NC float.
#define WATER_SENSOR_ANALOG 1
const uint32_t WATER_ANALOG_WET_MV = 1000;       // PLACEHOLDER — calibrate: read "WATER mV" dry vs. wet on Serial
const uint8_t WATER_PIN = 33;
const uint8_t WATER_PROBE_DRIVE_PIN = 25;
const int WATER_FLOAT_WET_LEVEL = LOW;           // float switch closes to GND when lifted; flip for NC/inverted mount
const unsigned long WATER_SAMPLE_MS = 500;
const unsigned long WATER_PROBE_SETTLE_US = 100; // drive-to-read delay, spread over loop() passes
const unsigned long WATER_CONFIRM_MS = 3000;     // PLACEHOLDER — justify in study (ignore splashes)
const unsigned long WATER_CLEAR_MS = 10000;      // PLACEHOLDER — justify in study (continuous dry to re-arm)
// ===== end Phase 2 config =====

// ---- MPU6050 setup ----
Adafruit_MPU6050 mpu;

float accelOffsetX = 0, accelOffsetY = 0, accelOffsetZ = 0;
float gyroOffsetX = 0, gyroOffsetY = 0, gyroOffsetZ = 0;

// ---- SOS button ----
// Interrupt-driven so a short press is caught even while loop() is busy
// (GPS parsing, MPU read). TX does not block loop(): endPacket(true) is async
// and returns as soon as the radio is put in TX mode.
#define SOS_PIN 13

volatile bool sosFlagRaw = false;      // set true by ISR on falling edge
volatile unsigned long sosIsrTime = 0; // millis() at time of ISR fire

bool debouncedSosState = HIGH;         // HIGH = armed (released), LOW = pressed
const unsigned long SOS_DEBOUNCE_DELAY = 50;
// Re-arm by level, not edge: a clean release produces no falling edge, so the
// button is re-armed once the pin has read HIGH continuously this long.
const unsigned long SOS_REARM_MS = 200;
bool pinHighTiming = false;
unsigned long pinHighSince = 0;

// SOS event latch. Every packet in the window carries sos=1 and the same
// sosId, repeated faster than normal. Presses during the window join the
// active event (no new ID, no flood). After the window sos=0 and sosId=0, so
// sosId != 0 exactly when sos == 1. There is no cancel on the boat: clearing
// an SOS is an operator action on the backend/dashboard.
const unsigned long SOS_HOLD_MS = 30000;
// Note: longer than SEND_INTERVAL, so during the latch the boat transmits
// less often than in normal telemetry (lower duty cycle, see boot printout).
const unsigned long SOS_REPEAT_MS = 3000;
static_assert(LORA_AIRTIME_MS * 2 < SOS_REPEAT_MS, "SOS repeat must leave airtime x2 margin");
uint32_t bootId = 0;       // esp_random() per boot; backend dedupes on (boat, bootId, seq)
uint32_t sosBootTag = 0;   // bootId high half, so sosIds differ across reboots
uint16_t sosCounter = 0;
uint32_t sosId = 0;        // 0 = no active SOS
unsigned long sosStart = 0;

// sosType in the payload: what triggered the active event (0 when sos == 0).
const uint8_t SOS_TYPE_NONE = 0, SOS_TYPE_BUTTON = 1, SOS_TYPE_TILT = 2, SOS_TYPE_WATER = 3;
const char *const SOS_TYPE_LABEL[] = {"NONE", "PRESS", "AUTO_TILT", "WATER"};
uint8_t sosType = SOS_TYPE_NONE;

// Capsize/knockdown state machine, pure so it can be checked at compile time.
// Tilt beyond TILT_ALARM_DEG continuously for TILT_ALARM_MS fires once; it
// re-arms only after TILT_REARM_MS continuously below TILT_ALARM_DEG -
// TILT_REARM_HYST_DEG, so rocking around the threshold cannot flood events.
// One timer serves both states (they are exclusive).
const int8_t TILT_EVENT_NONE = 0, TILT_EVENT_ALARM = 1, TILT_EVENT_REARM = 2;
struct TiltState {
  bool armed;
  bool timing;
  unsigned long since;
  int8_t event;  // what this step did
};
constexpr TiltState tiltStep(TiltState s, float tilt, unsigned long now);  // Arduino auto-prototypes land above the struct

constexpr TiltState tiltStep(TiltState s, float tilt, unsigned long now) {
  s.event = TILT_EVENT_NONE;
  bool beyond = s.armed ? tilt > TILT_ALARM_DEG : tilt >= TILT_ALARM_DEG - TILT_REARM_HYST_DEG;
  if (s.armed != beyond) {  // armed & upright, or disarmed & still tilted: restart timer
    s.timing = false;
    return s;
  }
  if (!s.timing) {
    s.timing = true;
    s.since = now;
    return s;
  }
  if (s.armed && now - s.since >= TILT_ALARM_MS) {
    s.armed = false;
    s.timing = false;
    s.event = TILT_EVENT_ALARM;
  } else if (!s.armed && now - s.since >= TILT_REARM_MS) {
    s.armed = true;
    s.timing = false;
    s.event = TILT_EVENT_REARM;
  }
  return s;
}

// Compile-time check: feed a tilt profile at 100 Hz, return alarm count, or
// with firstAlarmMs=true, the time of the first alarm (0 if none).
constexpr float tiltProfile(int profile, unsigned long t) {
  switch (profile) {
    case 0: return 60.0f;                                         // hold beyond threshold
    case 1: return t < 9000 ? 60.0f : 0.0f;                       // short tilt, 9 s
    case 2: return (t / 1000) % 2 ? 50.0f : 40.0f;                // rocking 40/50 every 1 s
    case 3: return t < 11000 ? 60.0f : (t < 31000 ? 40.0f : 60.0f); // stays above re-arm level
    case 4: return t < 11000 ? 60.0f : (t < 17000 ? 0.0f : 60.0f);  // proper re-arm, tilt again
    case 5: return t < 11000 ? -170.0f : 0.0f;                    // capsized (roll near 180)
    default: return 0.0f;
  }
}
constexpr unsigned long simulateTilt(int profile, unsigned long durationMs, bool firstAlarmMs) {
  TiltState s = {true, false, 0, TILT_EVENT_NONE};
  unsigned long alarms = 0;
  for (unsigned long t = 0; t <= durationMs; t += 10) {
    float tilt = tiltProfile(profile, t);
    s = tiltStep(s, tilt < 0 ? -tilt : tilt, t);
    if (s.event == TILT_EVENT_ALARM) {
      if (firstAlarmMs) return t;
      alarms++;
    }
  }
  return firstAlarmMs ? 0 : alarms;
}
static_assert(simulateTilt(0, 60000, true) >= TILT_ALARM_MS && simulateTilt(0, 60000, true) <= TILT_ALARM_MS + 20,
              "held tilt alarms after TILT_ALARM_MS");
static_assert(simulateTilt(0, 60000, false) == 1, "held tilt alarms once, no flood");
static_assert(simulateTilt(1, 60000, false) == 0, "9 s tilt does not alarm");
static_assert(simulateTilt(2, 60000, false) == 0, "rocking around the threshold does not alarm");
static_assert(simulateTilt(3, 60000, false) == 1, "no re-arm while above TILT_ALARM_DEG - hysteresis");
static_assert(simulateTilt(4, 60000, false) == 2, "re-arms after TILT_REARM_MS below, then alarms again");
static_assert(simulateTilt(5, 60000, false) == 1, "capsized (|roll| ~170) alarms");

TiltState tiltState = {true, false, 0, TILT_EVENT_NONE};

// Water confirm/clear state machine, same shape as tiltStep(). water becomes
// 1 after WATER_CONFIRM_MS of continuous wet samples (fires the SOS once) and
// returns to 0 (re-armed) after WATER_CLEAR_MS of continuous dry samples.
const int8_t WATER_EVENT_NONE = 0, WATER_EVENT_ALARM = 1, WATER_EVENT_CLEAR = 2;
struct WaterState {
  bool water;
  bool timing;
  unsigned long since;
  int8_t event;
};
constexpr WaterState waterStep(WaterState s, bool wet, unsigned long now);  // Arduino auto-prototypes land above the struct

constexpr WaterState waterStep(WaterState s, bool wet, unsigned long now) {
  s.event = WATER_EVENT_NONE;
  if (s.water == wet) {  // no change pending: dry while clear, or wet while confirmed
    s.timing = false;
    return s;
  }
  if (!s.timing) {
    s.timing = true;
    s.since = now;
    return s;
  }
  if (!s.water && now - s.since >= WATER_CONFIRM_MS) {
    s.water = true;
    s.timing = false;
    s.event = WATER_EVENT_ALARM;
  } else if (s.water && now - s.since >= WATER_CLEAR_MS) {
    s.water = false;
    s.timing = false;
    s.event = WATER_EVENT_CLEAR;
  }
  return s;
}

// Compile-time check at the real 500 ms sample rate.
constexpr bool waterProfile(int profile, unsigned long t) {
  switch (profile) {
    case 0: return true;                                    // sustained ingress
    case 1: return t >= 1000 && t < 2000;                   // 1 s splash
    case 2: return (t / 500) % 2 == 0;                      // wet/dry alternating every sample
    case 3: return t < 2500 || (t >= 3000 && t < 6500);     // one dry sample restarts the confirm
    case 4: return t < 4000 || t >= 15000;                  // confirm, 11 s dry (clear), wet again
    case 5: return t < 4000 || (t >= 9000 && t < 13000);    // wet again before WATER_CLEAR_MS: no 2nd alarm
    default: return false;
  }
}
constexpr unsigned long simulateWater(int profile, unsigned long durationMs, bool firstAlarmMs) {
  WaterState s = {false, false, 0, WATER_EVENT_NONE};
  unsigned long alarms = 0;
  for (unsigned long t = 0; t <= durationMs; t += WATER_SAMPLE_MS) {
    s = waterStep(s, waterProfile(profile, t), t);
    if (s.event == WATER_EVENT_ALARM) {
      if (firstAlarmMs) return t;
      alarms++;
    }
  }
  return firstAlarmMs ? 0 : alarms;
}
static_assert(simulateWater(0, 60000, true) == WATER_CONFIRM_MS, "sustained water confirms after WATER_CONFIRM_MS");
static_assert(simulateWater(0, 60000, false) == 1, "sustained water alarms once");
static_assert(simulateWater(1, 60000, false) == 0, "1 s splash ignored");
static_assert(simulateWater(2, 60000, false) == 0, "intermittent wet/dry ignored");
static_assert(simulateWater(3, 60000, true) == 3000 + WATER_CONFIRM_MS, "a dry sample restarts the confirm timer");
static_assert(simulateWater(4, 60000, false) == 2, "re-arms after WATER_CLEAR_MS dry, alarms again");
static_assert(simulateWater(5, 60000, false) == 1, "no second alarm without a full clear");

WaterState waterState = {false, false, 0, WATER_EVENT_NONE};
unsigned long lastWaterSampleMs = 0;
bool waterSampled = false;
#if WATER_SENSOR_PROBE
bool probeDriven = false;
unsigned long probeDriveUs = 0;
#endif

void IRAM_ATTR sosISR() {
  sosFlagRaw = true;
  sosIsrTime = millis();
}

unsigned long lastSend = 0;

// Pending-send: a packet is only written when the radio is not mid-TX
// (beginPacket() returns 0 while transmitting). It is built at send time so
// it carries current data, and a new SOS just sets the pending flag on the
// same slot, so it goes out on the very next free radio slot.
bool sendPending = false;
uint32_t seq = 0;  // +1 per transmitted packet incl. SOS repeats; restarts at 0 on reboot

const uint32_t GPS_FIX_MAX_AGE_MS = 3000;

// Tilt state, degrees. acc* = accelerometer-only (kept for the bench comparison).
float filtRoll = 0, filtPitch = 0, accRoll = 0, accPitch = 0;
bool imuStarted = false;
bool imuOk = false;              // MPU6050 found at boot
uint32_t imuReadFailures = 0;    // getEvent() I2C failures since boot
unsigned long lastImuMs = 0, lastImuUs = 0, lastImuLogMs = 0;

float battV = -1.0f;        // -1 until the first reading
bool battLow = false;
int battLowStreak = 0, battOkStreak = 0;
bool battMeasured = false;
unsigned long lastBattMs = 0;

void setup() {
  Serial.begin(115200);
  bootId = esp_random();
  sosBootTag = bootId & 0xFFFF0000;
  Serial.printf("bootId %lu\n", (unsigned long)bootId);

  pinMode(SOS_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(SOS_PIN), sosISR, FALLING);

  analogSetPinAttenuation(BATT_PIN, ADC_11db);  // ~0-3.1 V range, eFuse-calibrated mV

#if WATER_SENSOR_ANALOG
  pinMode(WATER_PIN, INPUT);  // no pull-up: it would lift the dry 0 V reading
  analogSetPinAttenuation(WATER_PIN, ADC_11db);
  Serial.printf("Water sensor: analog module (GPIO33), wet above %lu mV\n", (unsigned long)WATER_ANALOG_WET_MV);
#elif WATER_SENSOR_PROBE
  pinMode(WATER_PIN, INPUT_PULLDOWN);
  pinMode(WATER_PROBE_DRIVE_PIN, OUTPUT);
  digitalWrite(WATER_PROBE_DRIVE_PIN, LOW);
  Serial.println("Water sensor: conductive probe (GPIO25 drive, GPIO33 sense)");
#else
  pinMode(WATER_PIN, INPUT_PULLUP);
  Serial.println("Water sensor: float switch (GPIO33)");
#endif

  // GPS - bigger RX buffer so we don't drop/desync NMEA sentences while
  // calibrateMPU() blocks the loop for ~2.5s at boot
  gpsSerial.begin(9600, SERIAL_8N1, GPS_RX, GPS_TX);
  gpsSerial.setRxBufferSize(1024);

  // LoRa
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

  Serial.printf("LoRa init OK, max-payload airtime ~%lu ms\n", (unsigned long)LORA_AIRTIME_MS);
  // Worst case (max payload); real packets are a few bytes shorter.
  Serial.printf("Duty cycle: normal %.1f%% (%lu/%lu ms), SOS latch %.1f%% (%lu/%lu ms for %lu s)\n",
                100.0 * LORA_AIRTIME_MS / SEND_INTERVAL, (unsigned long)LORA_AIRTIME_MS, SEND_INTERVAL,
                100.0 * LORA_AIRTIME_MS / SOS_REPEAT_MS, (unsigned long)LORA_AIRTIME_MS, SOS_REPEAT_MS,
                SOS_HOLD_MS / 1000);
  printRadioConfig();

  // MPU6050
  Wire.begin(21, 22);
  // A dead IMU must not take the SOS button, water alarm and GPS down with it:
  // run without tilt (alarm off, seaCondition reported as "imu_fail").
  imuOk = mpu.begin();
  if (!imuOk) {
    Serial.println("WARNING: MPU6050 not found. Check wiring. Tilt and capsize alarm DISABLED.");
    return;
  }
  mpu.setAccelerometerRange(MPU6050_RANGE_8_G);
  mpu.setGyroRange(MPU6050_RANGE_500_DEG);
  mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);
  Serial.println("MPU6050 init OK");

  calibrateMPU();
}

void loop() {
  while (gpsSerial.available() > 0) {
    gps.encode(gpsSerial.read());
  }

  // Window expiry first, so a trigger in this same pass starts a new event
  // instead of joining one that is about to end.
  if (sosId && millis() - sosStart >= SOS_HOLD_MS) {
    if (!tiltState.armed || waterState.water) {
      // Still capsized/flooded: keep the same event going rather than going
      // quiet (sos=0) while the condition persists. Same sosId, no flood.
      sosStart = millis();
      Serial.printf("SOS window extended: sosId 0x%08lX, %s still active\n", (unsigned long)sosId,
                    !tiltState.armed ? "tilt" : "water");
    } else {
      Serial.printf("SOS window ended: sosId 0x%08lX\n", (unsigned long)sosId);
      sosId = 0;
      sosType = SOS_TYPE_NONE;
    }
  }

  checkSosButton();
  if (imuOk) {
    updateImu();
    checkTiltAlarm();
  }
  checkWater();
  updateBattery();

  if (millis() - lastSend >= (sosId ? SOS_REPEAT_MS : SEND_INTERVAL)) {
    lastSend = millis();
    sendPending = true;
  }

  if (sendPending) trySendPacket();
}

void updateBattery() {
  if (battMeasured && millis() - lastBattMs < BATT_SAMPLE_MS) return;
  battMeasured = true;
  lastBattMs = millis();

  // 16 calibrated reads take well under 1 ms, so a burst does not stall loop().
  uint32_t sumMv = 0;
  for (int i = 0; i < BATT_SAMPLES; i++) sumMv += analogReadMilliVolts(BATT_PIN);
  float pinMv = (float)sumMv / BATT_SAMPLES;
  if (pinMv < BATT_UNWIRED_MV) {
    battV = -1.0f;
    battLow = false;
    battLowStreak = battOkStreak = 0;
    Serial.printf("BATT pinMv=%.0f -> divider not connected, battV=-1\n", pinMv);
    return;
  }
  battV = pinMv * DIVIDER_RATIO / 1000.0f;
  Serial.printf("BATT pinMv=%.0f battV=%.2f\n", pinMv, battV);  // bench: compare with multimeter

  // battLow needs BATT_LOW_CONFIRM consecutive readings below BATT_LOW_V to
  // set, and the same number at or above it to clear (no flicker at the edge).
  if (battV < BATT_LOW_V) {
    battOkStreak = 0;
    if (++battLowStreak >= BATT_LOW_CONFIRM && !battLow) {
      battLow = true;
      Serial.printf("BATTERY LOW: %.2f V (< %.2f V)\n", battV, BATT_LOW_V);
    }
  } else {
    battLowStreak = 0;
    if (++battOkStreak >= BATT_LOW_CONFIRM && battLow) {
      battLow = false;
      Serial.printf("Battery OK again: %.2f V\n", battV);
    }
  }
}

void checkSosButton() {
  if (debouncedSosState == LOW) {
    if (digitalRead(SOS_PIN) == LOW) {
      pinHighTiming = false;
    } else if (!pinHighTiming) {
      pinHighTiming = true;
      pinHighSince = millis();
    } else if (millis() - pinHighSince >= SOS_REARM_MS) {
      debouncedSosState = HIGH;
      pinHighTiming = false;
      // Test hook (TEST_PLAN M2a): released_ms is when the pin first read HIGH.
      Serial.printf("SOS ARMED at %lu ms (released_ms %lu, +%lu ms)\n",
                    millis(), pinHighSince, millis() - pinHighSince);
    }
  }

  // Pull the ISR-set flag/time atomically (disable interrupts briefly so
  // we don't read sosIsrTime while the ISR is mid-write to it).
  noInterrupts();
  bool flagged = sosFlagRaw;
  unsigned long isrTime = sosIsrTime;
  interrupts();

  if (!flagged) return;

  // Debounce: only accept the edge once it's held for SOS_DEBOUNCE_DELAY
  // past the ISR timestamp, using real elapsed time rather than loop()
  // cadence, so it doesn't matter how much loop() got delayed elsewhere.
  if (millis() - isrTime < SOS_DEBOUNCE_DELAY) return;

  bool reading = digitalRead(SOS_PIN); // confirm pin is still actually LOW
  noInterrupts();
  sosFlagRaw = false; // clear so we don't reprocess this same edge
  interrupts();

  // Edges while disarmed are release bounce or a held button: ignore.
  if (reading != LOW || debouncedSosState != HIGH) return;
  debouncedSosState = LOW;
  raiseSos(SOS_TYPE_BUTTON);
}

// The ONE SOS transport for the button and every automatic alarm: same sosId
// generation, latch window, repeat rate and TX priority.
// Rule for a trigger while a window is active: no new sosId and the event's
// sosType does NOT change (first trigger wins). The backend stores one type
// per event (sos_events.sos_type), so a mid-window change could not be shown;
// the extra trigger is only logged on Serial.
void raiseSos(uint8_t type) {
  if (sosId) {
    Serial.printf("SOS %s joined active event 0x%08lX (event type stays %s)\n",
                  SOS_TYPE_LABEL[type], (unsigned long)sosId, SOS_TYPE_LABEL[sosType]);
    return;
  }
  sosId = sosBootTag | ++sosCounter;
  if (sosId == sosBootTag) sosId = sosBootTag | ++sosCounter; // skip low half 0 on wrap
  sosType = type;
  sosStart = millis();
  lastSend = sosStart;  // repeat cadence counts from this trigger
  sendPending = true;   // send on the next free radio slot
  Serial.printf("SOS %s: new sosId 0x%08lX\n", SOS_TYPE_LABEL[type], (unsigned long)sosId);
}

void checkWater() {
#if WATER_SENSOR_ANALOG
  if (waterSampled && millis() - lastWaterSampleMs < WATER_SAMPLE_MS) return;
  waterSampled = true;
  lastWaterSampleMs = millis();
  uint32_t mv = analogReadMilliVolts(WATER_PIN);
  static uint8_t logEvery = 0;
  if (++logEvery >= 10) {  // every 5 s: enough to calibrate WATER_ANALOG_WET_MV
    logEvery = 0;
    Serial.printf("WATER mV=%lu (wet above %lu)\n", (unsigned long)mv, (unsigned long)WATER_ANALOG_WET_MV);
  }
  applyWaterSample(mv > WATER_ANALOG_WET_MV);
#elif WATER_SENSOR_PROBE
  // Two-phase, no delay(): drive the probe, read it on a later loop() pass
  // once WATER_PROBE_SETTLE_US has passed, then switch the drive off again so
  // the electrodes carry current only while sampling (slows electrolysis).
  if (probeDriven) {
    if (micros() - probeDriveUs < WATER_PROBE_SETTLE_US) return;
    bool wet = digitalRead(WATER_PIN) == HIGH;
    digitalWrite(WATER_PROBE_DRIVE_PIN, LOW);
    probeDriven = false;
    applyWaterSample(wet);
    return;
  }
  if (waterSampled && millis() - lastWaterSampleMs < WATER_SAMPLE_MS) return;
  waterSampled = true;
  lastWaterSampleMs = millis();
  digitalWrite(WATER_PROBE_DRIVE_PIN, HIGH);
  probeDriven = true;
  probeDriveUs = micros();
#else
  if (waterSampled && millis() - lastWaterSampleMs < WATER_SAMPLE_MS) return;
  waterSampled = true;
  lastWaterSampleMs = millis();
  applyWaterSample(digitalRead(WATER_PIN) == WATER_FLOAT_WET_LEVEL);
#endif
}

void applyWaterSample(bool wet) {
  waterState = waterStep(waterState, wet, millis());
  if (waterState.event == WATER_EVENT_ALARM) {
    Serial.printf("WATER ALARM at %lu ms: wet for %lu ms\n", millis(), WATER_CONFIRM_MS);
    raiseSos(SOS_TYPE_WATER);
  } else if (waterState.event == WATER_EVENT_CLEAR) {
    Serial.printf("WATER CLEARED / re-armed at %lu ms: dry for %lu ms\n", millis(), WATER_CLEAR_MS);
  }
}

void checkTiltAlarm() {
  float tilt = max(fabsf(filtRoll), fabsf(filtPitch));
  tiltState = tiltStep(tiltState, tilt, millis());
  if (tiltState.event == TILT_EVENT_ALARM) {
    Serial.printf("TILT ALARM at %lu ms: %.1f deg > %.1f for %lu ms\n",
                  millis(), tilt, TILT_ALARM_DEG, TILT_ALARM_MS);
    raiseSos(SOS_TYPE_TILT);
  } else if (tiltState.event == TILT_EVENT_REARM) {
    Serial.printf("TILT RE-ARMED at %lu ms: %.1f deg < %.1f for %lu ms\n",
                  millis(), tilt, TILT_ALARM_DEG - TILT_REARM_HYST_DEG, TILT_REARM_MS);
  }
}

// Runs in setup() only (blocking is fine there). A calibration taken while the
// unit moves would bake motion into the offsets, so it is rejected and retried
// when any accel axis varies too much, at most CALIB_MAX_ATTEMPTS times.
void calibrateMPU() {
  const int samples = 500;
  for (int attempt = 1; attempt <= CALIB_MAX_ATTEMPTS; attempt++) {
    Serial.printf("Calibrating MPU6050 (attempt %d/%d) - keep it still and level...\n",
                  attempt, CALIB_MAX_ATTEMPTS);
    // double: E[x^2] - E[x]^2 on ~9.8 m/s^2 values loses too much precision in float.
    double sumA[3] = {0, 0, 0}, sumSqA[3] = {0, 0, 0}, sumG[3] = {0, 0, 0};

    for (int i = 0; i < samples; i++) {
      sensors_event_t accel, gyroEvt, temp;
      mpu.getEvent(&accel, &gyroEvt, &temp);
      const float a[3] = {accel.acceleration.x, accel.acceleration.y, accel.acceleration.z};
      const float g[3] = {gyroEvt.gyro.x, gyroEvt.gyro.y, gyroEvt.gyro.z};
      for (int k = 0; k < 3; k++) {
        sumA[k] += a[k];
        sumSqA[k] += (double)a[k] * a[k];
        sumG[k] += g[k];
      }
      delay(5);
    }

    double var[3];
    for (int k = 0; k < 3; k++) var[k] = sumSqA[k] / samples - (sumA[k] / samples) * (sumA[k] / samples);
    if (var[0] > CALIB_MAX_ACCEL_VAR || var[1] > CALIB_MAX_ACCEL_VAR || var[2] > CALIB_MAX_ACCEL_VAR) {
      Serial.printf("Calibration REJECTED: accel variance x=%.4f y=%.4f z=%.4f (m/s^2)^2 > %.4f, unit is moving\n",
                    var[0], var[1], var[2], CALIB_MAX_ACCEL_VAR);
      delay(1000);
      continue;
    }

    accelOffsetX = sumA[0] / samples;
    accelOffsetY = sumA[1] / samples;
    accelOffsetZ = (sumA[2] / samples) - 9.81;
    gyroOffsetX = sumG[0] / samples;
    gyroOffsetY = sumG[1] / samples;
    gyroOffsetZ = sumG[2] / samples;
    Serial.printf("Calibration done: accel var x=%.4f y=%.4f z=%.4f, gyro offset x=%.4f y=%.4f rad/s\n",
                  var[0], var[1], var[2], gyroOffsetX, gyroOffsetY);
    return;
  }
  Serial.println("WARNING: calibration failed; using zero offsets. Tilt is not levelled and gyro "
                 "bias is uncorrected (the accelerometer term still bounds drift).");
}

constexpr float wrap180(float a) {
  while (a > 180.0f) a -= 360.0f;
  while (a < -180.0f) a += 360.0f;
  return a;
}

// angle = ALPHA*(angle + rate*dt) + (1-ALPHA)*accelAngle, written as
// predicted + (1-ALPHA)*(accel - predicted) on the WRAPPED difference, so a
// capsized boat near +/-180 deg roll is not averaged to 0 when 179 meets -179.
constexpr float complementary(float angle, float rateDps, float dt, float accelAngle) {
  float predicted = angle + rateDps * dt;
  return wrap180(predicted + (1.0f - FILTER_ALPHA) * wrap180(accelAngle - predicted));
}

// Compile-time self-checks of the exact filter code (no host compiler available).
constexpr float runFilter(float angle, float rateDps, float accelAngle, int steps) {
  for (int i = 0; i < steps; i++) angle = complementary(angle, rateDps, 0.01f, accelAngle);
  return angle;
}
static_assert(complementary(10.0f, 0, 0.01f, 10.0f) == 10.0f, "steady state holds");
static_assert(runFilter(0, 0, 30.0f, 500) > 29.9f && runFilter(0, 0, 30.0f, 500) < 30.1f,
              "converges to the accel angle (5 s at 100 Hz)");
static_assert(complementary(0, 10.0f, 0.01f, 0) > 0.09f && complementary(0, 10.0f, 0.01f, 0) < 0.1f,
              "integrates gyro: 10 deg/s x 10 ms x ALPHA");
static_assert(complementary(179.0f, 0, 0.01f, -179.0f) > 178.0f ||
              complementary(179.0f, 0, 0.01f, -179.0f) < -178.0f, "no collapse to 0 across +/-180");
static_assert(runFilter(179.0f, 0, -179.0f, 500) < -178.9f, "converges across the wrap");
static_assert(wrap180(190.0f) == -170.0f && wrap180(-190.0f) == 170.0f, "wrap180");

void updateImu() {
  if (imuStarted && millis() - lastImuMs < IMU_PERIOD_MS) return;
  lastImuMs = millis();

  sensors_event_t accel, gyroEvt, temp;
  if (!mpu.getEvent(&accel, &gyroEvt, &temp)) {
    imuReadFailures++;  // I2C error: keep the last good angles, don't feed garbage
    return;
  }
  unsigned long nowUs = micros();

  float ax = accel.acceleration.x - accelOffsetX;
  float ay = accel.acceleration.y - accelOffsetY;
  float az = accel.acceleration.z - accelOffsetZ;
  accRoll  = atan2(ay, az) * RAD_TO_DEG;
  accPitch = atan2(-ax, sqrt(ay * ay + az * az)) * RAD_TO_DEG;

  if (!imuStarted) {  // seed from the accelerometer, no gyro history yet
    filtRoll = accRoll;
    filtPitch = accPitch;
    lastImuUs = nowUs;
    imuStarted = true;
    return;
  }
  float dt = (nowUs - lastImuUs) * 1e-6f;
  lastImuUs = nowUs;
  if (dt > 0.1f) dt = 0.1f;  // after a long stall, don't integrate one huge gyro step

  // Adafruit gives rad/s. Roll is rotation about X, pitch about Y (same axes as
  // the atan2 terms above); bench-check the sign, flip here if filtered opposes accel.
  float rollRate  = (gyroEvt.gyro.x - gyroOffsetX) * RAD_TO_DEG;
  float pitchRate = (gyroEvt.gyro.y - gyroOffsetY) * RAD_TO_DEG;
  filtRoll  = complementary(filtRoll, rollRate, dt, accRoll);
  filtPitch = complementary(filtPitch, pitchRate, dt, accPitch);

  if (IMU_LOG && millis() - lastImuLogMs >= IMU_LOG_MS) {
    lastImuLogMs = millis();
    Serial.printf("IMU,%lu,%.2f,%.2f,%.2f,%.2f\n", millis(), accRoll, accPitch, filtRoll, filtPitch);
  }
}

void trySendPacket() {
  // Radio still transmitting the previous packet: stay pending, retry next loop.
  if (!LoRa.beginPacket()) return;

  // TinyGPS++ never clears location.isValid() after fix loss (verified in
  // 1.0.3 source), so freshness comes from age(): no update for 3 s = no fix.
  bool gpsFix = gps.location.isValid() && gps.location.age() < GPS_FIX_MAX_AGE_MS;
  long fixAgeMs = gps.location.isValid() ? (long)min(gps.location.age(), (uint32_t)999999) : -1;
  double lat = gpsFix ? gps.location.lat() : 0.0;
  double lng = gpsFix ? gps.location.lng() : 0.0;
  float speedKmph = gpsFix && gps.speed.isValid() ? gps.speed.kmph() : 0.0;
  uint32_t gpsUtc = gps.time.isValid() ? gps.time.value() : 0; // HHMMSScc

  // Filtered tilt from updateImu(). seaCondition is a calm/rough TILT label,
  // not a sea-state (wave) measurement.
  float roll = filtRoll, pitch = filtPitch;
  String seaCondition = !imuOk ? "imu_fail"
                      : (fabsf(roll) > SEA_ROUGH_DEG || fabsf(pitch) > SEA_ROUGH_DEG) ? "rough" : "calm";

  String packet = BOAT_ID ",";
  packet += gpsFix ? "1," : "0,";
  packet += String(lat, 6) + ",";
  packet += String(lng, 6) + ",";
  packet += String(speedKmph, 1) + ",";
  packet += String(roll, 1) + ",";
  packet += String(pitch, 1) + ",";
  packet += seaCondition + ",";
  packet += sosId ? "1," : "0,";
  // Fields 10-18 appended; fields 1-9 keep their order for old parsers.
  packet += String(seq++) + ",";
  packet += String(fixAgeMs) + ",";
  packet += String(sosId) + ",";
  packet += String(gpsUtc) + ",";
  packet += String(bootId) + ",";
  packet += String(battV, 2) + ",";
  packet += battLow ? "1," : "0,";
  packet += String(sosType) + ",";
  packet += waterState.water ? "1" : "0";
  if (packet.length() > LORA_MAX_PAYLOAD) Serial.println("WARNING: packet exceeds LORA_MAX_PAYLOAD, airtime budget invalid");

  LoRa.print(packet);
  LoRa.endPacket(true);
  sendPending = false;

  Serial.println("Sent: " + packet);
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
