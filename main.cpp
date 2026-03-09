#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <WiFiClientSecure.h>
#include <HTTPUpdate.h>
#include <PubSubClient.h>
#include <Preferences.h>

#define VEXT_PIN 36
#define BUTTON_PIN 0
#define LED_PIN 35

U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, /* reset=*/ 21, /* clock=*/ 18, /* data=*/ 17);

enum AppState {
  STATE_WEATHER,
  STATE_OTA_UPDATING
};

SemaphoreHandle_t dataMutex;
SemaphoreHandle_t buttonSemaphore; 

AppState currentState = STATE_WEATHER;
Preferences preferences;

float currentTemp = 0.0;
String weatherDesc = "--";
String locationName = "Taipei";

int otaProgress = 0;
String otaStatusMsg = "Waiting...";
String pendingOtaUrl = "";
bool startOtaFlag = false; 

// Pre-config in NVS(preference)
String ssid = "";
String password = "";
String apiKey = ""; 
String city = "Taipei,TW";                     
String weatherUrl = "";

const char* mqttServer = "test.mosquitto.org"; 
const int mqttPort = 1883;
const char* mqttTopic = "mydevice/ota/command"; 

WiFiClient espClient;
PubSubClient mqttClient(espClient);

unsigned long lastMqttReconnectAttempt = 0;

void setupWiFi();
void connectMQTT();
void mqttCallback(char* topic, byte* payload, unsigned int length);
void performOTA(const String& url);
void displayStatus(const char* message);
void fetchWeather();
void buttonISR();
void weatherTask(void *pvParameters);

void setup() {
  Serial.begin(115200);

  dataMutex = xSemaphoreCreateMutex();
  buttonSemaphore = xSemaphoreCreateBinary(); 

  preferences.begin("config", true);
  ssid = preferences.getString("ssid", ""); 
  password = preferences.getString("password", "");
  apiKey = preferences.getString("apikey", "");
  preferences.end();
  weatherUrl = "http://api.openweathermap.org/data/2.5/weather?q=" + city + "&units=metric&appid=" + apiKey;

  pinMode(VEXT_PIN, OUTPUT);
  digitalWrite(VEXT_PIN, LOW);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW); 

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), buttonISR, FALLING);
  
  u8g2.begin();
  u8g2.setFont(u8g2_font_ncenB08_tr);

  setupWiFi();

  mqttClient.setServer(mqttServer, mqttPort);
  mqttClient.setCallback(mqttCallback);

  xTaskCreatePinnedToCore(weatherTask, "WeatherTask", 4096, NULL, 1, NULL, 0);
}
/*
Rebooting...
...
load:0x3fce3808,len:0x4bc
load:0x403c9700,len:0xbd8
load:0x403cc700,len:0x2a0c
entry 0x403c98d0

assert failed: xQueueSemaphoreTake queue.c:1545 (( pxQueue )) 

Backtrace: 0x403771de:0x3fcebc40 0x4037c499:0x3fcebc60 0x403823c9:0x3fcebc80 0x4037d496:0x3fcebdb0 0x420037a6:0x3fcebdf0 0x42003862:0x3fcebe40 0x42003943:0x3fcebe60 0x4200f9b2:0x3fcebeb0
*/

void loop() {

  if (WiFi.status() != WL_CONNECTED) {
    setupWiFi();
  }

  if (!mqttClient.connected()) {
    connectMQTT();
  } else {
    mqttClient.loop();
  }

  if (startOtaFlag && pendingOtaUrl != "") {
    startOtaFlag = false;
    currentState = STATE_OTA_UPDATING;
    performOTA(pendingOtaUrl);
    currentState = STATE_WEATHER;
  }

  if (currentState == STATE_WEATHER) {
    static unsigned long lastUIUpdate = 0;
    if (millis() - lastUIUpdate > 1000) {
      displayStatus("Weather Mode");
      lastUIUpdate = millis();
    }
  }

  delay(10);
}

void setupWiFi() {
  displayStatus("Connecting WiFi");
  digitalWrite(LED_PIN, HIGH);

  WiFi.begin(ssid, password);

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  
  digitalWrite(LED_PIN, LOW);
  Serial.println("\nWiFi Connected.");
}

void connectMQTT() { // Non-Blocking
  if (millis() - lastMqttReconnectAttempt > 5000 || lastMqttReconnectAttempt == 0) {
    Serial.print("Attempting MQTT connection...");
    String clientId = "ESP32Client-" + String(random(0xffff), HEX);
    
    if (mqttClient.connect(clientId.c_str())) {
      Serial.println("connected");
      mqttClient.subscribe(mqttTopic);
    } else {
      Serial.print("failed, rc=");
      Serial.print(mqttClient.state());
      Serial.println(" - Will try again in background.");
    }
    lastMqttReconnectAttempt = millis();
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, payload, length);

  if (!error && doc.containsKey("url")) {
    pendingOtaUrl = doc["url"].as<String>();
    startOtaFlag = true;
    Serial.println("OTA Command received. URL: " + pendingOtaUrl);
  }
}

void displayStatus(const char* message) {
  u8g2.clearBuffer();

  if (currentState == STATE_WEATHER) {
    u8g2.setFont(u8g2_font_ncenB08_tr);
    u8g2.drawStr(0, 15, locationName.c_str());

    if (xSemaphoreTake(dataMutex, (TickType_t)10) == pdTRUE) {
      char tempStr[32];
      sprintf(tempStr, "Temp: %.1f C", currentTemp);
      u8g2.drawStr(0, 35, tempStr);
      u8g2.drawStr(0, 55, weatherDesc.c_str());
      
      xSemaphoreGive(dataMutex);
    }
  } 
  else if (currentState == STATE_OTA_UPDATING) {
    u8g2.setFont(u8g2_font_ncenB08_tr);
    u8g2.drawStr(0, 20, message);
    u8g2.drawStr(0, 40, otaStatusMsg.c_str());
    char progStr[16];
    sprintf(progStr, "Progress: %d%%", otaProgress);
    u8g2.drawStr(0, 60, progStr);
  }
  
  u8g2.sendBuffer();
}

void IRAM_ATTR buttonISR() {
  static uint32_t lastPressTime = 0;
  uint32_t currentTime = millis();

  if (currentTime - lastPressTime > 200) {
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    xSemaphoreGiveFromISR(buttonSemaphore, &xHigherPriorityTaskWoken);

    if (xHigherPriorityTaskWoken) {
      portYIELD_FROM_ISR();
    }

    lastPressTime = currentTime;
  }
}

/*
Guru Meditation Error: Core  1 panic'ed (Interrupt wdt timeout on CPU1). 

Core  1 register dump:
PC      : 0x4037f516  PS      : 0x00060834  A0      : 0x8037e216  A1      : 0x3fc954b0  
A2      : 0x3fca7458  A3      : 0x3fcf4ff4  A4      : 0x00000004  A5      : 0x00060823  
A6      : 0x00060823  A7      : 0x00000001  A8      : 0x3fcf4ff4  A9      : 0x82002038  
A10     : 0x3fcf4ff4  A11     : 0x82002038  A12     : 0x3fc9b438  A13     : 0x00060823  
A14     : 0x02c959a0  A15     : 0x00ffffff  SAR     : 0x0000001c  EXCCAUSE: 0x00000006  
EXCVADDR: 0x00000000  LBEG    : 0x40056f5c  LEND    : 0x40056f72  LCOUNT  : 0xffffffff  
Core  1 was running in ISR context:
EPC1    : 0x4209c647  EPC2    : 0x00000000  EPC3    : 0x00000000  EPC4    : 0x4037f516


Backtrace: 0x4037f513:0x3fc954b0 ... 0x4037d9d8:0x3fcf4e60


Core  0 register dump:
PC      : 0x4037f6a9  PS      : 0x00060a34  A0      : 0x8037eec3  A1      : 0x3fceddd0  
A2      : 0x3fc959a0  A3      : 0xb33fffff  A4      : 0x0000abab  A5      : 0x00060a23  
A6      : 0x00060a23  A7      : 0x0000cdcd  A8      : 0x0000abab  A9      : 0xffffffff  
A10     : 0x3fca7598  A11     : 0x000000d0  A12     : 0x3fc9fab8  A13     : 0x00060023  
A14     : 0x02c959a0  A15     : 0x00ffffff  SAR     : 0x0000001b  EXCCAUSE: 0x00000006  
EXCVADDR: 0x00000000  LBEG    : 0x400570e8  LEND    : 0x400570f3  LCOUNT  : 0xffffffff  


Backtrace: 0x4037f6a6:0x3fceddd0 ... 0x42025837:0x3fcedf60
*/

void fetchWeather() {
  if (WiFi.status() == WL_CONNECTED) {
    HTTPClient http;
    Serial.println("Fetching weather data...");
    
    http.begin(weatherUrl);
    int httpCode = http.GET();

    if (httpCode == HTTP_CODE_OK) {
      String payload = http.getString();
      
      JsonDocument doc;
      DeserializationError error = deserializeJson(doc, payload);

      if (!error) {
        if (xSemaphoreTake(dataMutex, portMAX_DELAY)) {
          currentTemp = doc["main"]["temp"].as<float>();
          weatherDesc = doc["weather"][0]["main"].as<String>();
          xSemaphoreGive(dataMutex);
        }
        Serial.printf("Weather updated: %.1fC, %s\n", currentTemp, weatherDesc.c_str());
      } else {
        Serial.print("JSON Deserialize failed: ");
        Serial.println(error.c_str());
      }
    } else {
      Serial.printf("Weather API GET failed, error: %s\n", http.errorToString(httpCode).c_str());
    }

    http.end();
  }
}

void weatherTask(void *pvParameters) {
  while (1) {
    xSemaphoreTake(buttonSemaphore, pdMS_TO_TICKS(600000));
    if (currentState == STATE_WEATHER) {
      fetchWeather();
    }
  }
}

void performOTA(const String& url) {

  WiFiClientSecure secureClient;
  secureClient.setInsecure(); 

  HTTPClient http;
  
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  http.begin(secureClient, url);
  int httpCode = http.GET();

  if (httpCode != HTTP_CODE_OK) {
    Serial.printf("HTTP GET failed, error: %s (Code: %d)\n", http.errorToString(httpCode).c_str(), httpCode);
    otaStatusMsg = "HTTP Error";
    http.end();
    return;
  }

  int contentLength = http.getSize();
  if (contentLength <= 0) {
    Serial.println("Content-Length is unknown or 0. Aborting.");
    otaStatusMsg = "Size Error";
    http.end();
    return;
  }

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buff[1024] = { 0 };
  size_t size = stream->available();
  int written = 0;
  
  unsigned long lastDataTime = millis();
  const unsigned long TIMEOUT_MS = 10000;

  Serial.println("Starting OTA Download...");
  otaStatusMsg = "Downloading...";

  while (http.connected() && (written < contentLength)) {
    size = stream->available();

    if (size) {
      int c = stream->readBytes(buff, ((size > sizeof(buff)) ? sizeof(buff) : size));
      Update.write(buff, c);
      written += c;
      
      lastDataTime = millis(); 
      otaProgress = (written * 100) / contentLength;
      
      static unsigned long lastUpdate = 0;
      if (millis() - lastUpdate > 500) { 
        displayStatus("OTA Updating");
        lastUpdate = millis();
      }
    } else {
      delay(1); 
    }

    if ((millis() - lastDataTime > TIMEOUT_MS) || (WiFi.status() != WL_CONNECTED)) {
      Serial.println("\nNetwork dropped or timeout! Aborting OTA...");
      otaStatusMsg = "Timeout/Drop!";
      displayStatus("OTA Failed");
      delay(2000);
      
      Update.abort(); 
      http.end();
      return; 
    }
  }

  if (written == contentLength) {
    if (Update.end()) {
      if (Update.isFinished()) {
        Serial.println("\nOTA Success. Rebooting...");
        otaStatusMsg = "Success! Reboot...";
        displayStatus("OTA Done");
        delay(1000);
        ESP.restart(); 
      } else {
        Serial.println("\nOTA not finished? Something went wrong!");
      }
    } else {
      Serial.printf("\nOTA Error #: %d\n", Update.getError());
    }
  } else {
    Serial.printf("\nWritten only partial file! Written: %d, Total: %d\n", written, contentLength);
    Update.abort();
  }

  http.end();
}

