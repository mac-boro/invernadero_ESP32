#include <Arduino.h>
#include <WiFi.h>
#include <Firebase_ESP_Client.h>
#include <addons/TokenHelper.h>
#include <DHT.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <Preferences.h>
#include "secrets.h"

// ---------- Pines ----------
#define DHT_PIN      4
#define DHT_TYPE     DHT22        // cambia a DHT11 si tu sensor lo es
#define ONEWIRE_PIN  5
#define SOIL_PIN     34
#define FAN_PIN      26
#define PUMP_PIN     27

// Si tu módulo de relé se activa con LOW, intercambia estos valores
#define RELAY_ON     HIGH
#define RELAY_OFF    LOW

// ---------- Calibración humedad de suelo (ajústala, ver sección 7) ----------
const int SOIL_DRY = 3200;        // lectura con la sonda en el aire
const int SOIL_WET = 1300;        // lectura con la sonda en agua

// ---------- Seguridad y tiempos ----------
const unsigned long PUMP_MAX_MS   = 2UL * 60UL * 1000UL; // máx. 2 min de riego seguido
const unsigned long LOCAL_PERIOD  = 2000;                // lectura + lógica
const unsigned long SYNC_PERIOD   = 5000;                // sincronizar con Firebase

// ---------- Objetos ----------
DHT dht(DHT_PIN, DHT_TYPE);
OneWire oneWire(ONEWIRE_PIN);
DallasTemperature ds18(&oneWire);
Preferences prefs;

FirebaseData   fbdo;
FirebaseAuth   auth;
FirebaseConfig fbConfig;

String base = String("greenhouses/") + OWNER_UID;

// ---------- Estado ----------
float airTemp = NAN, airHum = NAN, soilTemp = NAN, soilHum = NAN;
float tempTh, humTh;                       // umbrales (persisten en memoria)
bool  fanManual = false,  fanManualState = false;
bool  pumpManual = false, pumpManualState = false;
bool  fanOn = false, pumpOn = false, pumpLocked = false;
unsigned long pumpOnSince = 0, tLocal = 0, tSync = 0, tWifi = 0;

float r1(float v) { return roundf(v * 10.0f) / 10.0f; }

void readSensors() {
  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) airTemp = t;
  if (!isnan(h)) airHum = h;

  ds18.requestTemperatures();
  float ts = ds18.getTempCByIndex(0);
  if (ts != DEVICE_DISCONNECTED_C) soilTemp = ts;

  long sum = 0;
  for (int i = 0; i < 10; i++) { sum += analogRead(SOIL_PIN); delay(5); }
  int raw = sum / 10;
  soilHum = constrain((SOIL_DRY - raw) * 100.0 / (SOIL_DRY - SOIL_WET), 0.0, 100.0);

  Serial.printf("Aire %.1fC %.1f%% | Suelo %.1fC %.0f%% (raw %d)\n",
                airTemp, airHum, soilTemp, soilHum, raw);
}

void applyLogic() {
  // ----- Extractor -----
  if (fanManual) {
    fanOn = fanManualState;
  } else if (!isnan(airTemp)) {
    if (airTemp > tempTh)            fanOn = true;
    else if (airTemp < tempTh - 1.0) fanOn = false;   // histéresis de 1 °C
  }

  // ----- Riego -----
  if (pumpManual) {
    if (pumpManualState && !pumpOn) pumpOnSince = millis();
    pumpOn = pumpManualState;
    pumpLocked = false;
  } else if (!isnan(soilHum)) {
    if (!pumpOn && soilHum < humTh && !pumpLocked) {
      pumpOn = true;
      pumpOnSince = millis();
    } else if (pumpOn && soilHum > humTh + 5.0) {      // histéresis de 5 %
      pumpOn = false;
    } else if (pumpOn && millis() - pumpOnSince > PUMP_MAX_MS) {
      pumpOn = false;
      pumpLocked = true;   // protección: sensor dañado o sin agua
    }
    if (soilHum >= humTh) pumpLocked = false;
  }

  digitalWrite(FAN_PIN,  fanOn  ? RELAY_ON : RELAY_OFF);
  digitalWrite(PUMP_PIN, pumpOn ? RELAY_ON : RELAY_OFF);
}

void syncCloud() {
  if (WiFi.status() != WL_CONNECTED || !Firebase.ready()) return;

  // 1) Leer órdenes de la app
  if (Firebase.RTDB.getJSON(&fbdo, base.c_str())) {
    FirebaseJson &json = fbdo.jsonObject();
    FirebaseJsonData r;

    json.get(r, "fan/manual");        if (r.success) fanManual = r.to<bool>();
    json.get(r, "fan/state");         if (r.success) fanManualState = r.to<bool>();
    json.get(r, "irrigation/manual"); if (r.success) pumpManual = r.to<bool>();
    json.get(r, "irrigation/state");  if (r.success) pumpManualState = r.to<bool>();

    float newT = tempTh, newH = humTh;
    json.get(r, "config/tempThreshold"); if (r.success) newT = r.to<float>();
    json.get(r, "config/humThreshold");  if (r.success) newH = r.to<float>();
    if (newT != tempTh || newH != humTh) {
      tempTh = newT; humTh = newH;
      prefs.putFloat("tempTh", tempTh);
      prefs.putFloat("humTh", humTh);
      Serial.println("Umbrales actualizados y guardados");
    }
  } else {
    Serial.println(fbdo.errorReason());
  }

  // 2) Aplicar con las órdenes recién leídas
  applyLogic();

  // 3) Publicar lecturas y estado real de actuadores
  FirebaseJson out;
  if (!isnan(airTemp))  out.set("air/temp",  r1(airTemp));
  if (!isnan(airHum))   out.set("air/hum",   r1(airHum));
  if (!isnan(soilTemp)) out.set("soil/temp", r1(soilTemp));
  if (!isnan(soilHum))  out.set("soil/hum",  r1(soilHum));
  out.set("fan/state", fanOn);
  out.set("irrigation/state", pumpOn);
  if (!Firebase.RTDB.updateNode(&fbdo, base.c_str(), &out)) {
    Serial.println(fbdo.errorReason());
  }
  Firebase.RTDB.setTimestamp(&fbdo, (base + "/lastSeen").c_str());
}

void setup() {
  Serial.begin(115200);

  pinMode(FAN_PIN, OUTPUT);  digitalWrite(FAN_PIN, RELAY_OFF);
  pinMode(PUMP_PIN, OUTPUT); digitalWrite(PUMP_PIN, RELAY_OFF);
  analogSetPinAttenuation(SOIL_PIN, ADC_11db);

  dht.begin();
  ds18.begin();

  prefs.begin("cfg", false);
  tempTh = prefs.getFloat("tempTh", 30.0);
  humTh  = prefs.getFloat("humTh", 40.0);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Conectando WiFi");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(500); Serial.print(".");
  }
  Serial.println(WiFi.status() == WL_CONNECTED ? "\nWiFi OK" : "\nSin WiFi: modo autónomo");

  fbConfig.api_key = API_KEY;
  fbConfig.database_url = DATABASE_URL;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;
  fbConfig.token_status_callback = tokenStatusCallback;
  Firebase.begin(&fbConfig, &auth);
}

void loop() {
  unsigned long now = millis();

  if (now - tLocal >= LOCAL_PERIOD) {      // funciona aunque no haya internet
    tLocal = now;
    readSensors();
    applyLogic();
  }

  if (now - tSync >= SYNC_PERIOD) {
    tSync = now;
    syncCloud();
  }

  if (WiFi.status() != WL_CONNECTED && now - tWifi > 10000) {
    tWifi = now;
    WiFi.reconnect();
  }
}