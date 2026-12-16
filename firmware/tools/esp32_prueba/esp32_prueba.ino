/*
 * esp32_prueba.ino
 * Sketch de prueba para verificar que la ESP32 se flashea correctamente.
 *
 *  - Parpadea el LED integrado (GPIO 2 en la mayoria de las DevKit V1).
 *  - Imprime por el puerto serie (115200 baudios) informacion del chip.
 *  - Hace un escaneo de redes WiFi para confirmar que el radio funciona.
 *
 * Placa en Arduino IDE: "ESP32 Dev Module" (paquete esp32 de Espressif).
 */

#include <WiFi.h>

#ifndef LED_BUILTIN
#define LED_BUILTIN 2   // LED azul de la ESP32 DevKit V1
#endif

const unsigned long BLINK_MS = 500;
const unsigned long SCAN_MS  = 10000;

unsigned long lastBlink = 0;
unsigned long lastScan  = 0;
bool ledOn = false;

void printChipInfo() {
  Serial.println();
  Serial.println("===== ESP32 - prueba de flasheo =====");
  Serial.printf("Modelo:        %s (rev %d)\n", ESP.getChipModel(), ESP.getChipRevision());
  Serial.printf("Nucleos:       %d\n", ESP.getChipCores());
  Serial.printf("CPU:           %lu MHz\n", (unsigned long)ESP.getCpuFreqMHz());
  Serial.printf("Flash:         %lu KB\n", (unsigned long)(ESP.getFlashChipSize() / 1024));
  Serial.printf("Heap libre:    %lu bytes\n", (unsigned long)ESP.getFreeHeap());
  Serial.printf("MAC WiFi:      %s\n", WiFi.macAddress().c_str());
  Serial.printf("SDK:           %s\n", ESP.getSdkVersion());
  Serial.println("=====================================");
}

void scanWiFi() {
  Serial.println("\nEscaneando redes WiFi...");
  int n = WiFi.scanNetworks();
  if (n <= 0) {
    Serial.println("No se encontraron redes.");
  } else {
    Serial.printf("%d redes encontradas:\n", n);
    for (int i = 0; i < n; i++) {
      Serial.printf("  %2d) %-32s  %4d dBm  canal %2d  %s\n",
                    i + 1,
                    WiFi.SSID(i).c_str(),
                    WiFi.RSSI(i),
                    WiFi.channel(i),
                    WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "abierta" : "protegida");
    }
  }
  WiFi.scanDelete();
}

void setup() {
  Serial.begin(115200);
  delay(1000);  // tiempo para abrir el monitor serie

  pinMode(LED_BUILTIN, OUTPUT);

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

  printChipInfo();
  scanWiFi();
  lastScan = millis();
}

void loop() {
  unsigned long now = millis();

  if (now - lastBlink >= BLINK_MS) {
    lastBlink = now;
    ledOn = !ledOn;
    digitalWrite(LED_BUILTIN, ledOn ? HIGH : LOW);
  }

  if (now - lastScan >= SCAN_MS) {
    lastScan = now;
    Serial.printf("\nUptime: %lu s | Heap libre: %lu bytes\n",
                  now / 1000, (unsigned long)ESP.getFreeHeap());
    scanWiFi();
  }
}
