#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// --- Wi-Fi Credentials ---
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";

// --- Pin Definitions ---
#define ONE_WIRE_BUS 4    // DS18B20 Data Pin (requires 4.7k pull-up to 3.3V)
#define RELAY_1_PIN 5     // Cooling Relay 1
#define RELAY_2_PIN 6     // Cooling Relay 2

// --- Relay Logic (Active LOW for standard optocoupler relay boards) ---
#define RELAY_ON LOW
#define RELAY_OFF HIGH

// --- Shared Climate State (Protected by Mutex) ---
float currentTemp = 0.0;
float highTargetTemp = 25.0;   // Cooling turns ON at or above this temp (°C)
float lowTargetTemp = 23.0;    // Cooling turns OFF at or below this temp (°C)
bool coolingActive = false;
bool sensorError = false;

// --- Objects & RTOS Handles ---
OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);
WebServer server(80);
Preferences preferences;
SemaphoreHandle_t dataMutex;

// =========================================================================
// TASK 1: Real-Time Cooling Control (Pinned to Core 1)
// =========================================================================
void climateControlTask(void *pvParameters) {
  sensors.begin();
  sensors.setResolution(12);
  sensors.setWaitForConversion(false);

  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(2000);

  for (;;) {
    sensors.requestTemperatures();
    vTaskDelay(pdMS_TO_TICKS(800));

    float tempC = sensors.getTempCByIndex(0);

    if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
      if (tempC == DEVICE_DISCONNECTED_C || tempC < -50.0 || tempC > 100.0) {
        sensorError = true;
        coolingActive = false;
        digitalWrite(RELAY_1_PIN, RELAY_OFF);
        digitalWrite(RELAY_2_PIN, RELAY_OFF);
      } else {
        sensorError = false;
        currentTemp = tempC;

        // Cooling Deadband Logic:
        // Turn ON when temp rises to or above High Target
        if (currentTemp >= highTargetTemp && !coolingActive) {
          coolingActive = true;
          digitalWrite(RELAY_1_PIN, RELAY_ON);
          digitalWrite(RELAY_2_PIN, RELAY_ON);
        } 
        // Turn OFF when temp drops to or below Low Target
        else if (currentTemp <= lowTargetTemp && coolingActive) {
          coolingActive = false;
          digitalWrite(RELAY_1_PIN, RELAY_OFF);
          digitalWrite(RELAY_2_PIN, RELAY_OFF);
        }
      }
      xSemaphoreGive(dataMutex);
    }

    vTaskDelayUntil(&xLastWakeTime, xFrequency);
  }
}

// =========================================================================
// Web Server Handlers
// =========================================================================
String getHTML() {
  float localTemp, localHigh, localLow;
  bool localCooling, localError;

  if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
    localTemp = currentTemp;
    localHigh = highTargetTemp;
    localLow = lowTargetTemp;
    localCooling = coolingActive;
    localError = sensorError;
    xSemaphoreGive(dataMutex);
  }

  String tempDisplay = localError ? "<span style='color:#ff5252;'>SENSOR ERROR</span>" 
                                  : "<b>" + String(localTemp, 2) + " &deg;C</b>";

  String html = "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'>";
  html += "<meta http-equiv='refresh' content='5'>";
  html += "<style>body{font-family:sans-serif;text-align:center;background:#121212;color:#eee;padding:20px;}";
  html += ".card{background:#1e1e1e;padding:20px;border-radius:10px;max-width:380px;margin:auto;box-shadow:0 4px 10px rgba(0,0,0,0.5);}";
  html += ".row{display:flex;justify-content:space-between;align-items:center;margin:12px 0;}";
  html += "input{padding:8px;font-size:16px;width:90px;text-align:center;border-radius:5px;border:1px solid #444;background:#2c2c2c;color:#fff;}";
  html += "button{padding:10px 20px;font-size:16px;background:#0288d1;color:white;border:none;border-radius:5px;cursor:pointer;width:100%;margin-top:10px;}";
  html += ".status{font-weight:bold;color:" + String(localCooling ? "#4fc3f7" : "#81c784") + ";}</style></head><body>";
  html += "<div class='card'><h2>Mushroom Farm Cooling</h2>";
  html += "<p>Current Temp: " + tempDisplay + "</p>";
  html += "<p>Cooling Relays: <span class='status'>" + String(localCooling ? "ON (COOLING)" : "OFF (IDLE)") + "</span></p>";
  html += "<hr style='border-color:#333;'><form action='/set' method='POST'>";
  html += "<div class='row'><label>High Target (Turn ON &deg;C):</label>";
  html += "<input type='number' step='0.1' name='highTemp' value='" + String(localHigh, 1) + "' required></div>";
  html += "<div class='row'><label>Low Target (Turn OFF &deg;C):</label>";
  html += "<input type='number' step='0.1' name='lowTemp' value='" + String(localLow, 1) + "' required></div>";
  html += "<button type='submit'>Save Cooling Limits</button></form></div></body></html>";
  return html;
}

void handleRoot() {
  server.send(200, "text/html", getHTML());
}

void handleSetTemp() {
  if (server.hasArg("highTemp") && server.hasArg("lowTemp")) {
    float newHigh = server.arg("highTemp").toFloat();
    float newLow = server.arg("lowTemp").toFloat();

    // Enforce rule: Low Target must strictly be less than High Target
    if (newLow >= newHigh) {
      newLow = newHigh - 0.5;
    }

    if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
      highTargetTemp = newHigh;
      lowTargetTemp = newLow;
      xSemaphoreGive(dataMutex);
    }

    preferences.begin("farm", false);
    preferences.putFloat("highTemp", newHigh);
    preferences.putFloat("lowTemp", newLow);
    preferences.end();
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

// =========================================================================
// TASK 2: Wi-Fi & Web Server (Pinned to Core 0)
// =========================================================================
void webServerTask(void *pvParameters) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);
  
  while (WiFi.status() != WL_CONNECTED) {
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  Serial.println("WiFi Connected! IP: " + WiFi.localIP().toString());

  server.on("/", handleRoot);
  server.on("/set", HTTP_POST, handleSetTemp);
  server.begin();

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.reconnect();
      vTaskDelay(pdMS_TO_TICKS(5000));
    }
    server.handleClient();
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// =========================================================================
// Setup
// =========================================================================
void setup() {
  Serial.begin(115200);

  pinMode(RELAY_1_PIN, OUTPUT);
  pinMode(RELAY_2_PIN, OUTPUT);
  digitalWrite(RELAY_1_PIN, RELAY_OFF);
  digitalWrite(RELAY_2_PIN, RELAY_OFF);

  // Load saved High and Low target temperatures
  preferences.begin("farm", true);
  highTargetTemp = preferences.getFloat("highTemp", 25.0);
  lowTargetTemp = preferences.getFloat("lowTemp", 23.0);
  preferences.end();

  // Safety check on boot
  if (lowTargetTemp >= highTargetTemp) {
    lowTargetTemp = highTargetTemp - 0.5;
  }

  dataMutex = xSemaphoreCreateMutex();

  xTaskCreatePinnedToCore(climateControlTask, "ClimateTask", 4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(webServerTask, "WebServerTask", 8192, NULL, 1, NULL, 0);
}

void loop() {
  vTaskDelete(NULL);
}