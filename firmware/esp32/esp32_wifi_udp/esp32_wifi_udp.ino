/*
 * esp32_wifi_udp.ino
 * ESP32 -> Jetson Orin Nano por WiFi (UDP).
 *
 * Cada SEND_PERIOD_S lee los sensores y manda una linea JSON a JETSON_HOST:JETSON_PORT:
 *
 *      {"id":"esp32-01","temp":24.0,"hum":55.0,"soil":43.5,"soil_mv":1950,"light":62.3,"light_mv":1930,"rssi":-52,"uptime":600,"seq":2}
 *
 *  - temp / hum = temperatura (C) y humedad del aire (%) del DHT11 en GPIO 4.
 *    Si el DHT11 no responde se mandan como null.
 *  - soil = humedad de suelo en % (sensor capacitivo en GPIO 36 / ADC1_CH0),
 *    alimentado desde SOIL_PWR_PIN solo mientras se mide.
 *  - light = nivel de luz en % (fotorresistencia en divisor de voltaje,
 *    GPIO 39 / ADC1_CH3). 0 % = oscuro, 100 % = mucha luz.
 *
 * LOW_POWER_MODE (macro abajo):
 *   1 = bajo consumo: despierta -> lee -> conecta WiFi -> manda -> deep sleep.
 *       seq y uptime se guardan en memoria RTC y sobreviven al deep sleep.
 *       El LED solo se enciende el par de segundos que hay WiFi en cada ciclo.
 *   0 = continuo: WiFi siempre conectado (se reconecta solo), LED encendido
 *       fijo mientras hay WiFi, envio cada SEND_PERIOD_S desde loop().
 *
 * SENSOR_TEST_MODE (macro abajo):
 *   1 = prueba de sensores: no enciende el WiFi ni manda nada; solo imprime
 *       las lecturas en el monitor serie cada TEST_PERIOD_MS. Util para
 *       revisar cableado y sacar los valores de calibracion (soil_mv, light_mv).
 *       Tiene prioridad sobre LOW_POWER_MODE.
 *   0 = funcionamiento normal.
 *
 * Placa: "ESP32 Dev Module". Monitor serie a 115200.
 * Librerias: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor".
 */

#include <WiFi.h>
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include <DHT.h>
#include "esp_sleep.h"
#include "secrets.h"

// ---------------- Parametros ----------------
#define SENSOR_TEST_MODE 0               // 1 = solo imprime lecturas por serie, sin WiFi ni envio
#define TEST_PERIOD_MS   2000UL           // periodo de lectura en SENSOR_TEST_MODE
#define LOW_POWER_MODE   0                // 1 = deep sleep entre envios, 0 = siempre despierta

#define DEVICE_ID        "esp32-01"
#define JETSON_HOST      "192.168.100.84" // IP de la Jetson en la red WiFi, o su hostname
#define JETSON_PORT      5005
#define SEND_PERIOD_S    300UL            // 5 minutos entre envios (en ambos modos)
#define WIFI_TIMEOUT_MS  10000UL

// Sensor capacitivo de humedad de suelo en ADC1_CH0 (GPIO 36 / VP).
// Calibracion: SOIL_DRY_MV = lectura al aire (seco), SOIL_WET_MV = sumergido en agua.
#define SOIL_PIN         36
#define SOIL_DRY_MV      2834
#define SOIL_WET_MV      1528
#define SOIL_SAMPLES     16
// VCC del sensor de suelo conectado a este GPIO: se enciende solo para medir.
// -1 = sensor alimentado siempre desde 3V3.
#define SOIL_PWR_PIN     25
#define SOIL_SETTLE_MS   200

// Fotorresistencia (LDR) en ADC1_CH3 (GPIO 39 / VN), en divisor con una resistencia fija.
// Calibracion: LIGHT_DARK_MV = lectura tapando la LDR, LIGHT_BRIGHT_MV = con luz directa.
// Sirve en cualquier sentido del divisor: si con luz baja el voltaje, DARK_MV sera
// mayor que BRIGHT_MV y el calculo se ajusta solo.
#define LIGHT_PIN        39
#define LIGHT_DARK_MV    100
#define LIGHT_BRIGHT_MV  3000
#define LIGHT_SAMPLES    16

// DHT11 (temperatura y humedad del aire)
#define DHT_PIN          4
#define DHT_TYPE         DHT11
// --------------------------------------------

#ifndef LED_BUILTIN
#define LED_BUILTIN 2
#endif

// Memoria RTC: se conserva durante el deep sleep (en modo continuo se usa igual).
RTC_DATA_ATTR uint32_t rtcSeq       = 0;
RTC_DATA_ATTR uint32_t rtcUptimeS   = 0;
RTC_DATA_ATTR uint8_t  rtcBssid[6]  = {0};
RTC_DATA_ATTR int32_t  rtcChannel   = 0;

WiFiUDP udp;
DHT dht(DHT_PIN, DHT_TYPE);

// Debe ir antes de cualquier funcion: Arduino inserta ahi los prototipos automaticos.
struct Reading {
  float    temp;
  float    hum;
  uint32_t soilMv;
  float    soilPct;
  uint32_t lightMv;
  float    lightPct;
};

// ---------------- Sensores ----------------

static uint32_t readSoilMilliVolts() {
  if (SOIL_PWR_PIN >= 0) {
    digitalWrite(SOIL_PWR_PIN, HIGH);
    delay(SOIL_SETTLE_MS);
  }
  uint32_t sum = 0;
  for (int i = 0; i < SOIL_SAMPLES; i++) {
    sum += analogReadMilliVolts(SOIL_PIN);
    delay(2);
  }
  if (SOIL_PWR_PIN >= 0) digitalWrite(SOIL_PWR_PIN, LOW);
  return sum / SOIL_SAMPLES;
}

// 0 % = seco (SOIL_DRY_MV), 100 % = agua (SOIL_WET_MV). Mas humedad -> menos voltaje.
static float soilPercent(uint32_t mv) {
  float pct = 100.0f * (float)(SOIL_DRY_MV - (int32_t)mv) / (float)(SOIL_DRY_MV - SOIL_WET_MV);
  if (pct < 0.0f)   pct = 0.0f;
  if (pct > 100.0f) pct = 100.0f;
  return pct;
}

static uint32_t readLightMilliVolts() {
  uint32_t sum = 0;
  for (int i = 0; i < LIGHT_SAMPLES; i++) {
    sum += analogReadMilliVolts(LIGHT_PIN);
    delay(2);
  }
  return sum / LIGHT_SAMPLES;
}

// 0 % = oscuro (LIGHT_DARK_MV), 100 % = luz directa (LIGHT_BRIGHT_MV).
static float lightPercent(uint32_t mv) {
  float pct = 100.0f * (float)((int32_t)mv - LIGHT_DARK_MV) / (float)(LIGHT_BRIGHT_MV - LIGHT_DARK_MV);
  if (pct < 0.0f)   pct = 0.0f;
  if (pct > 100.0f) pct = 100.0f;
  return pct;
}

// El DHT11 a veces falla una lectura: hasta 3 intentos separados 1.1 s.
static void readDht(float &temp, float &hum) {
  for (int i = 0; i < 3; i++) {
    if (i > 0) delay(1100);
    temp = dht.readTemperature(false, true);  // force = true: lectura nueva
    hum  = dht.readHumidity();
    if (!isnan(temp) && !isnan(hum)) return;
  }
  Serial.println("[DHT] Sin lectura del DHT11 (revisa el cable de DATA en GPIO 4)");
}

static Reading readSensors() {
  Reading r;
  r.soilMv  = readSoilMilliVolts();
  r.soilPct = soilPercent(r.soilMv);
  r.lightMv  = readLightMilliVolts();
  r.lightPct = lightPercent(r.lightMv);
  readDht(r.temp, r.hum);
  return r;
}

static void jsonNumber(char *buf, size_t len, float v) {
  if (isnan(v)) snprintf(buf, len, "null");
  else          snprintf(buf, len, "%.1f", v);
}

// ---------------- Red ----------------

// Conecta al WiFi. Si hay canal/BSSID guardados (deep sleep) intenta sin escanear.
static bool connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(DEVICE_ID);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);

  bool fast = (rtcChannel > 0);
  if (fast) WiFi.begin(WIFI_SSID, WIFI_PASSWORD, rtcChannel, rtcBssid);
  else      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    // Si la conexion rapida no funciona en 4 s (el router cambio de canal), escanear normal.
    if (fast && millis() - start > 4000) {
      Serial.println("[WIFI] Conexion rapida fallo, escaneando...");
      fast = false;
      rtcChannel = 0;
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    if (millis() - start > WIFI_TIMEOUT_MS) {
      rtcChannel = 0;
      return false;
    }
    delay(20);
  }

  rtcChannel = WiFi.channel();
  memcpy(rtcBssid, WiFi.BSSID(), 6);
  return true;
}

static void printConnected() {
  Serial.printf("[WIFI] Conectado a \"%s\"  IP %s  canal %d  RSSI %d dBm\n",
                WIFI_SSID, WiFi.localIP().toString().c_str(),
                (int)WiFi.channel(), (int)WiFi.RSSI());
}

static bool resolveJetson(IPAddress &ip) {
  if (ip.fromString(JETSON_HOST)) return true;
  static bool mdnsStarted = false;
  if (!mdnsStarted) mdnsStarted = MDNS.begin(DEVICE_ID);
  ip = MDNS.queryHost(JETSON_HOST, 2000);
  if (ip == IPAddress((uint32_t)0)) {
    Serial.printf("[DNS] No se encontro '%s.local' por mDNS\n", JETSON_HOST);
    return false;
  }
  return true;
}

// Arma el JSON y lo manda. Requiere WiFi conectado.
static bool sendReading(const Reading &r) {
  IPAddress jetsonIp;
  if (!resolveJetson(jetsonIp)) return false;

  char tempStr[12], humStr[12];
  jsonNumber(tempStr, sizeof(tempStr), r.temp);
  jsonNumber(humStr, sizeof(humStr), r.hum);

  char payload[256];
  int len = snprintf(payload, sizeof(payload),
                     "{\"id\":\"%s\",\"temp\":%s,\"hum\":%s,\"soil\":%.1f,\"soil_mv\":%lu,"
                     "\"light\":%.1f,\"light_mv\":%lu,\"rssi\":%d,\"uptime\":%lu,\"seq\":%lu}",
                     DEVICE_ID, tempStr, humStr, r.soilPct, (unsigned long)r.soilMv,
                     r.lightPct, (unsigned long)r.lightMv,
                     (int)WiFi.RSSI(), (unsigned long)(rtcUptimeS + millis() / 1000UL),
                     (unsigned long)rtcSeq);

  bool ok = udp.beginPacket(jetsonIp, JETSON_PORT) &&
            udp.write((const uint8_t *)payload, len) == (size_t)len &&
            udp.endPacket();
  if (ok) {
    Serial.printf("[UDP] -> %s:%d  %s\n", jetsonIp.toString().c_str(), JETSON_PORT, payload);
    rtcSeq++;
  } else {
    Serial.println("[UDP] Error al enviar el datagrama");
  }
  return ok;
}

// ---------------- Comun ----------------

static void initHardware() {
  Serial.begin(115200);
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);
  if (SOIL_PWR_PIN >= 0) {
    pinMode(SOIL_PWR_PIN, OUTPUT);
    digitalWrite(SOIL_PWR_PIN, LOW);
  }
  analogReadResolution(12);
  analogSetPinAttenuation(SOIL_PIN, ADC_11db);  // rango ~0-3.1 V
  analogSetPinAttenuation(LIGHT_PIN, ADC_11db);
  dht.begin();
}

static void printBanner() {
  Serial.println();
  Serial.println("************************************************");
  Serial.println(" ESP32 -> Jetson : telemetria por WiFi/UDP");
  Serial.println("************************************************");
  Serial.printf("[APP] Destino %s:%d, cada %lu s, modo %s\n", JETSON_HOST, JETSON_PORT,
                SEND_PERIOD_S, LOW_POWER_MODE ? "BAJO CONSUMO (deep sleep)" : "CONTINUO");
}

#if SENSOR_TEST_MODE
// =====================================================================
//  Modo prueba de sensores: sin WiFi, solo imprime lecturas por serie.
// =====================================================================

void setup() {
  initHardware();
  WiFi.mode(WIFI_OFF);
  Serial.println();
  Serial.println("************************************************");
  Serial.println(" PRUEBA DE SENSORES (sin WiFi, no se envia nada)");
  Serial.println("************************************************");
  Serial.printf("[TEST] Lectura cada %lu ms. Pon SENSOR_TEST_MODE 0 para operar normal.\n",
                TEST_PERIOD_MS);
}

void loop() {
  unsigned long start = millis();
  Reading r = readSensors();

  char tempStr[12], humStr[12];
  jsonNumber(tempStr, sizeof(tempStr), r.temp);
  jsonNumber(humStr, sizeof(humStr), r.hum);

  Serial.printf("[TEST] temp %s C | hum %s %% | suelo %5.1f %% (%4lu mV) | luz %5.1f %% (%4lu mV)\n",
                tempStr, humStr,
                r.soilPct, (unsigned long)r.soilMv,
                r.lightPct, (unsigned long)r.lightMv);

  digitalWrite(LED_BUILTIN, !digitalRead(LED_BUILTIN));  // parpadeo = sigue leyendo

  unsigned long elapsed = millis() - start;
  if (elapsed < TEST_PERIOD_MS) delay(TEST_PERIOD_MS - elapsed);
}

#elif LOW_POWER_MODE
// =====================================================================
//  Modo bajo consumo: todo ocurre en setup() y luego deep sleep.
// =====================================================================

static void goToSleep() {
  digitalWrite(LED_BUILTIN, LOW);
  if (SOIL_PWR_PIN >= 0) digitalWrite(SOIL_PWR_PIN, LOW);

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  // Restar el tiempo que estuvo despierta para mantener el periodo.
  uint64_t awakeUs  = (uint64_t)millis() * 1000ULL;
  uint64_t periodUs = (uint64_t)SEND_PERIOD_S * 1000000ULL;
  uint64_t sleepUs  = (awakeUs < periodUs) ? (periodUs - awakeUs) : 1000000ULL;

  rtcUptimeS += SEND_PERIOD_S;

  Serial.printf("[SLEEP] Despierta %lu ms. Durmiendo %lu s...\n",
                (unsigned long)millis(), (unsigned long)(sleepUs / 1000000ULL));
  Serial.flush();

  esp_sleep_enable_timer_wakeup(sleepUs);
  esp_deep_sleep_start();
}

void setup() {
  setCpuFrequencyMhz(80);  // suficiente para WiFi y consume menos que 240 MHz
  initHardware();

  bool wokeByTimer = (esp_sleep_get_wakeup_causes() & BIT(ESP_SLEEP_WAKEUP_TIMER)) != 0;
  if (!wokeByTimer) {
    // Arranque normal (energia o RESET): reiniciar contadores.
    rtcSeq = 0;
    rtcUptimeS = 0;
    rtcChannel = 0;
    printBanner();
  }

  // Sensores ANTES del WiFi para que el radio este encendido el menor tiempo posible.
  Reading r = readSensors();

  if (!connectWiFi()) {
    Serial.printf("[WIFI] No se pudo conectar a \"%s\". Se reintenta en el siguiente ciclo.\n", WIFI_SSID);
    goToSleep();
  }
  digitalWrite(LED_BUILTIN, HIGH);   // LED encendido = WiFi conectado
  printConnected();

  udp.begin(0);
  sendReading(r);
  delay(150);  // dar tiempo a que el paquete salga por el radio antes de apagarlo

  goToSleep();
}

void loop() {
  // No se usa en modo bajo consumo.
}

#else
// =====================================================================
//  Modo continuo: WiFi siempre conectado, envio periodico desde loop().
// =====================================================================

static unsigned long lastSend = 0;
static bool firstSend         = true;
static bool wasConnected      = false;

void setup() {
  initHardware();
  rtcSeq = 0;
  rtcUptimeS = 0;
  rtcChannel = 0;
  printBanner();

  Serial.printf("[WIFI] Conectando a \"%s\"...\n", WIFI_SSID);
  if (!connectWiFi()) {
    Serial.println("[WIFI] Aun sin conexion; se sigue reintentando en segundo plano.");
  }
  udp.begin(0);
}

void loop() {
  bool connected = (WiFi.status() == WL_CONNECTED);

  if (connected && !wasConnected) {
    digitalWrite(LED_BUILTIN, HIGH);   // LED encendido = WiFi conectado
    printConnected();
  } else if (!connected && wasConnected) {
    digitalWrite(LED_BUILTIN, LOW);
    Serial.println("[WIFI] Conexion perdida. Reintentando...");
  }
  wasConnected = connected;

  if (connected && (firstSend || millis() - lastSend >= SEND_PERIOD_S * 1000UL)) {
    firstSend = false;
    lastSend  = millis();
    sendReading(readSensors());
  }

  delay(20);
}
#endif
