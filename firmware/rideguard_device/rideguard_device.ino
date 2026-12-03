// RideGuard - the full device program: crash state machine + Wi-Fi + server
//   UPLINK   - sends the state and g to the server every 2 s       (POST /api/status)
//   DOWNLINK - gets back the impact threshold set on the web page   (reply: "2.5")
//   UPLINK   - sends the crash when the rider did not press in 12 s (POST /api/crash)
//   DOWNLINK - gets back "notified" when the contact got the Telegram message
//              -> the buzzer changes to a slow long beep so the rider knows help was called
//   UPLINK   - tells the server when the rider stops the alarm      (POST /api/ok)

#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <esp_now.h>
#include <esp_arduino_version.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Wi-Fi name, Wi-Fi password and server IP are in secrets.h (not on GitHub).
// First time: copy secrets.example.h to secrets.h and fill it in.
#include "secrets.h"

#define PASSIVE_BUZZER 1 

const int BUZZER_PIN = 4;
const int BUTTON_PIN = 13;
const int SDA_PIN = 21;
const int SCL_PIN = 22;

const unsigned long PERIOD = 50; // 50 ms tick for all tasks
unsigned long lastTime = 0;

// Settings (in g and in ticks; 1 tick = 50 ms)
const float STILL_LOW = 0.85;
const float STILL_HIGH = 1.15;
const int SETTLE_TIMEOUT = 100;   // 5 s
const int STILL_TIME = 60;        // 3 s
const int COUNTDOWN_TIME = 240;   // 12 s
const int STATUS_TIME = 40;       // send status every 2 s

// Shared variables (each one is written by only ONE task)
float gForce_g = 1.0;              // written by Sensor task (total g)
unsigned char buttonPressed_g = 0; // written by Button task
unsigned char alarmMode_g = 0;     // written by Crash task (0 off, 1 countdown, 2 alarm, 3 alarm + notified)
float peakG_g = 0;                 // written by Crash task (biggest g of the last impact)
int crashCount_g = 0;              // written by Crash task (+1 each time we enter ALERTSEND)
int okCount_g = 0;                 // written by Crash task (+1 each time the rider stops the alarm)
float threshold_g = 2.5;           // written by Network task (comes from the web page)
unsigned char notified_g = 0;      // written by Network task (1 = contact got the message)

// blind spot risk received from the BlindCycle ESP32
// (written only by the ESP-NOW receive function)
// risk values: 0 = SAFE, 1 = WARNING, 2 = CRITICAL, 3 = unknown / error
volatile unsigned char blindLeft_g = 3;
volatile unsigned char blindRight_g = 3;
volatile unsigned long blindTime_g = 0;   // millis() when the last message arrived
volatile unsigned char blindGotOne_g = 0; // 1 after the first message
const unsigned long BLIND_VALID_MS = 15000; // older than this = no link

// OLED screen
Adafruit_SSD1306 display(128, 64, &Wire, -1);
int screenOK = 0; // 1 if the screen was found

void buzzerOn() {
  if (PASSIVE_BUZZER == 1) {
    tone(BUZZER_PIN, 2000);
  }
  else {
    digitalWrite(BUZZER_PIN, HIGH);
  }
}

void buzzerOff() {
  if (PASSIVE_BUZZER == 1) {
    noTone(BUZZER_PIN);
  }
  else {
    digitalWrite(BUZZER_PIN, LOW);
  }
}

// Chip types
const int CHIP_NONE = 0;
const int CHIP_LSM303DLHC = 1;
const int CHIP_LSM303D = 2;
const int CHIP_ADXL345 = 3;
const int CHIP_MMA8452 = 4;

int chipType = CHIP_NONE; // which chip we found (set once in setup)
int accelAddr = 0x1D;     // I2C address of the chip we found

// Accelerometer variables (written only by the Sensor task; gForce_g is below)
float accX_g = 0;
float accY_g = 0;
float accZ_g = 0;
int sensorOK_g = 0; // 1 = the sensor answered on the last read, 0 = it did not
float scale_g = 1.0; // calibration: every reading is multiplied by this (set once in setup)

// Write one value into one register of the sensor
void writeRegister(int addr, int reg, int value) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

// Read one register of the sensor. Gives -1 if the sensor did not answer.
int readRegister(int addr, int reg) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.endTransmission(false); // false = keep the bus (some chips need this)
  Wire.requestFrom((uint8_t)addr, (uint8_t)1);
  if (Wire.available() < 1) {
    return -1;
  }
  return Wire.read();
}

// Returns 1 if a device answers at this address, 0 if not
int deviceThere(int addr) {
  Wire.beginTransmission(addr);
  if (Wire.endTransmission() == 0) {
    return 1;
  }
  return 0;
}

// Print one ID line, like:  Chip at 0x1D: WHO_AM_I (reg 0xF) = 0x49
void printID(int addr, int reg, int value) {
  Serial.print("  Chip at 0x");
  Serial.print(addr, HEX);
  Serial.print(": WHO_AM_I (reg 0x");
  Serial.print(reg, HEX);
  Serial.print(") = 0x");
  Serial.println(value, HEX);
}

// Ask the chip at one address who it is. Sets chipType and accelAddr if known.
void checkAddress(int addr) {
  if (chipType != CHIP_NONE) {
    return; // already found one
  }
  if (deviceThere(addr) == 0) {
    return;
  }
  int id0F = readRegister(addr, 0x0F);
  int id00 = readRegister(addr, 0x00);
  int id0D = readRegister(addr, 0x0D);
  printID(addr, 0x0F, id0F);
  printID(addr, 0x00, id00);
  printID(addr, 0x0D, id0D);

  if (id0F == 0x49) {
    chipType = CHIP_LSM303D;
    accelAddr = addr;
    Serial.println("  -> LSM303D");
  }
  else if (id00 == 0xE5) {
    chipType = CHIP_ADXL345;
    accelAddr = addr;
    Serial.println("  -> ADXL345");
  }
  else if (id0D == 0x2A) {
    chipType = CHIP_MMA8452;
    accelAddr = addr;
    Serial.println("  -> MMA8452");
  }
}

// Find which accelerometer is connected
void detectChip() {
  Serial.println("Asking the sensor who it is...");
  if (deviceThere(0x19) == 1) {
    chipType = CHIP_LSM303DLHC;
    accelAddr = 0x19;
    Serial.println("  Chip at 0x19 -> LSM303DLHC");
    return;
  }
  checkAddress(0x1D);
  checkAddress(0x1E);
  checkAddress(0x1C);
  checkAddress(0x53);
  if (chipType == CHIP_NONE) {
    Serial.println("  unknown chip! Copy the ID lines above and send them.");
  }
}

// Set up the sensor
void setupAccelerometer() {
  if (chipType == CHIP_LSM303DLHC) {
    writeRegister(accelAddr, 0x20, 0x57);
    writeRegister(accelAddr, 0x23, 0x28);
  }
  else if (chipType == CHIP_LSM303D) {
    writeRegister(accelAddr, 0x20, 0x57);
    writeRegister(accelAddr, 0x21, 0x18);
  }
  else if (chipType == CHIP_ADXL345) {
    writeRegister(accelAddr, 0x31, 0x0B);
    writeRegister(accelAddr, 0x2C, 0x0A);
    writeRegister(accelAddr, 0x2D, 0x08);
  }
  else if (chipType == CHIP_MMA8452) {
    writeRegister(accelAddr, 0x2A, 0x00);
    writeRegister(accelAddr, 0x0E, 0x02);
    writeRegister(accelAddr, 0x2A, 0x19);
  }
}

// Read x, y, z from the sensor and compute the total g
void readAccelerometer() {
  if (chipType == CHIP_NONE) {
    sensorOK_g = 0;
    return;
  }

  // 1) Which register holds X, and how many g is 1 unit, for this chip
  int firstReg = 0x28;
  float gPerUnit = 0.004;
  if (chipType == CHIP_LSM303DLHC) {
    firstReg = 0x28 | 0x80; // 0x80 = read the next registers too
    gPerUnit = 0.004;       // 12-bit, +-8 g: 4 mg per unit
  }
  else if (chipType == CHIP_LSM303D) {
    firstReg = 0x28 | 0x80;
    gPerUnit = 0.000244;    // 16-bit, +-8 g: 0.244 mg per unit
  }
  else if (chipType == CHIP_ADXL345) {
    firstReg = 0x32;
    gPerUnit = 0.0039;      // full resolution: 3.9 mg per unit
  }
  else if (chipType == CHIP_MMA8452) {
    firstReg = 0x01;
    gPerUnit = 0.0039;      // 12-bit, +-8 g: 256 units per g
  }

  // 2) Ask for 6 bytes (x, y, z, 2 bytes each)
  Wire.beginTransmission(accelAddr);
  Wire.write(firstReg);
  Wire.endTransmission(false);
  Wire.requestFrom((uint8_t)accelAddr, (uint8_t)6);
  if (Wire.available() < 6) {
    sensorOK_g = 0;
    return; // sensor did not answer, keep the old values
  }
  sensorOK_g = 1;
  int b0 = Wire.read();
  int b1 = Wire.read();
  int b2 = Wire.read();
  int b3 = Wire.read();
  int b4 = Wire.read();
  int b5 = Wire.read();

  // 3) Put the 2 bytes of each axis together (16-bit number)
  int16_t rawX;
  int16_t rawY;
  int16_t rawZ;
  if (chipType == CHIP_MMA8452) {
    // MMA8452 sends the HIGH byte first, then keep the top 12 bits
    rawX = (int16_t)(b0 << 8 | b1) >> 4;
    rawY = (int16_t)(b2 << 8 | b3) >> 4;
    rawZ = (int16_t)(b4 << 8 | b5) >> 4;
  }
  else {
    // The others send the LOW byte first
    rawX = (int16_t)(b1 << 8 | b0);
    rawY = (int16_t)(b3 << 8 | b2);
    rawZ = (int16_t)(b5 << 8 | b4);
    if (chipType == CHIP_LSM303DLHC) {
      // LSM303DLHC: only the top 12 bits are used
      rawX = rawX >> 4;
      rawY = rawY >> 4;
      rawZ = rawZ >> 4;
    }
  }

  // 4) Change to g, then apply the calibration
  accX_g = rawX * gPerUnit * scale_g;
  accY_g = rawY * gPerUnit * scale_g;
  accZ_g = rawZ * gPerUnit * scale_g;
  gForce_g = sqrt(accX_g * accX_g + accY_g * accY_g + accZ_g * accZ_g);
}

// Calibration (done once, in setup).
// When the sensor lies flat and still, the total must be exactly 1.00 g (gravity).
// Our sensor showed about 0.85 g, so we measure it for 2 s (40 readings),
// take the average, and choose scale_g so that the average becomes 1.00 g.
// Example: average = 0.85  ->  scale_g = 1 / 0.85 = 1.18
// If the sensor moves during the 2 s, we try again (up to 5 times).
void calibrateAccelerometer() {
  if (chipType == CHIP_NONE) {
    return; // no sensor, nothing to calibrate
  }
  Serial.println("Calibrating: keep the sensor FLAT and STILL...");
  scale_g = 1.0; // no correction while we measure
  delay(1000);   // give the sensor time to start

  int tries = 0;
  while (tries < 5) {
    tries = tries + 1;
    float sum = 0;
    float smallest = 100;
    float biggest = 0;
    int good = 0;
    for (int n = 0; n < 40; n++) {
      readAccelerometer();
      if (sensorOK_g == 1) {
        sum = sum + gForce_g;
        good = good + 1;
        if (gForce_g < smallest) {
          smallest = gForce_g;
        }
        if (gForce_g > biggest) {
          biggest = gForce_g;
        }
      }
      delay(50);
    }

    if (good < 30) {
      Serial.println("  sensor did not answer, no calibration (scale = 1.00)");
      return;
    }
    float average = sum / good;
    Serial.print("  try ");
    Serial.print(tries);
    Serial.print(": average = ");
    Serial.print(average);
    Serial.print(" g, it moved by ");
    Serial.print(biggest - smallest);
    Serial.println(" g");

    // Good if it did not move (less than 0.10 g change) and the average makes sense
    if (biggest - smallest < 0.10 && average > 0.5 && average < 1.5) {
      scale_g = 1.0 / average;
      Serial.print("  Calibration done, scale = ");
      Serial.println(scale_g);
      return;
    }
    Serial.println("  it moved (or the value is strange), trying again...");
  }
  Serial.println("  could not calibrate, using no correction (scale = 1.00)");
  scale_g = 1.0;
}

// Sensor task
// Reads the accelerometer every tick (50 ms). Every 20 ticks (1 s) it sends the
// setup again (in case the sensor lost contact) and prints the g value.
// If no accelerometer was found, you can type a g value instead (like before).
void TickFct_Sensor() {
  static int count = 0;

  if (chipType == CHIP_NONE) {
    if (Serial.available() > 0) {
      float value = Serial.parseFloat();
      if (value > 0) {
        gForce_g = value;
        Serial.print("   g is now ");
        Serial.println(gForce_g);
      }
    }
    return;
  }

  readAccelerometer();
  count = count + 1;
  if (count >= 20) {
    count = 0;
    setupAccelerometer();
    if (sensorOK_g == 0) {
      Serial.println("   sensor not answering (check contact)");
    }
    else {
      Serial.print("   g = ");
      Serial.println(gForce_g);
    }
  }
}

// Button state machine
enum BT_States { BT_SMStart, BT_Released, BT_Pressed } BT_State;

void TickFct_Button() {
  int b = digitalRead(BUTTON_PIN);

  switch (BT_State) { // Transitions
    case BT_SMStart:
      BT_State = BT_Released;
      break;
    case BT_Released:
      if (b == LOW) {   // pressed
        BT_State = BT_Pressed;
        buttonPressed_g = 1;
      }
      else {
        BT_State = BT_Released;
        buttonPressed_g = 0;
      }
      break;
    case BT_Pressed:
      buttonPressed_g = 0;
      if (b == HIGH) {  // released
        BT_State = BT_Released;
      }
      else {
        BT_State = BT_Pressed;
      }
      break;
    default:
      BT_State = BT_SMStart;
      break;
  } // Transitions
}

// Crash detection state machine
enum CD_States { CD_SMStart, CD_Init, CD_Riding, CD_Settle, CD_Still, CD_Countdown, CD_AlertSend } CD_State;

String stateName() {
  if (CD_State == CD_Riding) return "RIDING";
  if (CD_State == CD_Settle) return "SETTLE";
  if (CD_State == CD_Still) return "STILL";
  if (CD_State == CD_Countdown) return "COUNTDOWN";
  if (CD_State == CD_AlertSend) return "ALERTSEND";
  return "INIT";
}

void TickFct_Crash() {
  static int i = 0; // ticks since the impact (in Settle and Still)
  static int j = 0; // ticks in Still
  static int k = 0; // ticks in Countdown

  unsigned char isStill = 0;
  if (gForce_g > STILL_LOW && gForce_g < STILL_HIGH) {
    isStill = 1;
  }

  switch (CD_State) { // Transitions
    case CD_SMStart:
      CD_State = CD_Init;
      break;

    case CD_Init:
      CD_State = CD_Riding;
      Serial.println("State: RIDING");
      break;

    case CD_Riding:
      if (gForce_g >= threshold_g) {
        CD_State = CD_Settle;
        i = 0;
        peakG_g = gForce_g;
        Serial.println("State: SETTLE (impact detected, waiting to see if bike stops)");
      }
      break;

    case CD_Settle:
      if (isStill == 1) {
        CD_State = CD_Still;
        j = 0;
        Serial.println("State: STILL (bike stopped, checking for 3 s)");
      }
      else if (i >= SETTLE_TIMEOUT) {
        CD_State = CD_Riding;
        Serial.println("State: RIDING (still moving, it was just a bump)");
      }
      break;

    case CD_Still:
      if (isStill == 0) {
        CD_State = CD_Settle;
        Serial.println("State: SETTLE (moved again)");
      }
      else if (j >= STILL_TIME) {
        CD_State = CD_Countdown;
        k = 0;
        Serial.println("State: COUNTDOWN (press the button if you are OK!)");
      }
      break;

    case CD_Countdown:
      if (buttonPressed_g == 1) {
        CD_State = CD_Riding;
        Serial.println("State: RIDING (rider cancelled, they are OK)");
      }
      else if (k >= COUNTDOWN_TIME) {
        CD_State = CD_AlertSend;
        crashCount_g = crashCount_g + 1; // tells the Network task to send the crash
        Serial.println("State: ALERTSEND (no answer!)");
      }
      break;

    case CD_AlertSend:
      if (buttonPressed_g == 1) {
        CD_State = CD_Riding;
        okCount_g = okCount_g + 1; // tells the Network task the rider is OK
        Serial.println("State: RIDING (alarm stopped by button)");
      }
      break;

    default:
      CD_State = CD_SMStart;
      break;
  } // Transitions

  switch (CD_State) { // State actions
    case CD_Init:
    case CD_Riding:
      alarmMode_g = 0;
      break;
    case CD_Settle:
      alarmMode_g = 0;
      if (gForce_g > peakG_g) {
        peakG_g = gForce_g; // remember the biggest hit
      }
      i = i + 1;
      break;
    case CD_Still:
      alarmMode_g = 0;
      i = i + 1; // keep counting the time since the impact (for the 5 s timeout)
      j = j + 1;
      break;
    case CD_Countdown:
      alarmMode_g = 1;
      k = k + 1;
      break;
    case CD_AlertSend:
      if (notified_g == 1) {
        alarmMode_g = 3; // contact was told: slow long beep
      }
      else {
        alarmMode_g = 2; // fast beep
      }
      break;
    default:
      break;
  } // State actions
}

// Buzzer state machine (with mode 3 = contact notified)
enum BZ_States { BZ_SMStart, BZ_Off, BZ_Beep, BZ_Quiet } BZ_State;

void TickFct_Buzzer() {
  static int n = 0;

  int onTicks = 0;
  int offTicks = 0;
  if (alarmMode_g == 1) {      // COUNTDOWN: 100 ms on, 900 ms off
    onTicks = 2;
    offTicks = 18;
  }
  else if (alarmMode_g == 2) { // ALARM: 250 ms on, 250 ms off
    onTicks = 5;
    offTicks = 5;
  }
  else if (alarmMode_g == 3) { // ALARM + contact notified: 1 s on, 1 s off
    onTicks = 20;
    offTicks = 20;
  }

  switch (BZ_State) { // Transitions
    case BZ_SMStart:
      BZ_State = BZ_Off;
      break;
    case BZ_Off:
      if (alarmMode_g != 0) {
        BZ_State = BZ_Beep;
        n = 0;
      }
      break;
    case BZ_Beep:
      if (alarmMode_g == 0) {
        BZ_State = BZ_Off;
      }
      else if (n >= onTicks) {
        BZ_State = BZ_Quiet;
        n = 0;
      }
      break;
    case BZ_Quiet:
      if (alarmMode_g == 0) {
        BZ_State = BZ_Off;
      }
      else if (n >= offTicks) {
        BZ_State = BZ_Beep;
        n = 0;
      }
      break;
    default:
      BZ_State = BZ_SMStart;
      break;
  } // Transitions

  switch (BZ_State) { // State actions
    case BZ_Off:
      buzzerOff();
      break;
    case BZ_Beep:
      buzzerOn();
      n = n + 1;
      break;
    case BZ_Quiet:
      buzzerOff();
      n = n + 1;
      break;
    default:
      break;
  } // State actions
}

// Network task
// Sends one HTTP POST and returns the server's answer ("" if it failed).
// Note: a request takes a short time (usually under 0.3 s on the same Wi-Fi), so the
// other tasks wait during it. We keep it short with a 2 s timeout.
String postToServer(String path, String body) {
  String reply = "";
  HTTPClient http;
  http.begin(SERVER + path);
  http.setTimeout(2000);
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int code = http.POST(body);
  if (code == 200) {
    reply = http.getString();
  }
  else {
    Serial.print("   server error, code = ");
    Serial.println(code);
  }
  http.end();
  return reply;
}

// Single-state task
void TickFct_Network() {
  static int lastCrashSent = 0;
  static int lastOkSent = 0;
  static int statusTicks = 0;
  static unsigned char wasConnected = 0;

  if (WiFi.status() != WL_CONNECTED) {
    wasConnected = 0;
    return; // not connected yet, try again next tick
  }
  if (wasConnected == 0) {
    wasConnected = 1;
    Serial.print("WiFi connected, board IP = ");
    Serial.println(WiFi.localIP());
  }

  // 1) A new crash to send?
  if (crashCount_g != lastCrashSent) {
    lastCrashSent = crashCount_g;
    String body = "peak_g=" + String(peakG_g, 2);
    String reply = postToServer("/api/crash", body);
    Serial.print("   crash sent, server says: ");
    Serial.println(reply);
    if (reply == "notified") {
      notified_g = 1;
    }
    else {
      notified_g = 0;
    }
    return;
  }

  // 2) The rider stopped the alarm?
  if (okCount_g != lastOkSent) {
    lastOkSent = okCount_g;
    notified_g = 0;
    postToServer("/api/ok", "");
    Serial.println("   told the server the rider is OK");
    return;
  }

  // 3) Every 2 s: send the status and read back the threshold
  statusTicks = statusTicks + 1;
  if (statusTicks >= STATUS_TIME) {
    statusTicks = 0;
    String body = "state=" + stateName() + "&g=" + String(gForce_g, 2);
    String reply = postToServer("/api/status", body);
    if (reply != "") {
      float t = reply.toFloat();
      if (t >= 1.5 && t != threshold_g) {
        threshold_g = t;
        Serial.print("   new threshold from the web page: ");
        Serial.println(threshold_g);
      }
    }
  }
}

// ----- Combined project: ESP-NOW link with the BlindCycle ESP32 -----
// Both boards send a small message to everyone nearby ("broadcast"), so we
// don't need to type the other board's MAC address. The "BIKE" word lets us
// ignore messages from other ESP-NOW devices.
typedef struct {
  char magic[5];      // always "BIKE"
  char sender;        // 'B' = BlindCycle, 'R' = RideGuard
  unsigned char a;    // BlindCycle: left risk  | RideGuard: crash code
  unsigned char b;    // BlindCycle: right risk | RideGuard: 0
} BikeMessage;

// RideGuard crash codes: 0 riding (OK), 1 impact (checking), 2 countdown,
//                        3 alert sent (contact not reached yet), 4 alert sent + contact notified
uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
int linkOK = 0; // 1 if ESP-NOW started

// Runs by itself when a message arrives (the receive callback)
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onLinkReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
#else
void onLinkReceive(const uint8_t *mac, const uint8_t *data, int len) {
#endif
  if (len != sizeof(BikeMessage)) {
    return;
  }
  BikeMessage msg;
  memcpy(&msg, data, sizeof(msg));
  if (strncmp(msg.magic, "BIKE", 5) != 0 || msg.sender != 'B') {
    return; // not from BlindCycle
  }
  blindLeft_g = msg.a;
  blindRight_g = msg.b;
  blindTime_g = millis();
  blindGotOne_g = 1;
}

void setupLink() {
  // Wi-Fi must already be in station mode. ESP-NOW uses the same radio and
  // the same channel as the Wi-Fi router, so both boards must use the same Wi-Fi.
  WiFi.setSleep(false); // keep the radio awake so messages are not missed
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW: could not start");
    return;
  }
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, broadcastAddress, 6);
  peer.channel = 0;     // 0 = the channel we are on now
  peer.encrypt = false;
  esp_now_add_peer(&peer);
  esp_now_register_recv_cb(onLinkReceive);
  linkOK = 1;
  Serial.println("ESP-NOW link started");
}

int crashCode() {
  if (CD_State == CD_Settle || CD_State == CD_Still) return 1;
  if (CD_State == CD_Countdown) return 2;
  if (CD_State == CD_AlertSend) {
    if (notified_g == 1) return 4;
    return 3;
  }
  return 0;
}

// Single-state task: sends our crash code when it changes, and every 1 s anyway
void TickFct_Link() {
  static int lastCode = -1;
  static int ticks = 0;
  if (linkOK == 0) {
    return;
  }
  int code = crashCode();
  ticks = ticks + 1;
  if (code != lastCode || ticks >= 20) {
    ticks = 0;
    lastCode = code;
    BikeMessage msg;
    memset(&msg, 0, sizeof(msg));
    strcpy(msg.magic, "BIKE");
    msg.sender = 'R';
    msg.a = code;
    msg.b = 0;
    esp_now_send(broadcastAddress, (uint8_t *)&msg, sizeof(msg));
  }
}

// ----- Combined project: OLED screen task (single state) -----
// Every 5 ticks (250 ms) it builds the text, and redraws only if something changed.
// My screen is in FRONT of the rider, so it mostly shows the blind spot
// (from the BlindCycle board). A crash takes over the screen because the
// rider must press the button.
void TickFct_Screen() {
  static int count = 0;
  static String lastText = "";
  count = count + 1;
  if (count < 5) {
    return;
  }
  count = 0;

  int blinkOn = (millis() / 500) % 2; // changes every 0.5 s

  String top = "RideGuard: " + stateName(); // small line at the top
  String big1 = "";   // big text line 1
  String big2 = "";   // big text line 2
  String small = "";  // small line at the bottom
  int inverted = 0;   // 1 = white screen with black text (danger)

  if (CD_State == CD_Countdown) {
    big1 = "CRASH?";
    big2 = "Are you OK";
    small = "Press button if OK!";
    inverted = blinkOn;
  }
  else if (CD_State == CD_AlertSend) {
    big1 = "HELP";
    if (notified_g == 1) {
      big2 = "IS CALLED";
    }
    else {
      big2 = "SENDING..";
    }
    small = "Press button if OK";
  }
  else {
    // Blind spot messages from BlindCycle
    unsigned long age = millis() - blindTime_g;
    if (blindGotOne_g == 0 || age > BLIND_VALID_MS) {
      big1 = "NO LINK";
      small = "Blind spot sensor off";
    }
    else {
      int left = blindLeft_g;
      int right = blindRight_g;
      int worst = 0;
      if (left == 1 || right == 1) worst = 1;
      if (left == 2 || right == 2) worst = 2;

      // Which side? (the side with the worst risk)
      String side = "";
      if (left == worst && right == worst) side = "<< BOTH >>";
      else if (left == worst) side = "<< LEFT";
      else side = "RIGHT >>";

      if (worst == 2) {
        big1 = "DANGER!";
        big2 = side;
        small = "Car very close!";
        inverted = blinkOn;
      }
      else if (worst == 1) {
        big1 = "CAR BEHIND";
        big2 = side;
        small = "Careful";
      }
      else if (left == 3 || right == 3) {
        big1 = "CHECK";
        big2 = "SENSOR";
        small = "Sensor error";
      }
      else {
        big1 = "ALL CLEAR";
        small = "No cars behind";
      }
    }
  }

  String text = top + "|" + big1 + "|" + big2 + "|" + small + "|" + String(inverted);
  if (text == lastText) {
    return; // nothing changed, don't spend time redrawing
  }
  // Also print new messages in the Serial Monitor (useful without a screen)
  if (lastText.indexOf("|" + big1 + "|" + big2 + "|") < 0) {
    Serial.println("   SCREEN: " + big1 + " " + big2);
  }
  lastText = text;
  if (screenOK == 0) {
    return;
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println(top);
  display.setTextSize(2);
  display.setCursor(0, 14);
  display.println(big1);
  display.setCursor(0, 32);
  display.println(big2);
  display.setTextSize(1);
  display.setCursor(0, 54);
  display.println(small);
  display.invertDisplay(inverted == 1);
  display.display();
}

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(10);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  buzzerOff(); // Init outputs

  Serial.println("RideGuard device: crash state machine + Wi-Fi + server.");

  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(400000); // faster I2C so the screen redraw is quick

  // Combined project: start the OLED screen (address 0x3C)
  // (false = don't restart the I2C wires, they are already set up for 21/22)
  if (deviceThere(0x3C) == 1 && display.begin(SSD1306_SWITCHCAPVCC, 0x3C, true, false)) {
    screenOK = 1;
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.println("RideGuard");
    display.println("Calibrating...");
    display.println("Keep it flat & still");
    display.display();
  }
  else {
    Serial.println("No screen found (messages only in the Serial Monitor)");
  }

  detectChip();
  setupAccelerometer();
  calibrateAccelerometer();
  if (chipType == CHIP_NONE) {
    Serial.println("No accelerometer: type a g value (1.5 riding, 4 impact, 1.0 still).");
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_NAME, WIFI_PASSWORD); // connects in the background
  Serial.println("Connecting to WiFi...");
  setupLink(); // ESP-NOW link with the BlindCycle board

  BT_State = BT_SMStart;
  CD_State = CD_SMStart;
  BZ_State = BZ_SMStart;
  lastTime = millis();
}

void loop() {
  if (millis() - lastTime >= PERIOD) {
    lastTime = millis(); // (a network request can make us late, so restart from now)
    TickFct_Sensor();
    TickFct_Button();
    TickFct_Crash();
    TickFct_Buzzer();
    TickFct_Network();
    TickFct_Link();
    TickFct_Screen();
  }
}
