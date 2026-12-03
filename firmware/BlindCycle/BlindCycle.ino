/*
I started with defining my pins on my sensors.
TRIG pin tells the sensor to send out an ultranic pulse.
ECHO pin tells the ESP32 how long it took for the sound to travel to an object and return.
readDistance() will perform 4 operations:
1. Set TRIG to LOW to prepare the sensor.
2. Set TRIG to HIGH for 10 microseconds to trigger a measurement.
3. Call pulseIn() to measure how long ECHO stays on HIGH
4. Calculate the distance using the formula Distance(cm) = (Duration(us) x 0.0343)/2 where 0.0343 is the speed of sound

*/

/*
COMBINED PROJECT (BlindCycle + RideGuard):
- ESP-NOW link: after each server decision, I send the left and right risk directly to the
- OLED screen: shows my risk, the distances and the RideGuard message.
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <esp_now.h>
#include <esp_arduino_version.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// Wi-Fi credentials and server URLs are in secrets.h (not on GitHub).
// First time: copy secrets.example.h to secrets.h and fill it in.
#include "secrets.h"

// Device identifier
const char *DEVICE_ID = "blindcycle-01";

// Left ultrasonic sensor pins
#define LEFT_TRIG 25
#define LEFT_ECHO 34

#define RIGHT_TRIG 32
#define RIGHT_ECHO 35

// Buzzer pin connected through the transistor
#define BUZZER_PIN 13

// Thresholds received from Flask for Serial Monitor or for when offline
float WARNING_CM = 100.0;
float CRITICAL_CM = 40.0;

// Intervals in milliseconds
// Read sensors every 1 seconds
const unsigned long SENSOR_INTERVAL = 1000;
// Upload distances every 1 seconds
const unsigned long SEND_INTERVAL = 1000;
// Get thresholds every 30 seconds
const unsigned long THRESHOLD_INTERVAL = 30000;
// Retry wifi every 5 seconds if failing
const unsigned long WIFI_RETRY_INTERVAL = 5000;

// Track when each operation was last performed
unsigned long lastSensorRead = 0;
unsigned long lastSend = 0;
unsigned long lastThresholdFetch = 0;
unsigned long lastWiFiRetry = 0;

// Store the latest distances
float leftDistance = -1;
float rightDistance = -1;

// Track the Wi-Fi and threshold states
bool wasConnected = false;
bool thresholdsFetched = false;

// Different risk levels that will be decided by Flask
enum Risk
{
  SAFE,
  WARNING,
  CRITICAL,
  SENSOR_ERROR,
  COMM_ERROR
};

Risk currentRisk = COMM_ERROR;
Risk previousBuzzerRisk = SAFE;
unsigned long buzzerPatternStart = 0;

// Combined project: left and right risk sent to RideGuard with ESP-NOW
// 0 = SAFE, 1 = WARNING, 2 = CRITICAL, 3 = unknown / error
int leftRiskCode = 3;
int rightRiskCode = 3;

// Combined project: crash state received from RideGuard (written in onLinkReceive)
// 0 riding (OK), 1 impact (checking), 2 countdown, 3 alert sent, 4 alert sent + contact notified
volatile int rideGuardCode = 0;
volatile unsigned long rideGuardTime = 0;  // millis() of the last message
volatile bool rideGuardSeen = false;
unsigned long riderOkUntil = 0;            // show "Rider is OK" until this time

// Track how old the measurement behind the server decision is.
unsigned long measuredAt = 0;
unsigned long decisionMeasuredAt = 0;
unsigned long decisionValidFor = 0;

// Read the distance from an ultrasonic sensor
float readDistance(int trigPin, int echoPin)
{

  // Make sure trigger is LOW to start
  digitalWrite(trigPin, LOW);
  delayMicroseconds(2);
  // Send a 10 microsencond pulse
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);

  // Wait up to 30ms for the echo
  unsigned long duration = pulseIn(echoPin, HIGH, 30000UL);

  // Return -1 if no echo is detected
  if (duration == 0)
  {
    return -1.0;
  }

  // Convert pulse duration into centimeters
  return duration * 0.0343 / 2.0;
}

// Convert the risk into text for Serial Monitor
const char *riskToString(Risk risk)
{

  switch (risk)
  {
  case SAFE:
    return "SAFE";
  case WARNING:
    return "WARNING";
  case CRITICAL:
    return "CRITICAL";
  case COMM_ERROR:
    return "COMM_ERROR";
  default:
    return "SENSOR_ERROR";
  }
}

// Control when the buzzer turns on when it turns off
// 1. Check if the server decision has expired
// 2. Check for if the warning level changed
// 3. Choose the pattern based on warning level
// SAFE is silent
// WARNING slow beeps
// CRITICAL fast beeps
// SENSOR_ERROR one short beep every 2 seconds
// COMM_ERROR two short beeps every two seconds
// Flask decides the obstacle risk and updateBuzzer() turns that decision into sound.
// Control the buzzer using a simple on/off timer.
void updateBuzzer()
{

  static bool buzzerOn = false;
  static unsigned long lastBuzzerChange = 0;
  // To check elapsed time, get the current time
  unsigned long now = millis();

  // Do not keep using an expired server decision.
  if (currentRisk != COMM_ERROR &&
      now - decisionMeasuredAt >= decisionValidFor)
  {
    currentRisk = COMM_ERROR;
    Serial.println("Server decision expired");
  }

  if (currentRisk == SAFE)
  {
    buzzerOn = false;
    previousBuzzerRisk = SAFE;
    digitalWrite(BUZZER_PIN, LOW);
    return;
  }

  // Store how long buzzer should beep or stay silent
  unsigned long onTime;
  unsigned long offTime;

  if (currentRisk == WARNING)
  {
    onTime = 200;
    offTime = 800;
  }
  else if (currentRisk == CRITICAL)
  {
    onTime = 150;
    offTime = 150;
  }
  else if (currentRisk == COMM_ERROR)
  {
    // One longer beep every two seconds.
    onTime = 500;
    offTime = 1500;
  }
  else
  {
    // SENSOR_ERROR: one short beep every two seconds.
    onTime = 100;
    offTime = 1900;
  }

  // Start a beep immediately when the warning level changes.
  if (currentRisk != previousBuzzerRisk)
  {
    buzzerOn = true;
    lastBuzzerChange = now;
    previousBuzzerRisk = currentRisk;
  }

  if (buzzerOn)
  {
    // Has the beep lasted long enough? Turn it off.
    if (now - lastBuzzerChange >= onTime)
    {
      buzzerOn = false;
      lastBuzzerChange = now;
    }
  }
  else
  {
    // Has the silence lasted long enough? Start the next beep.
    if (now - lastBuzzerChange >= offTime)
    {
      buzzerOn = true;
      lastBuzzerChange = now;
    }
  }

  if (buzzerOn)
  {
    digitalWrite(BUZZER_PIN, HIGH);
  }
  else
  {
    digitalWrite(BUZZER_PIN, LOW);
  }
}

// Read both sensors. Flask decides the risk after the next upload.
// I calculated the distances here to later send them to Flask
void updateSensors()
{

  // Sensor reads block briefly
  digitalWrite(BUZZER_PIN, LOW);
  measuredAt = millis();
  leftDistance = readDistance(LEFT_TRIG, LEFT_ECHO);

  // Wait to avoid ultrasonic interference
  delay(60);

  rightDistance = readDistance(RIGHT_TRIG, RIGHT_ECHO);

  Serial.print("LEFT: ");
  Serial.print(leftDistance);
  Serial.print(" cm | RIGHT: ");
  Serial.print(rightDistance);
  Serial.print(" cm | RISK: ");
  Serial.println(riskToString(currentRisk));

  // Tell the buzzer to turn back on
  updateBuzzer();
}

// ---------------- Combined project: ESP-NOW link with RideGuard ----------------
// Both boards broadcast a small message. "BIKE" lets us ignore other ESP-NOW devices.
typedef struct
{
  char magic[5];   // always "BIKE"
  char sender;     // 'B' = BlindCycle (me), 'R' = RideGuard
  unsigned char a; // me: left risk | RideGuard: crash code
  unsigned char b; // me: right risk | RideGuard: 0
} BikeMessage;

uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
bool linkOK = false;

int riskCode(String risk)
{
  if (risk == "SAFE")
    return 0;
  if (risk == "WARNING")
    return 1;
  if (risk == "CRITICAL")
    return 2;
  return 3;
}

// Called by itself when a message arrives
#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onLinkReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len)
#else
void onLinkReceive(const uint8_t *mac, const uint8_t *data, int len)
#endif
{
  if (len != sizeof(BikeMessage))
  {
    return;
  }
  BikeMessage msg;
  memcpy(&msg, data, sizeof(msg));
  if (strncmp(msg.magic, "BIKE", 5) != 0 || msg.sender != 'R')
  {
    return;
  }
  // The rider pressed the button after an alert: show "Rider is OK" for 10 s
  if ((rideGuardCode == 3 || rideGuardCode == 4) && msg.a == 0)
  {
    riderOkUntil = millis() + 10000;
  }
  rideGuardCode = msg.a;
  rideGuardTime = millis();
  rideGuardSeen = true;
}

void setupLink()
{
  // ESP-NOW uses the same radio and channel as the Wi-Fi, so both boards
  // must be connected to the same Wi-Fi network.
  WiFi.setSleep(false);
  if (esp_now_init() != ESP_OK)
  {
    Serial.println("ESP-NOW: could not start");
    return;
  }
  esp_now_peer_info_t peer;
  memset(&peer, 0, sizeof(peer));
  memcpy(peer.peer_addr, broadcastAddress, 6);
  peer.channel = 0; // the channel we are on now
  peer.encrypt = false;
  esp_now_add_peer(&peer);
  esp_now_register_recv_cb(onLinkReceive);
  linkOK = true;
  Serial.println("ESP-NOW link started");
}

// Send my left and right risk to RideGuard
void sendLinkMessage()
{
  if (!linkOK)
  {
    return;
  }
  BikeMessage msg;
  memset(&msg, 0, sizeof(msg));
  strcpy(msg.magic, "BIKE");
  msg.sender = 'B';
  msg.a = leftRiskCode;
  msg.b = rightRiskCode;
  esp_now_send(broadcastAddress, (uint8_t *)&msg, sizeof(msg));
}

// ---------------- Combined project: OLED screen ----------------
Adafruit_SSD1306 display(128, 64, &Wire, -1);
bool screenOK = false;

// His board (TTGO LoRa32 V1.3) has the screen on SDA 21 / SCL 22 with its
// reset on pin 16. The screen must be reset before it answers, so I reset it
// and try up to 3 times (found with test_screen_finder).
void setupScreen()
{
  bool answered = false;
  for (int tries = 0; tries < 3 && answered == false; tries = tries + 1)
  {
    pinMode(16, OUTPUT);
    digitalWrite(16, LOW);  // reset the screen
    delay(20);
    digitalWrite(16, HIGH);
    delay(50);              // give the screen time to wake up
    Wire.begin(21, 22);
    Wire.setClock(100000);
    Wire.beginTransmission(0x3C);
    if (Wire.endTransmission() == 0)
    {
      answered = true;
      Serial.println("Screen found on SDA 21 / SCL 22");
    }
    else
    {
      Wire.end();
      delay(100);
    }
  }
  if (answered && display.begin(SSD1306_SWITCHCAPVCC, 0x3C, false, false))
  {
    screenOK = true;
    Serial.println("Screen OK");
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.println("BlindCycle");
    display.println("Starting...");
    display.display();
  }
  else
  {
    Serial.println("No screen found (messages only in the Serial Monitor)");
  }
}

// Redraw the screen only when the text changes.
// This board is at the BACK of the bike, so people behind the rider see it.
// It shows the RideGuard state, and a big blinking HELP after a crash.
void updateScreen()
{
  static String lastText = "";
  bool blinkOn = ((millis() / 500) % 2) == 1; // changes every 0.5 s

  // Small line at the bottom: my own sensors (for testing)
  String bottom = "L ";
  bottom += (leftDistance < 0) ? String("--") : String((int)leftDistance);
  bottom += " R ";
  bottom += (rightDistance < 0) ? String("--") : String((int)rightDistance);
  bottom += " ";
  bottom += riskToString(currentRisk);
  if (bottom.length() > 21)
  {
    bottom = bottom.substring(0, 21); // keep it on one line
  }

  // Message from RideGuard (crash detector)
  String top = "RideGuard";
  String big1 = "";
  String big2 = "";
  int bigSize = 2;
  bool inverted = false;
  if (!rideGuardSeen || millis() - rideGuardTime > 5000)
  {
    top = "RideGuard: no link";
    big1 = "NO LINK";
  }
  else if (rideGuardCode == 4)
  {
    top = "CRASH! Emergency sent";
    big1 = "HELP!";
    big2 = "CALL 911";
    bigSize = 3;
    inverted = blinkOn;
  }
  else if (rideGuardCode == 3)
  {
    top = "CRASH! Sending alert";
    big1 = "HELP!";
    big2 = "CALL 911";
    bigSize = 3;
    inverted = blinkOn;
  }
  else if (rideGuardCode == 2)
  {
    top = "Waiting for rider...";
    big1 = "CRASH?";
    big2 = "Checking";
  }
  else if (rideGuardCode == 1)
  {
    top = "Big impact detected";
    big1 = "IMPACT";
    big2 = "Checking";
  }
  else if (millis() < riderOkUntil)
  {
    top = "Rider pressed button";
    big1 = "RIDER";
    big2 = "IS OK";
  }
  else
  {
    top = "RideGuard: riding";
    big1 = "RIDING";
    big2 = "Rider OK";
  }

  String text = top + "|" + big1 + "|" + big2 + "|" + bottom + "|" + String(inverted);
  if (text == lastText)
  {
    return;
  }
  if (lastText.indexOf("|" + big1 + "|" + big2 + "|") < 0)
  {
    Serial.println("SCREEN: " + big1 + " " + big2);
  }
  lastText = text;
  if (!screenOK)
  {
    return;
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.println(top);
  display.setTextSize(bigSize);
  if (bigSize == 3)
  {
    display.setCursor(0, 10);  // size 3 is 24 pixels tall
    display.println(big1);
    display.setTextSize(2);
    display.setCursor(0, 36);
    display.println(big2);
  }
  else
  {
    display.setCursor(0, 14);
    display.println(big1);
    display.setCursor(0, 32);
    display.println(big2);
  }
  display.setTextSize(1);
  display.setCursor(0, 54);
  display.println(bottom);
  display.invertDisplay(inverted);
  display.display();
}

// Connect the ESP32 to the WIFI
void connectWiFi()
{

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  // Wi-Fi connects in the background
  Serial.println("Connecting to WiFi...");
}

// Retrieve the latest thresholds from Flask
void fetchThresholds()
{

  if (WiFi.status() != WL_CONNECTED)
  {
    return;
  }

  // Object to communicate with Flask
  HTTPClient http;

  // Slience the buzzer because network request can block program
  digitalWrite(BUZZER_PIN, LOW);
  http.begin(THRESHOLD_URL);
  http.setConnectTimeout(1000);
  http.setTimeout(1000);

  int responseCode = http.GET();

  if (responseCode == 200)
  {

    // Read the JSON response from Flask
    JsonDocument doc;
    DeserializationError error =
        deserializeJson(doc, http.getString());

    if (!error)
    {

      float warning =
          doc["warning_threshold_cm"] | -1.0f;

      float critical =
          doc["critical_threshold_cm"] | -1.0f;

      // Only use valid threshold values
      if (critical > 0 &&
          warning > critical &&
          warning <= 400)
      {

        WARNING_CM = warning;
        CRITICAL_CM = critical;

        Serial.println("Thresholds updated!");
        Serial.print("Warning: ");
        Serial.println(WARNING_CM);
        Serial.print("Critical: ");
        Serial.println(CRITICAL_CM);

        // Flask applies these thresholds when it receives a reading.
        updateBuzzer();

        thresholdsFetched = true;
      }
      else
      {
        Serial.println("Invalid thresholds received");
      }
    }
    else
    {
      Serial.println("Could not read threshold JSON");
    }
  }
  else
  {
    Serial.print("Threshold request failed: ");
    Serial.println(responseCode);
  }

  http.end();
}

// Send sensor readings to the Flask backend
void sendDistance(float left, float right)
{

  if (WiFi.status() != WL_CONNECTED)
  {
    return;
  }

  HTTPClient http;

  // HTTP requests block, so silence the buzzer until the request finishes.
  digitalWrite(BUZZER_PIN, LOW);
  if (!http.begin(SERVER_URL))
  {
    currentRisk = COMM_ERROR;
    Serial.println("Could not start distance request");
    return;
  }
  http.setConnectTimeout(1000);
  http.setTimeout(1000);
  http.addHeader("Content-Type", "application/json");

  // Uplink: Create the JSON payload
  String payload = "{";
  payload += "\"device_id\":\"" + String(DEVICE_ID) + "\",";
  payload += "\"left_cm\":" + String(left, 2) + ",";
  payload += "\"right_cm\":" + String(right, 2);
  payload += "}";

  Serial.print("Sending: ");
  Serial.println(payload);

  int responseCode = http.POST(payload);

  if (responseCode == 200)
  {

    // Downlink: use Flask's decision instead of calculating it here.
    String response = http.getString();
    Serial.print("Server Response: ");
    Serial.println(response);

    JsonDocument doc;
    DeserializationError error = deserializeJson(doc, response);
    String risk = doc["overall_risk"] | "";
    unsigned long validFor = doc["decision_valid_for_ms"] | 0UL;

    if (error || !doc["success"].as<bool>() ||
        String(doc["device_id"] | "") != DEVICE_ID ||
        validFor == 0 || validFor > 15000 ||
        millis() - measuredAt >= validFor ||
        WiFi.status() != WL_CONNECTED)
    {
      currentRisk = COMM_ERROR;
      Serial.println("Invalid or expired server decision");
    }
    else
    {
      if (risk == "SAFE")
        currentRisk = SAFE;
      else if (risk == "WARNING")
        currentRisk = WARNING;
      else if (risk == "CRITICAL")
        currentRisk = CRITICAL;
      else if (risk == "SENSOR_ERROR")
        currentRisk = SENSOR_ERROR;
      else
        currentRisk = COMM_ERROR;

      // Combined project: tell RideGuard which side is dangerous
      leftRiskCode = riskCode(doc["left_risk"] | "");
      rightRiskCode = riskCode(doc["right_risk"] | "");
      sendLinkMessage();

      // Update when the last decision was measured
      decisionMeasuredAt = measuredAt;
      // Update how long the last decision will be valid for
      decisionValidFor = validFor;

      Serial.print("Flask decision: ");
      Serial.println(riskToString(currentRisk));
    }
  }
  else
  {

    // This also handles HTTP errors such as 404, 422, and 500.
    currentRisk = COMM_ERROR;
    Serial.print("Distance request failed: ");
    Serial.println(responseCode);
  }

  http.end();
  updateBuzzer();
}

void setup()
{

  Serial.begin(115200);

  // Configure ultrasonic sensor pins
  pinMode(LEFT_TRIG, OUTPUT);
  pinMode(LEFT_ECHO, INPUT);

  pinMode(RIGHT_TRIG, OUTPUT);
  pinMode(RIGHT_ECHO, INPUT);

  // Configure the buzzer
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  digitalWrite(LEFT_TRIG, LOW);
  digitalWrite(RIGHT_TRIG, LOW);

  // Confirms the buzzer output
  Serial.println("Buzzer startup test");
  digitalWrite(BUZZER_PIN, HIGH);
  delay(500);
  digitalWrite(BUZZER_PIN, LOW);
  delay(500);

  Serial.println("BlindCycle");

  // Start reading sensors before connecting to Wi-Fi
  updateSensors();

  // Combined project: screen first so it can show "Starting..."
  setupScreen();

  // Start the Wi-Fi connection
  connectWiFi();

  // Combined project: ESP-NOW link with RideGuard (after Wi-Fi is in station mode)
  setupLink();
}

void loop()
{

  unsigned long now = millis();

  // Read sensors even if Wi-Fi is disconnected
  if (now - lastSensorRead >= SENSOR_INTERVAL)
  {
    lastSensorRead = now;
    updateSensors();
  }

  // Keep the buzzer running based on the risk
  updateBuzzer();

  // Combined project: every second, send my risk to RideGuard again (so it knows
  // the link is alive) and refresh the screen
  static unsigned long lastLinkSend = 0;
  if (now - lastLinkSend >= 1000)
  {
    lastLinkSend = now;
    if (currentRisk == COMM_ERROR)
    {
      // No valid server decision: RideGuard should not show an old warning
      leftRiskCode = 3;
      rightRiskCode = 3;
    }
    sendLinkMessage();
  }
  static unsigned long lastScreen = 0;
  if (now - lastScreen >= 250)
  {
    lastScreen = now;
    updateScreen();
  }

  if (WiFi.status() != WL_CONNECTED)
  {
    currentRisk = COMM_ERROR;
    updateBuzzer();

    // Retry Wi-Fi every 5 seconds
    if (now - lastWiFiRetry >= WIFI_RETRY_INTERVAL)
    {
      lastWiFiRetry = now;
      WiFi.reconnect();
      Serial.println("Reconnecting WiFi...");
    }

    wasConnected = false;
  }
  else
  {

    // Detect when the Wi-Fi connection becomes available
    if (!wasConnected)
    {
      wasConnected = true;
      thresholdsFetched = false;

      Serial.println("WiFi Connected!");
      Serial.print("ESP32 IP: ");
      Serial.println(WiFi.localIP());

      // Get thresholds as soon as Wi-Fi connects
      lastThresholdFetch = now;
      fetchThresholds();
    }

    // Check for updated thresholds every 30 seconds
    if (now - lastThresholdFetch >= THRESHOLD_INTERVAL)
    {
      lastThresholdFetch = now;
      fetchThresholds();
    }

    // Send distance readings to the server every 1 second
    if (now - lastSend >= SEND_INTERVAL)
    {
      lastSend = now;
      sendDistance(leftDistance, rightDistance);
    }
  }
}