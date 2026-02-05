#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include <Preferences.h>
#include "time.h"
#include "moisture_types.h"

// Firebase credentials (from firebase_credential.txt + Web API Key.docx)
#define API_KEY "AIzaSyBIFybKR45Z8sG3qRjQozmyke6xRChCW1k"
#define DATABASE_URL "https://smart-agriculture-9827-default-rtdb.firebaseio.com/"
#define USER_EMAIL "esp32@gmail.com"
#define USER_PASSWORD "smart_esp32"

// Fallback WiFi (auto-connect to saved first)
#define WIFI_SSID "realmeC51"
#define WIFI_PASSWORD "87654321"

// NTP time
#define NTP_SERVER_1 "pool.ntp.org"
#define NTP_SERVER_2 "time.nist.gov"
#define GMT_OFFSET_SEC 0
#define DAYLIGHT_OFFSET_SEC 0

// Pin mapping (from existing sketches)
const int SENSOR_PIN = 32;  // moisture sensor AO
const int RED_PIN = 27;     // red LED + buzzer driver (shared)
const int GREEN_PIN = 26;
const int YELLOW_PIN = 33;
const int RELAY_PIN = 14;   // pump relay IN

// Moisture thresholds (raw ADC 0..4095)
const int YELLOW_THRESHOLD = 3600; // raw >= 3600 -> yellow
const int RED_THRESHOLD = 2500;    // 2500..3599 -> red
// raw < 2500 -> green

// Relay modules are often active-low
const bool RELAY_ACTIVE_LOW = true; // set false if relay is active-high
const int RELAY_ON = RELAY_ACTIVE_LOW ? LOW : HIGH;
const int RELAY_OFF = RELAY_ACTIVE_LOW ? HIGH : LOW;

// Upload interval
const unsigned long UPLOAD_INTERVAL_MS = 1000;

// ============== WiFi Configuration ==============
// Static IP (optional - set USE_STATIC_IP to true for fastest connection)
#define USE_STATIC_IP false
IPAddress staticIP(192, 168, 1, 100);   // Change to your network
IPAddress gateway(192, 168, 1, 1);      // Your router IP
IPAddress subnet(255, 255, 255, 0);
IPAddress dns1(8, 8, 8, 8);             // Google DNS
IPAddress dns2(8, 8, 4, 4);

// WiFi timing constants
const unsigned long STATUS_PRINT_INTERVAL_MS = 5000;  // Print status every 5 seconds
// WiFi is NEVER turned off once started - keeps trying until connected

// ============== Preferences for WiFi caching ==============
Preferences preferences;
String cachedSSID = "";
uint8_t cachedBSSID[6] = {0};
int32_t cachedChannel = 0;
bool hasCachedCredentials = false;

FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;

unsigned long lastUploadMs = 0;

// ============== WiFi Helper Functions ==============

void printWiFiStatus(wl_status_t status) {
  switch(status) {
    case WL_IDLE_STATUS:     Serial.print("IDLE"); break;
    case WL_NO_SSID_AVAIL:   Serial.print("NO_SSID"); break;
    case WL_SCAN_COMPLETED:  Serial.print("SCAN_DONE"); break;
    case WL_CONNECTED:       Serial.print("CONNECTED"); break;
    case WL_CONNECT_FAILED:  Serial.print("FAILED"); break;
    case WL_CONNECTION_LOST: Serial.print("LOST"); break;
    case WL_DISCONNECTED:    Serial.print("DISCONNECTED"); break;
    default:                 Serial.print(status); break;
  }
}

void printBSSID(const uint8_t* bssid) {
  for (int i = 0; i < 6; i++) {
    if (i > 0) Serial.print(":");
    if (bssid[i] < 16) Serial.print("0");
    Serial.print(bssid[i], HEX);
  }
}

void loadWiFiCredentials() {
  Serial.println("[WiFi] Loading cached credentials...");
  preferences.begin("wifi", true);  // Read-only mode
  
  cachedSSID = preferences.getString("ssid", "");
  cachedChannel = preferences.getInt("channel", 0);
  
  size_t bssidLen = preferences.getBytes("bssid", cachedBSSID, 6);
  
  preferences.end();
  
  // Validate cached data
  hasCachedCredentials = (cachedSSID.length() > 0 && cachedChannel > 0 && bssidLen == 6);
  
  if (hasCachedCredentials) {
    Serial.print("[WiFi] Found cached network: ");
    Serial.println(cachedSSID);
    Serial.print("[WiFi] Cached BSSID: ");
    printBSSID(cachedBSSID);
    Serial.print(", Channel: ");
    Serial.println(cachedChannel);
  } else {
    Serial.println("[WiFi] No cached credentials found");
  }
}

void saveWiFiCredentials() {
  Serial.println("[WiFi] Saving credentials for fast reconnect...");
  
  preferences.begin("wifi", false);  // Read-write mode
  
  preferences.putString("ssid", WiFi.SSID());
  preferences.putInt("channel", WiFi.channel());
  
  uint8_t* bssid = WiFi.BSSID();
  preferences.putBytes("bssid", bssid, 6);
  
  preferences.end();
  
  Serial.print("[WiFi] Saved SSID: ");
  Serial.println(WiFi.SSID());
  Serial.print("[WiFi] Saved BSSID: ");
  printBSSID(bssid);
  Serial.print(", Channel: ");
  Serial.println(WiFi.channel());
}

void clearWiFiCredentials() {
  Serial.println("[WiFi] Clearing cached credentials...");
  preferences.begin("wifi", false);
  preferences.clear();
  preferences.end();
  hasCachedCredentials = false;
}

void printConnectionSuccess(unsigned long startTime) {
  unsigned long elapsed = millis() - startTime;
  Serial.println();
  Serial.println("========================================");
  Serial.print("[WiFi] SUCCESS! Connected in ");
  Serial.print(elapsed);
  Serial.println("ms");
  Serial.print("[WiFi] IP: ");
  Serial.println(WiFi.localIP());
  Serial.print("[WiFi] RSSI: ");
  Serial.print(WiFi.RSSI());
  Serial.println(" dBm");
  Serial.print("[WiFi] BSSID: ");
  printBSSID(WiFi.BSSID());
  Serial.print(", Channel: ");
  Serial.println(WiFi.channel());
  Serial.println("========================================");
}

// Connection start time - used to track how long connection takes
unsigned long wifiConnectionStartTime = 0;

void printElapsedTime(unsigned long startTime) {
  unsigned long elapsed = millis() - startTime;
  unsigned long seconds = elapsed / 1000;
  unsigned long minutes = seconds / 60;
  seconds = seconds % 60;
  
  Serial.print("[WiFi] Elapsed: ");
  if (minutes > 0) {
    Serial.print(minutes);
    Serial.print("m ");
  }
  Serial.print(seconds);
  Serial.print("s | Status: ");
  printWiFiStatus(WiFi.status());
  Serial.print(" | RSSI: ");
  Serial.print(WiFi.RSSI());
  Serial.println(" dBm");
}

// ============== Main WiFi Connection Logic ==============

void startWiFiConnection() {
  Serial.println();
  Serial.println("========================================");
  Serial.println("[WiFi] STARTING WiFi Connection");
  Serial.println("[WiFi] WiFi will NEVER be turned off");
  Serial.println("[WiFi] Will keep trying until connected");
  Serial.println("========================================");
  
  // Record when we started trying to connect
  wifiConnectionStartTime = millis();
  
  // Configure WiFi mode ONCE - never disconnect after this
  WiFi.mode(WIFI_STA);
  WiFi.persistent(true);    // Save credentials to flash
  WiFi.setAutoReconnect(true);  // Auto-reconnect if connection lost
  WiFi.setSleep(false);     // Disable power saving for stable connection
  
  // Configure static IP if enabled
  if (USE_STATIC_IP) {
    Serial.println("[WiFi] Using static IP configuration");
    WiFi.config(staticIP, gateway, subnet, dns1, dns2);
  }
  
  // Decide which network to connect to
  if (hasCachedCredentials) {
    // Use cached credentials for fast connect
    Serial.println("[WiFi] Using CACHED credentials for fast connect");
    Serial.print("[WiFi] SSID: ");
    Serial.println(cachedSSID);
    Serial.print("[WiFi] BSSID: ");
    printBSSID(cachedBSSID);
    Serial.print(", Channel: ");
    Serial.println(cachedChannel);
    
    // Connect using cached BSSID and channel (fastest method)
    WiFi.begin(cachedSSID.c_str(), WIFI_PASSWORD, cachedChannel, cachedBSSID, true);
  } else {
    // Normal connection with hardcoded credentials
    Serial.println("[WiFi] Using FALLBACK credentials");
    Serial.print("[WiFi] SSID: ");
    Serial.println(WIFI_SSID);
    
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
  
  Serial.println();
  Serial.println("[WiFi] Connection initiated - now waiting forever until connected...");
  Serial.println("[WiFi] Recording elapsed time below:");
  Serial.println();
}



void waitForWiFi() {
  // Start WiFi connection (WiFi will NEVER be turned off after this)
  startWiFiConnection();
  
  unsigned long lastStatusPrint = 0;
  unsigned long lastBeginCall = millis();
  const unsigned long RETRY_BEGIN_INTERVAL_MS = 30000;  // Re-issue begin() every 30 seconds if stuck
  
  // Keep waiting forever until connected - NEVER disconnect, but re-issue begin() if stuck
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);  // Small delay to prevent busy-waiting
    
    wl_status_t status = WiFi.status();
    
    // If WiFi status is FAILED or IDLE, the WiFi stack has given up
    // We need to re-issue WiFi.begin() to keep it actively trying
    // This does NOT disconnect - it just re-initiates the connection attempt
    if (status == WL_CONNECT_FAILED || status == WL_IDLE_STATUS || status == WL_NO_SSID_AVAIL) {
      // Check if enough time has passed since last begin() call
      if (millis() - lastBeginCall >= RETRY_BEGIN_INTERVAL_MS) {
        Serial.println();
        Serial.println("[WiFi] Status stuck at FAILED/IDLE - re-issuing WiFi.begin() to keep trying...");
        Serial.println("[WiFi] (WiFi is NOT being turned off, just re-initiating connection)");
        
        // Re-issue WiFi.begin() with same credentials to restart connection attempt
        if (hasCachedCredentials) {
          WiFi.begin(cachedSSID.c_str(), WIFI_PASSWORD, cachedChannel, cachedBSSID, true);
        } else {
          WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        }
        
        lastBeginCall = millis();
        Serial.println("[WiFi] WiFi.begin() re-issued - continuing to wait...");
        Serial.println();
      }
    }
    
    // Print status every STATUS_PRINT_INTERVAL_MS
    if (millis() - lastStatusPrint >= STATUS_PRINT_INTERVAL_MS) {
      lastStatusPrint = millis();
      printElapsedTime(wifiConnectionStartTime);
    }
  }
  
  // CONNECTION SUCCESSFUL!
  printConnectionSuccess(wifiConnectionStartTime);
  
  // Save credentials for next fast connect (auto-connect feature)
  saveWiFiCredentials();
}

void initTime() {
  configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);
}

void allLedsOff() {
  digitalWrite(RED_PIN, LOW);
  digitalWrite(GREEN_PIN, LOW);
  digitalWrite(YELLOW_PIN, LOW);
}

void initHardware() {
  analogReadResolution(12);

  pinMode(RED_PIN, OUTPUT);
  pinMode(GREEN_PIN, OUTPUT);
  pinMode(YELLOW_PIN, OUTPUT);
  pinMode(RELAY_PIN, OUTPUT);

  allLedsOff();
  digitalWrite(RELAY_PIN, RELAY_OFF);
}

void initFirebase() {
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;

  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true);
}

bool getIsoTime(String &outIso, unsigned long &outEpoch) {
  time_t now = time(nullptr);
  outEpoch = (unsigned long)now;
  if (now < 1609459200) { // before 2021-01-01 -> not synced
    outIso = "";
    return false;
  }
  struct tm timeinfo;
  if (!localtime_r(&now, &timeinfo)) {
    outIso = "";
    return false;
  }
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &timeinfo);
  outIso = String(buf);
  return true;
}

const char* stateToString(MoistureState s) {
  switch (s) {
    case STATE_GREEN: return "GREEN";
    case STATE_RED: return "RED";
    case STATE_YELLOW: return "YELLOW";
    default: return "UNKNOWN";
  }
}

void setup() {
  Serial.begin(115200);
  delay(1500);

  // Startup banner
  Serial.println();
  Serial.println("========================================");
  Serial.println("   Moisture Monitor - ESP32");
  Serial.println("   Firebase Realtime Edition");
  Serial.println("========================================");
  Serial.print("[Boot] Starting at millis: ");
  Serial.println(millis());

  // Load cached WiFi credentials from NVS (for fast reconnect)
  loadWiFiCredentials();

  // Block until WiFi is connected; do not run other logic before this.
  waitForWiFi();

  initHardware();
  initTime();
  initFirebase();
  
  Serial.println();
  Serial.println("[Setup] Initialization complete!");
  Serial.println("========================================");
}

void loop() {
  // WiFi has auto-reconnect enabled, just wait if disconnected
  // Never restart or disconnect WiFi - it handles reconnection automatically
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WiFi] Connection lost - waiting for auto-reconnect...");
    while (WiFi.status() != WL_CONNECTED) {
      delay(1000);
      Serial.print("[WiFi] Waiting for reconnect... Status: ");
      printWiFiStatus(WiFi.status());
      Serial.println();
    }
    Serial.println("[WiFi] Reconnected!");
    return;
  }

  int raw = analogRead(SENSOR_PIN);
  MoistureState state;

  if (raw >= YELLOW_THRESHOLD) {
    state = STATE_YELLOW;
  } else if (raw >= RED_THRESHOLD) {
    state = STATE_RED;
  } else {
    state = STATE_GREEN;
  }

  allLedsOff();
  bool pumpOn = false;

  if (state == STATE_RED) {
    digitalWrite(RED_PIN, HIGH); // red LED + buzzer
    digitalWrite(RELAY_PIN, RELAY_ON);
    pumpOn = true;
  } else if (state == STATE_GREEN) {
    digitalWrite(GREEN_PIN, HIGH);
    digitalWrite(RELAY_PIN, RELAY_OFF);
  } else {
    digitalWrite(YELLOW_PIN, HIGH);
    digitalWrite(RELAY_PIN, RELAY_OFF);
  }

  Serial.print("Raw=");
  Serial.print(raw);
  Serial.print(" State=");
  Serial.print(stateToString(state));
  Serial.print(" Pump=");
  Serial.println(pumpOn ? "ON" : "OFF");

  unsigned long nowMs = millis();
  if (Firebase.ready() && nowMs - lastUploadMs >= UPLOAD_INTERVAL_MS) {
    lastUploadMs = nowMs;

    String iso;
    unsigned long epoch = 0;
    bool timeValid = getIsoTime(iso, epoch);

    if (!timeValid) {
      Serial.println("Time not synced yet; skipping Firebase upload.");
    } else {
      String path = String("/moisture_readings/") + String(epoch);

      FirebaseJson json;
      json.set("raw", raw);
      json.set("status", stateToString(state));
      json.set("pump_on", pumpOn);
      json.set("ts_epoch", (long)epoch);
      json.set("ts_iso", iso);
      json.set("ts_ms", (long)nowMs);
      json.set("time_valid", true);

      if (Firebase.RTDB.setJSON(&fbdo, path.c_str(), &json)) {
        Serial.println("Firebase OK");
      } else {
        Serial.print("Firebase FAILED: ");
        Serial.println(fbdo.errorReason());
      }
    }
  }

  delay(500);
}
