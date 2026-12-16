/*
 * esp8266_wifi_udp.ino
 * ESP8266 (NodeMCU 1.0, ESP-12E) -> Jetson Orin Nano por WiFi (UDP).
 * Version para ESP8266 de esp32/esp32_wifi_udp.
 *
 * Cada SEND_PERIOD_S lee los sensores y manda una linea JSON a JETSON_HOST:JETSON_PORT:
 *
 *      {"id":"esp8266-01","temp":24.0,"hum":55.0,"soil":43.5,"soil_mv":1950,"light":62.3,"light_mv":1930,"rssi":-52,"uptime":600,"seq":2}
 *
 *  - temp / hum = temperatura (C) y humedad del aire (%) del DHT11 en D2 (GPIO 4).
 *    Si el DHT11 no responde se mandan como null.
 *  - soil = humedad de suelo en % (sensor capacitivo en A0), alimentado desde
 *    SOIL_PWR_PIN solo mientras se mide.
 *  - light = nivel de luz en % (fotorresistencia en divisor de voltaje, tambien en A0).
 *    0 % = oscuro, 100 % = mucha luz.
 *
 * DIFERENCIAS CON EL ESP32
 *  - El ESP8266 tiene UN solo ADC (A0). Suelo y luz comparten A0 y se leen por
 *    turnos: cada sensor se alimenta desde sus propios GPIO solo mientras se mide,
 *    y el otro queda desconectado (alta impedancia) para no cargar la linea.
 *  - A0 del chip mide 0-1.0 V; la NodeMCU trae un divisor 220k/100k, asi que en
 *    el pin A0 de la placa el rango es ~0-3.2 V (ADC_FULL_SCALE_MV). Resolucion
 *    de 10 bits: ~3 mV por paso. Hay que recalibrar (SENSOR_TEST_MODE 1).
 *  - Deep sleep: hay que unir D0 (GPIO 16) con RST con un cable, si no la placa
 *    nunca despierta. Quitar el cable para subir el sketch si da problemas.
 *  - seq / uptime / canal / BSSID se guardan en la memoria RTC de usuario
 *    (ESP.rtcUserMemory*) con un CRC, en vez de RTC_DATA_ATTR.
 *  - El LED integrado (D4 / GPIO 2) se enciende con LOW.
 *
 * CABLEADO (NodeMCU)
 *   DHT11      DATA -> D2 (GPIO 4), VCC -> 3V3, GND -> GND (pull-up 10k si el modulo no la trae)
 *   Suelo      AOUT -> A0, VCC -> D5 (GPIO 14), GND -> GND
 *   LDR        D6 (GPIO 12) -- LDR -- A0 -- R 10k -- D7 (GPIO 13)
 *              (los dos extremos del divisor van a GPIO para poder "desconectarlo")
 *   Deep sleep D0 (GPIO 16) -> RST   (solo con LOW_POWER_MODE 1)
 *
 * LOW_POWER_MODE (macro abajo):
 *   1 = bajo consumo: despierta -> lee (radio apagado) -> conecta WiFi -> manda -> deep sleep.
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
 * Placa: "NodeMCU 1.0 (ESP-12E Module)" (core esp8266 3.x). Monitor serie a 115200.
 * Librerias: "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor".
 */

#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <DHT.h>
#include "secrets.h"

// ---------------- Parametros ----------------
#define SENSOR_TEST_MODE 0                // 1 = solo imprime lecturas por serie, sin WiFi ni envio
#define TEST_PERIOD_MS   2000UL           // periodo de lectura en SENSOR_TEST_MODE
#define LOW_POWER_MODE   0                // 1 = deep sleep entre envios (requiere D0 -> RST)

#define DEVICE_ID        "esp32-01"
#define JETSON_HOST      "192.168.100.84" // IP de la Jetson en la red WiFi, o su hostname (se busca <host>.local)
#define JETSON_PORT      5005
#define SEND_PERIOD_S    300UL            // 5 minutos entre envios (en ambos modos)
#define WIFI_TIMEOUT_MS  10000UL

// ADC: mV en el pin A0 de la placa cuando analogRead() da 1023.
// NodeMCU / Wemos D1 mini (divisor 220k/100k) = 3200. Modulo ESP-12 sin divisor = 1000.
#define ADC_FULL_SCALE_MV 3200

// Sensor capacitivo de humedad de suelo en A0.
// Calibracion: SOIL_DRY_MV = lectura al aire (seco), SOIL_WET_MV = sumergido en agua.
// (Valores del ESP32; recalibrar con SENSOR_TEST_MODE 1.)
#define SOIL_DRY_MV      2834
#define SOIL_WET_MV      1528
#define SOIL_SAMPLES     16
// VCC del sensor de suelo conectado a este GPIO: se enciende solo para medir.
// Aqui es obligatorio (comparte A0 con la LDR): sin alimentacion el sensor queda "fuera".
#define SOIL_PWR_PIN     14               // D5
#define SOIL_SETTLE_MS   200

// Fotorresistencia (LDR) en A0, en divisor con una resistencia fija:
//   LIGHT_HI_PIN -- LDR -- A0 -- R fija -- LIGHT_LO_PIN
// Para medir: HI = HIGH (3.3 V), LO = LOW (GND). El resto del tiempo los dos en
// INPUT (alta impedancia) para que el divisor no cargue al sensor de suelo.
// Calibracion: LIGHT_DARK_MV = lectura tapando la LDR, LIGHT_BRIGHT_MV = con luz directa.
// Sirve en cualquier sentido del divisor: si con luz baja el voltaje, DARK_MV sera
// mayor que BRIGHT_MV y el calculo se ajusta solo.
#define LIGHT_HI_PIN     12               // D6
#define LIGHT_LO_PIN     13               // D7
#define LIGHT_DARK_MV    100
#define LIGHT_BRIGHT_MV  3000
#define LIGHT_SAMPLES    16
#define LIGHT_SETTLE_MS  50               // deja cargar el filtro RC de la salida del sensor de suelo

// DHT11 (temperatura y humedad del aire)
#define DHT_PIN          4                // D2
#define DHT_TYPE         DHT11

// LED integrado de la NodeMCU (D4 / GPIO 2), activo en LOW.
#define LED_PIN          2
#define LED_ON           LOW
#define LED_OFF          HIGH
// --------------------------------------------

// Estado que debe sobrevivir al deep sleep. Se guarda en la memoria RTC de usuario
// (512 bytes, bloques de 4 bytes) con un CRC para detectar basura tras un arranque en frio.
#define RTC_MAGIC        0x45383236UL     // "E826"

struct RtcData {
  uint32_t magic;
  uint32_t seq;
  uint32_t uptimeS;
  int32_t  channel;
  uint8_t  bssid[6];
  uint8_t  pad[2];
  uint32_t crc;
};

// Debe ir antes de cualquier funcion: Arduino inserta ahi los prototipos automaticos.
struct Reading {
  float    temp;
  float    hum;
  uint32_t soilMv;
  float    soilPct;
  uint32_t lightMv;
  float    lightPct;
};

static RtcData rtc;

WiFiUDP udp;
DHT dht(DHT_PIN, DHT_TYPE);

// ---------------- Memoria RTC ----------------

static uint32_t crc32(const uint8_t *data, size_t len) {
  uint32_t crc = 0xFFFFFFFFUL;
  while (len--) {
    crc ^= *data++;
    for (int i = 0; i < 8; i++) crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1)));
  }
  return ~crc;
}

static void rtcReset() {
  memset(&rtc, 0, sizeof(rtc));
  rtc.magic = RTC_MAGIC;
}

// true si habia datos validos de un ciclo anterior.
static bool rtcLoad() {
  if (ESP.rtcUserMemoryRead(0, (uint32_t *)&rtc, sizeof(rtc)) &&
      rtc.magic == RTC_MAGIC &&
      rtc.crc == crc32((const uint8_t *)&rtc, offsetof(RtcData, crc))) {
    return true;
  }
  rtcReset();
  return false;
}

static void rtcSave() {
  rtc.magic = RTC_MAGIC;
  rtc.crc   = crc32((const uint8_t *)&rtc, offsetof(RtcData, crc));
  ESP.rtcUserMemoryWrite(0, (uint32_t *)&rtc, sizeof(rtc));
}

// ---------------- Sensores ----------------

static uint32_t readA0MilliVolts(int samples) {
  uint32_t sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(A0);
    delay(2);
  }
  return (sum * (uint32_t)ADC_FULL_SCALE_MV) / (1023UL * (uint32_t)samples);
}

static void lightDividerOff() {
  pinMode(LIGHT_HI_PIN, INPUT);
  pinMode(LIGHT_LO_PIN, INPUT);
}

static uint32_t readSoilMilliVolts() {
  lightDividerOff();
  digitalWrite(SOIL_PWR_PIN, HIGH);
  delay(SOIL_SETTLE_MS);
  uint32_t mv = readA0MilliVolts(SOIL_SAMPLES);
  digitalWrite(SOIL_PWR_PIN, LOW);
  return mv;
}

// 0 % = seco (SOIL_DRY_MV), 100 % = agua (SOIL_WET_MV). Mas humedad -> menos voltaje.
static float soilPercent(uint32_t mv) {
  float pct = 100.0f * (float)(SOIL_DRY_MV - (int32_t)mv) / (float)(SOIL_DRY_MV - SOIL_WET_MV);
  if (pct < 0.0f)   pct = 0.0f;
  if (pct > 100.0f) pct = 100.0f;
  return pct;
}

static uint32_t readLightMilliVolts() {
  digitalWrite(SOIL_PWR_PIN, LOW);
  digitalWrite(LIGHT_HI_PIN, HIGH);
  digitalWrite(LIGHT_LO_PIN, LOW);
  pinMode(LIGHT_HI_PIN, OUTPUT);
  pinMode(LIGHT_LO_PIN, OUTPUT);
  delay(LIGHT_SETTLE_MS);
  uint32_t mv = readA0MilliVolts(LIGHT_SAMPLES);
  lightDividerOff();
  return mv;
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
  Serial.println("[DHT] Sin lectura del DHT11 (revisa el cable de DATA en D2 / GPIO 4)");
}

static Reading readSensors() {
  Reading r;
  r.soilMv   = readSoilMilliVolts();
  r.soilPct  = soilPercent(r.soilMv);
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
  WiFi.persistent(false);          // no escribir credenciales en flash en cada ciclo
  WiFi.mode(WIFI_STA);
  WiFi.hostname(DEVICE_ID);
  WiFi.setAutoReconnect(true);

  bool fast = (rtc.channel > 0);
  if (fast) WiFi.begin(WIFI_SSID, WIFI_PASSWORD, rtc.channel, rtc.bssid);
  else      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    // Si la conexion rapida no funciona en 4 s (el router cambio de canal), escanear normal.
    if (fast && millis() - start > 4000) {
      Serial.println("[WIFI] Conexion rapida fallo, escaneando...");
      fast = false;
      rtc.channel = 0;
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
    if (millis() - start > WIFI_TIMEOUT_MS) {
      rtc.channel = 0;
      return false;
    }
    delay(20);
  }

  rtc.channel = WiFi.channel();
  memcpy(rtc.bssid, WiFi.BSSID(), 6);
  return true;
}

static void printConnected() {
  Serial.printf("[WIFI] Conectado a \"%s\"  IP %s  canal %d  RSSI %d dBm\n",
                WIFI_SSID, WiFi.localIP().toString().c_str(),
                (int)WiFi.channel(), (int)WiFi.RSSI());
}

// IP literal, o hostname: si no trae punto se busca "<host>.local" por mDNS
// (el lwIP del core ESP8266 resuelve .local directamente con hostByName).
static bool resolveJetson(IPAddress &ip) {
  if (ip.fromString(JETSON_HOST)) return true;
  String name = JETSON_HOST;
  if (name.indexOf('.') < 0) name += ".local";
  if (WiFi.hostByName(name.c_str(), ip, 2000) != 1 || !ip.isSet()) {
    Serial.printf("[DNS] No se encontro '%s'\n", name.c_str());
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
                     (int)WiFi.RSSI(), (unsigned long)(rtc.uptimeS + millis() / 1000UL),
                     (unsigned long)rtc.seq);

  bool ok = udp.beginPacket(jetsonIp, JETSON_PORT) &&
            udp.write((const uint8_t *)payload, len) == (size_t)len &&
            udp.endPacket();
  if (ok) {
    Serial.printf("[UDP] -> %s:%d  %s\n", jetsonIp.toString().c_str(), JETSON_PORT, payload);
    rtc.seq++;
  } else {
    Serial.println("[UDP] Error al enviar el datagrama");
  }
  return ok;
}

// ---------------- Comun ----------------

static void initHardware() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LED_OFF);
  pinMode(SOIL_PWR_PIN, OUTPUT);
  digitalWrite(SOIL_PWR_PIN, LOW);
  lightDividerOff();
  dht.begin();
}

// Apaga el radio (menos consumo y lecturas del ADC mas limpias).
static void radioOff() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_OFF);
  WiFi.forceSleepBegin();
  delay(1);
}

static void printBanner() {
  Serial.println();
  Serial.println("************************************************");
  Serial.println(" ESP8266 -> Jetson : telemetria por WiFi/UDP");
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
  radioOff();
  Serial.println();
  Serial.println("************************************************");
  Serial.println(" PRUEBA DE SENSORES (sin WiFi, no se envia nada)");
  Serial.println("************************************************");
  Serial.printf("[TEST] Lectura cada %lu ms. Pon SENSOR_TEST_MODE 0 para operar normal.\n",
                TEST_PERIOD_MS);
}

// Diagnostico de cableado:
//  - A0 sin nada encendido (deberia estar cerca de 0 mV).
//  - Divisor de la LDR al reves (D6 = GND, D7 = 3.3 V). Normal + invertido ~= 3200 mV
//    si el divisor esta completo. Si los dos dan ~0 mV, el nodo LDR/10k no llega a A0.
//  - Nivel en reposo de DATA del DHT11 (con pull-up debe ser 1; 0 = DATA en corto a GND
//    o pines del modulo cruzados).
static void printDiagnostics() {
  digitalWrite(SOIL_PWR_PIN, LOW);
  lightDividerOff();
  delay(LIGHT_SETTLE_MS);
  uint32_t baseMv = readA0MilliVolts(LIGHT_SAMPLES);

  digitalWrite(LIGHT_HI_PIN, LOW);
  digitalWrite(LIGHT_LO_PIN, HIGH);
  pinMode(LIGHT_HI_PIN, OUTPUT);
  pinMode(LIGHT_LO_PIN, OUTPUT);
  delay(LIGHT_SETTLE_MS);
  uint32_t invMv = readA0MilliVolts(LIGHT_SAMPLES);
  lightDividerOff();

  Serial.printf("[DIAG] A0 todo apagado %4lu mV | luz invertida %4lu mV | DHT DATA en reposo = %d\n",
                (unsigned long)baseMv, (unsigned long)invMv, digitalRead(DHT_PIN));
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

  printDiagnostics();

  digitalWrite(LED_PIN, !digitalRead(LED_PIN));  // parpadeo = sigue leyendo

  unsigned long elapsed = millis() - start;
  if (elapsed < TEST_PERIOD_MS) delay(TEST_PERIOD_MS - elapsed);
}

#elif LOW_POWER_MODE
// =====================================================================
//  Modo bajo consumo: todo ocurre en setup() y luego deep sleep.
//  IMPORTANTE: D0 (GPIO 16) unido a RST para que el timer la despierte.
// =====================================================================

static void goToSleep() {
  digitalWrite(LED_PIN, LED_OFF);
  digitalWrite(SOIL_PWR_PIN, LOW);
  lightDividerOff();

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);

  // Restar el tiempo que estuvo despierta para mantener el periodo.
  uint64_t awakeUs  = (uint64_t)millis() * 1000ULL;
  uint64_t periodUs = (uint64_t)SEND_PERIOD_S * 1000000ULL;
  uint64_t sleepUs  = (awakeUs < periodUs) ? (periodUs - awakeUs) : 1000000ULL;
  if (sleepUs > ESP.deepSleepMax()) sleepUs = ESP.deepSleepMax();  // ~3.5 h maximo

  rtc.uptimeS += SEND_PERIOD_S;
  rtcSave();

  Serial.printf("[SLEEP] Despierta %lu ms. Durmiendo %lu s...\n",
                (unsigned long)millis(), (unsigned long)(sleepUs / 1000000ULL));
  Serial.flush();

  ESP.deepSleep(sleepUs, WAKE_RF_DEFAULT);
  // No regresa: al despertar el ESP8266 se reinicia y entra otra vez a setup().
}

void setup() {
  initHardware();

  // Radio apagado mientras se leen los sensores (se queda el menor tiempo encendido).
  radioOff();

  // Al despertar del deep sleep la memoria RTC conserva los datos; tras conectar la
  // energia viene vacia (CRC invalido) y los contadores empiezan en 0.
  // Nota: pulsar RST mientras duerme cuenta como "despertar" y conserva los contadores.
  bool wokeFromSleep = (ESP.getResetInfoPtr()->reason == REASON_DEEP_SLEEP_AWAKE);
  if (!(wokeFromSleep && rtcLoad())) {
    rtcReset();
    printBanner();
  }

  Reading r = readSensors();

  WiFi.forceSleepWake();
  delay(1);
  if (!connectWiFi()) {
    Serial.printf("[WIFI] No se pudo conectar a \"%s\". Se reintenta en el siguiente ciclo.\n", WIFI_SSID);
    goToSleep();
  }
  digitalWrite(LED_PIN, LED_ON);     // LED encendido = WiFi conectado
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
  rtcReset();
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
    digitalWrite(LED_PIN, LED_ON);   // LED encendido = WiFi conectado
    printConnected();
  } else if (!connected && wasConnected) {
    digitalWrite(LED_PIN, LED_OFF);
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
