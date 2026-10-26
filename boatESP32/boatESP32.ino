#include <TinyGPS++.h>
#include <HardwareSerial.h>
#include <SPI.h>
#include <LoRa.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>

// ---- GPS setup ----
TinyGPSPlus gps;
HardwareSerial gpsSerial(2);
#define GPS_RX 26   // change to 26 if D16 isn't broken out on your board
#define GPS_TX 27   // change to 27 if D17 isn't broken out on your board

// ---- LoRa setup ----
#define LORA_SS   5
#define LORA_RST  14
#define LORA_DIO0 4
#define LORA_FREQ 433E6  // change to 915E6 if using a 915MHz module

// ---- MPU6050 setup ----
Adafruit_MPU6050 mpu;

float accelOffsetX = 0, accelOffsetY = 0, accelOffsetZ = 0;
float gyroOffsetX = 0, gyroOffsetY = 0, gyroOffsetZ = 0;

// ---- SOS button ----
// Moved to interrupt-driven detection. At SF12, LoRa.endPacket() can block
// loop() for 1.5-2+ seconds of airtime, and with a short SEND_INTERVAL for
// testing, loop() can end up spending almost all its time inside
// sendPacket(). A polled digitalRead() in loop() can simply never run
// during that window, so a press+release can be missed entirely. An
// interrupt fires the instant the pin changes, independent of whatever
// loop() is doing, so we can't miss the event anymore.
#define SOS_PIN 13

volatile bool sosFlagRaw = false;      // set true by ISR on falling edge
volatile unsigned long sosIsrTime = 0; // millis() at time of ISR fire

bool sosActive = false;
bool debouncedSosState = HIGH;         // confirmed/stable logical state
unsigned long lastSosDebounceTime = 0;
const unsigned long SOS_DEBOUNCE_DELAY = 50;

void IRAM_ATTR sosISR() {
  sosFlagRaw = true;
  sosIsrTime = millis();
}

unsigned long lastSend = 0;


const unsigned long SEND_INTERVAL = 1000;

void setup() {
  Serial.begin(115200);

  LoRa.setTxPower(20);           
  LoRa.setSpreadingFactor(12);   
  LoRa.setSignalBandwidth(125E3);

  pinMode(SOS_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(SOS_PIN), sosISR, FALLING);

  // GPS - bigger RX buffer so we don't drop/desync NMEA sentences while
  // calibrateMPU() blocks the loop for ~2.5s at boot
  gpsSerial.begin(9600, SERIAL_8N1, GPS_RX, GPS_TX);
  gpsSerial.setRxBufferSize(1024);

  // LoRa
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  if (!LoRa.begin(LORA_FREQ)) {
    Serial.println("LoRa init failed. Check wiring.");
    while (1);
  }

  Serial.println("LoRa init OK");

  // MPU6050
  Wire.begin(21, 22);
  if (!mpu.begin()) {
    Serial.println("MPU6050 not found. Check wiring.");
    while (1);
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

  checkSosButton();

  if (millis() - lastSend >= SEND_INTERVAL) {
    lastSend = millis();
    sendPacket();
  }
}

void checkSosButton() {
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

  if (reading == LOW && debouncedSosState == HIGH) {
    debouncedSosState = LOW;
    sosActive = true;
    sendPacket();       // fire immediately, once, on confirmed press
    sosActive = false;  // reset so normal interval resumes
  } else if (reading == HIGH) {
    debouncedSosState = HIGH; // button released, arm for next press
  }
}

void calibrateMPU() {
  Serial.println("Calibrating MPU6050 - keep it still and level...");

  const int samples = 500;
  float sumAx = 0, sumAy = 0, sumAz = 0;
  float sumGx = 0, sumGy = 0, sumGz = 0;

  for (int i = 0; i < samples; i++) {
    sensors_event_t accel, gyroEvt, temp;
    mpu.getEvent(&accel, &gyroEvt, &temp);

    sumAx += accel.acceleration.x;
    sumAy += accel.acceleration.y;
    sumAz += accel.acceleration.z;
    sumGx += gyroEvt.gyro.x;
    sumGy += gyroEvt.gyro.y;
    sumGz += gyroEvt.gyro.z;

    delay(5);
  }

  accelOffsetX = sumAx / samples;
  accelOffsetY = sumAy / samples;
  accelOffsetZ = (sumAz / samples) - 9.81;

  gyroOffsetX = sumGx / samples;
  gyroOffsetY = sumGy / samples;
  gyroOffsetZ = sumGz / samples;

  Serial.println("Calibration done.");
}

void sendPacket() {
  float lat = gps.location.isValid() ? gps.location.lat() : 0.0;
  float lng = gps.location.isValid() ? gps.location.lng() : 0.0;
  float speedKmph = gps.speed.isValid() ? gps.speed.kmph() : 0.0;
  bool gpsFix = gps.location.isValid();

  sensors_event_t accel, gyroEvt, temp;
  mpu.getEvent(&accel, &gyroEvt, &temp);

  float ax = accel.acceleration.x - accelOffsetX;
  float ay = accel.acceleration.y - accelOffsetY;
  float az = accel.acceleration.z - accelOffsetZ;

  float roll  = atan2(ay, az) * 180.0 / PI;
  float pitch = atan2(-ax, sqrt(ay * ay + az * az)) * 180.0 / PI;

  String seaCondition = (abs(roll) > 15 || abs(pitch) > 15) ? "rough" : "calm";

  String packet = "B1,";
  packet += gpsFix ? "1," : "0,";
  packet += String(lat, 6) + ",";
  packet += String(lng, 6) + ",";
  packet += String(speedKmph, 1) + ",";
  packet += String(roll, 1) + ",";
  packet += String(pitch, 1) + ",";
  packet += seaCondition + ",";
  packet += sosActive ? "1" : "0";

  LoRa.beginPacket();
  LoRa.print(packet);
  LoRa.endPacket(true);

  Serial.println("Sent: " + packet);
}