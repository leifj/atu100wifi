#include <Arduino.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <WiFiManager.h>
#include <ESPAsyncWebServer.h>
#include <SPIFFS.h>
#include <Update.h>
#include <Wire.h>
#ifdef VDISP
#include <vdisp.h>
#endif
#ifdef EDISP
#include "edisp.h"
#endif
#include <ESPmDNS.h>

#define BYPASS_PIN 0
#define RESET_PIN 15
#define PWR_PIN 14
#define AUTO_PIN 4

#define I2C_FREQ 200000
#define SDA_1 21
#define SCL_1 22
#define SDA_2 33
#define SCL_2 32

#define FW_VERSION "1.4"

bool on = false;

#ifdef VDISP
bool dirty = false;
unsigned long cleanTime = 0;
bool published = true;

char ddram[LCD_LENGTH];
bool ramIndex = DDRAM;
uint8_t currentAddress = 0;
bool entryModeIncrement = true;
bool entryModeShift = false;
bool nibbleIndex = 0;
uint8_t loNibble = 0;
uint8_t hiNibble = 0;
#endif

#ifdef EDISP
AtuStatus status;
#endif

StaticJsonDocument<1536> doc;

AsyncWebServer server(80);

// --- OTA -----------------------------------------------------------------
// Custom handler instead of ESPAsyncHTTPUpdateServer. The library starts a
// filesystem update with SPIFFS.totalBytes(), which is smaller than the
// partition; the full-size spiffs.bin is then truncated and the filesystem is
// corrupted. Using UPDATE_SIZE_UNKNOWN makes Update use the partition size.
static bool otaAuthorized = false;
static bool otaFilesystem = false;
static bool otaFailed = false;
static String otaError;

static void otaFail() {
  otaFailed = true;
  otaError = Update.errorString();
  Serial.printf("OTA error: %s\n", otaError.c_str());
  Update.abort();
  if (otaFilesystem) {
    // Best effort: the image may be unusable after a partial write.
    SPIFFS.begin(false);
  }
}

static const char otaPage[] PROGMEM = R"rawliteral(
<!doctype html><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ATU-100 update</title>
<style>body{font-family:system-ui,sans-serif;max-width:34rem;margin:3rem auto;padding:0 1rem}
fieldset{margin:1rem 0}button{margin-top:.5rem}</style>
<h1>ATU-100 update</h1>
<form method="post" action="/update?name=firmware" enctype="multipart/form-data">
<fieldset><legend>Firmware</legend><input type="file" name="firmware" accept=".bin" required><br><button>Upload firmware</button></fieldset></form>
<form method="post" action="/update?name=filesystem" enctype="multipart/form-data">
<fieldset><legend>Filesystem</legend><input type="file" name="filesystem" accept=".bin" required><br><button>Upload filesystem</button></fieldset></form>
<p><a href="/">Back to status</a></p>
)rawliteral";

static void otaRequest(AsyncWebServerRequest *request) {
  if (!otaAuthorized) {
    request->requestAuthentication();
    return;
  }
  if (otaFailed || Update.hasError()) {
    String msg = F("Update failed: ");
    msg += otaError.length() ? otaError : Update.errorString();
    request->send(500, "text/plain", msg);
    return;
  }
  request->send(200, "text/plain", F("Update Success! Rebooting..."));
  delay(1000);
  ESP.restart();
}

static void otaUpload(AsyncWebServerRequest *request, String filename,
                      size_t index, uint8_t *data, size_t len, bool final) {
  if (index == 0) {
    otaFailed = false;
    otaError = "";
    otaFilesystem = false;
    otaAuthorized = request->authenticate(OTA_USER, OTA_PASSWORD);
    if (!otaAuthorized) {
      return;
    }

    String kind = "firmware";
    if (request->hasParam("name")) {
      kind = request->getParam("name")->value();
    }
    otaFilesystem = (kind == "filesystem");

    if (otaFilesystem) {
      // Unmount before writing raw sectors: a mounted SPIFFS keeps stale
      // metadata in RAM and will not mount cleanly after the raw write.
      SPIFFS.end();
    }

    if (!Update.begin(UPDATE_SIZE_UNKNOWN, otaFilesystem ? U_SPIFFS : U_FLASH)) {
      otaFail();
      return;
    }
    Serial.printf("OTA start: %s (%s)\n",
                  otaFilesystem ? "filesystem" : "firmware", filename.c_str());
  }

  if (!otaAuthorized || otaFailed) {
    return;
  }

  if (len && Update.write(data, len) != len) {
    otaFail();
    return;
  }

  if (final) {
    if (Update.end(true)) {
      Serial.printf("OTA done: %u bytes\n", (unsigned)Update.size());
    } else {
      otaFail();
    }
  }
}

void addBool(JsonDocument *doc, String name, bool value) {
  if (value) {
    (*doc)[name].set("true");
  } else {
    (*doc)[name].set("false");
  }
}

void addInt(JsonDocument *doc, String name, int value) {
    (*doc)[name].set(value);
}

void addString(JsonDocument *doc, String name,String value) {
    (*doc)[name].set(value);
}

// Copy a parsed LCD field into a fixed buffer, trimming padding and
// substituting "--" when the ATU did not report a value.
void setStatusField(char *dst, size_t len, String src) {
    src.trim();
    if (src.length() == 0) {
        snprintf(dst, len, "--");
    } else {
        src.toCharArray(dst, len);
    }
}

void getStatus(AsyncWebServerRequest *request) {
  char buffer[1536];
  addBool(&doc,"power",on);
  addString(&doc,"version",FW_VERSION);
  addString(&doc,"ip",WiFi.localIP().toString());
  doc["uptime"] = millis() / 1000;
  doc["rssi"] = WiFi.RSSI();
  doc["heap"] = ESP.getFreeHeap();
  // LCD capture diagnostics: how many I2C bytes have arrived from the
  // coupler MCU, and the raw first line of the captured display.
  addInt(&doc,"i2c",(int)vdispWrites);
  String lcd;
  for (int i = 0; i < 40; i++) {
    char c = ddram[i];
    lcd += (c >= 32 && c < 127) ? c : '.';
  }
  addString(&doc,"lcd",lcd);
  serializeJson(doc, buffer);
  
  request->send(200, "application/json", buffer);
}

void setupApi() {
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Methods", "GET, POST, PUT");
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Headers", "Content-Type");
  server.serveStatic("/", SPIFFS, "/").setDefaultFile("index.html");
  server.serveStatic("/s/", SPIFFS, "/");
  // Registered after the static handlers: ESPAsyncWebServer checks handlers
  // newest-first, so these win over the serveStatic fallbacks.
  server.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send(204);  // no favicon; stop browsers from re-fetching errors
  });
  server.onNotFound([](AsyncWebServerRequest *request) {
    request->send(404, "text/plain", "not found");
  });
  server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *request){
    getStatus(request);
  });
  server.on("/api/reset", HTTP_GET, [](AsyncWebServerRequest *request){
    digitalWrite(RESET_PIN, HIGH);
    delay(250);
    digitalWrite(RESET_PIN, LOW);
    getStatus(request);
  });
  server.on("/api/tune", HTTP_GET, [](AsyncWebServerRequest *request){
    digitalWrite(RESET_PIN, HIGH);
    delay(500);
    digitalWrite(RESET_PIN, LOW);
    getStatus(request);
  });
  server.on("/api/bypass", HTTP_GET, [](AsyncWebServerRequest *request){
    digitalWrite(BYPASS_PIN, HIGH);
    delay(500);

    digitalWrite(BYPASS_PIN, LOW);
    getStatus(request);
  });
  server.on("/api/auto", HTTP_GET, [](AsyncWebServerRequest *request){
    digitalWrite(AUTO_PIN, HIGH);
    delay(500);
    digitalWrite(AUTO_PIN, LOW);
    getStatus(request);
  });
  server.on("/api/on", HTTP_GET, [](AsyncWebServerRequest *request){
    digitalWrite(PWR_PIN, HIGH);
    on=true;
    #ifdef EDISP
    status.power = true;
    status.valid = false;
    #endif
    #ifdef VDISP
    static bool vdispStarted = false;
    if (!vdispStarted) {
      // Initialize the I2C LCD sniffer exactly once: repeated Wire.begin()
      // on the ESP32 I2C slave eventually wedges the peripheral (observed
      // as telemetry freezing at zeros until a full power cycle).
      delay(500);
      Wire.begin(LCD_ADDRESS);
      Wire.onReceive(onReceive);
      for (int i = 0; i < LCD_LENGTH; i+=1) {
        ddram[i] = 0x20;
      }
      vdispStarted = true;
    }
    addBool(&doc,"info",true);
    #endif
    getStatus(request);
  });
  server.on("/api/off", HTTP_GET, [](AsyncWebServerRequest *request){
    digitalWrite(PWR_PIN, LOW);
    on=false;
    #ifdef EDISP
    status.power = false;
    #endif
    getStatus(request);
  });
  // Authenticated OTA at /update (firmware + filesystem)
  server.on("/update", HTTP_GET, [](AsyncWebServerRequest *request) {
    if (!request->authenticate(OTA_USER, OTA_PASSWORD)) {
      return request->requestAuthentication();
    }
    request->send_P(200, "text/html", otaPage);
  });
  server.on("/update", HTTP_POST, otaRequest, otaUpload);
  server.begin();
}

void setup() {
    // put your setup code here, to run once:

    Serial.begin(115200);
    // This delay gives the chance to wait for a Serial Monitor without blocking if none is found
    delay(1500);
    
    Serial.println("setup start");

#ifdef EDISP
    Serial.println("initializing wire2 and oled");
    if (!edispBegin(SDA_2, SCL_2, I2C_FREQ)) {
      Serial.println(F("failed to start SSD1306 OLED"));
      delay(2000);
      ESP.restart();
    }
    edispSplash("SA0LEF ATU-100", "booting...");
#endif
    Serial.println("wifi setup");
#ifdef EDISP
    edispSplash("SA0LEF ATU-100", "wifi...");
#endif
    //WiFi.mode(WIFI_STA); // explicitly set mode, esp defaults to STA+AP
    // it is a good practice to make sure your code sets wifi mode how you want it.
    WiFi.setHostname("atu100");  // same pattern as ESPels init_web()

    //WiFiManager, Local intialization. Once its business is done, there is no need to keep it around
    WiFiManager wm;
    WiFi.mode(WIFI_STA);

    // reset settings - wipe stored credentials for testing
    // these are stored by the esp library
    // wm.resetSettings();

    // Automatically connect using saved credentials,
    // if connection fails, it starts an access point with the specified name ( "AutoConnectAP"),
    // if empty will auto generate SSID, if password is blank it will be anonymous AP (wm.autoConnect())
    // then goes into a blocking loop awaiting configuration and will return success result
    bool res;      
    //wm.setDebugOutput(true);
    res = wm.autoConnect();

    if(!res) {
        Serial.println("Failed to connect");
#ifdef EDISP
        edispSplash("SA0LEF ATU-100", "wifi FAIL");
#endif
        delay(2000);
        //ESP.restart();
    } 
    else {
        //if you get here you have connected to the WiFi
#ifdef EDISP
        edispSplash("SA0LEF ATU-100", "wifi connected");
#endif
        Serial.println("Connected...yeey :)");
        // Post-connect ritual, same as ESPels connectToWifi():
        // keep the radio out of modem sleep (ping otherwise swings to
        // 200-300 ms between beacons and HTTP stalls on a marginal link),
        // and let the stack re-associate on its own.
        WiFi.setAutoReconnect(true);
        WiFi.persistent(true);
        WiFi.setSleep(false);
    }

    if(!SPIFFS.begin(true)){
        Serial.println("An Error has occurred while mounting SPIFFS");
        return;
    }

    if (!MDNS.begin("atu100")) {   // Set the hostname to "esp32swr.local"
        Serial.println("Error setting up MDNS responder!");
        delay(1000);
    } else {
        Serial.println("mDNS responder started");
    }
    MDNS.addService("http", "tcp", 80);

    gpio_pad_select_gpio(RESET_PIN);
    pinMode(RESET_PIN,OUTPUT);
    gpio_pad_select_gpio(PWR_PIN);
    pinMode(PWR_PIN,OUTPUT);
    gpio_pad_select_gpio(AUTO_PIN);
    pinMode(AUTO_PIN,OUTPUT);
    gpio_pad_select_gpio(BYPASS_PIN);
    pinMode(BYPASS_PIN,OUTPUT);
#ifdef EDISP
    edispSplash("SA0LEF ATU-100", "api starting...");
#endif
    setupApi();
    doc.clear();
    addBool(&doc,"info",false);
#ifdef EDISP
    edispSplash("SA0LEF ATU-100", "ready");
    delay(400);
    status.uptime = millis();
    status.freeHeap = ESP.getFreeHeap();
    status.wifiConnected = (WiFi.status() == WL_CONNECTED);
    if (status.wifiConnected) {
        WiFi.localIP().toString().toCharArray(status.ip, sizeof(status.ip));
        status.rssi = WiFi.RSSI();
    }
    edispRender(status, true);
#endif
}

unsigned const int interval = 30*1000;
unsigned long last = 0;
#ifdef EDISP
unsigned long lastDisplay = 0;
#endif
void loop() {
    unsigned long cur = millis();
    // if WiFi is down, try reconnecting
    if ((WiFi.status() != WL_CONNECTED) && (cur - last >= interval)) {
        Serial.print(millis());
        Serial.println("Reconnecting to WiFi...");
        WiFi.disconnect();
        WiFi.reconnect();
        last = cur;
    }

#ifdef VDISP
    if (dirty) {
        dirty = false;
        published = false;
        cleanTime = millis();
    } else if ((millis() - cleanTime > PUBLISH_THRESHOLD) && !published) {
        
        String displayContent = ddram;
        if (displayContent.substring(0, 4) != "PWR=") {
            Serial.printf("wrong line format (%s)\n",displayContent);
        } else {
            String pwrIn = displayContent.substring(4, 7);
            pwrIn.trim();
            bool autoMode = (displayContent.charAt(8) == '.');
            bool txing = (displayContent.charAt(11) == '=') || ((displayContent.charAt(76) == '='));
            bool tuning = displayContent.substring(68, 72) == "TUNE";
            bool resetting = displayContent.substring(64, 69) == "RESET";

            String swr = "";
            if (displayContent.substring(64, 68) == "SWR=" && !tuning) {
                swr = displayContent.substring(68, 72);
            }
            String pwrOut = "";
            String efficiency = "";
            bool lcNetwork = false;
            String inductance = "";
            String capacitance = "";
            if (txing) {
                pwrOut = displayContent.substring(12, 15);
                efficiency = displayContent.substring(77, 79);
            } else if (displayContent.charAt(9) == 'L') {
                lcNetwork = true;
                inductance = displayContent.substring(11, 15);
                capacitance = displayContent.substring(75, 79);
                capacitance.trim();
            } else {
                lcNetwork = true;
                inductance = displayContent.substring(75, 79);
                capacitance = displayContent.substring(11, 15);
                capacitance.trim();
            }
            doc.clear();
            addBool(&doc,"tuning", tuning);
            addBool(&doc,"resetting", resetting);
            addBool(&doc,"auto_mode",autoMode);
            addString(&doc,"pwr_in",pwrIn);
            if (txing) {
                addBool(&doc,"txing",true);
                addString(&doc,"pwr_out",pwrOut);
                addString(&doc,"efficiency",efficiency);
            } else {
                addBool(&doc,"txing",false);
                addString(&doc,"pwr_out","0");
                addString(&doc,"efficiency","0");
            }
            if (swr != "") {
                addString(&doc,"swr",swr);
            } else {
                addString(&doc,"swr","0");
            }
            if (inductance != "" && capacitance != "") {
                addString(&doc,"inductance",inductance);
                addString(&doc,"capacitance",capacitance);
            }
#ifdef EDISP
            status.valid = true;
            status.autoMode = autoMode;
            status.txing = txing;
            status.tuning = tuning;
            status.resetting = resetting;
            setStatusField(status.pwrIn, sizeof(status.pwrIn), pwrIn);
            setStatusField(status.pwrOut, sizeof(status.pwrOut), pwrOut);
            setStatusField(status.swr, sizeof(status.swr), swr);
            setStatusField(status.efficiency, sizeof(status.efficiency), efficiency);
            setStatusField(status.inductance, sizeof(status.inductance), inductance);
            setStatusField(status.capacitance, sizeof(status.capacitance), capacitance);
#endif
            published = true;
        }
    }
#endif
#ifdef EDISP
    unsigned long now = millis();
    if (now - lastDisplay >= 500) {
        lastDisplay = now;
        status.uptime = now;
        status.freeHeap = ESP.getFreeHeap();
        status.wifiConnected = (WiFi.status() == WL_CONNECTED);
        if (status.wifiConnected) {
            WiFi.localIP().toString().toCharArray(status.ip, sizeof(status.ip));
            status.rssi = WiFi.RSSI();
        } else {
            status.ip[0] = '\0';
            status.rssi = 0;
        }
        edispRender(status);
    }
#endif
    delay(1);
}                          
