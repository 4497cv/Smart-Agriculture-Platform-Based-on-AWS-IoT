# Smart-Agriculture-Platform-Based-on-AWS-IoT
Smart agriculture IoT platform with AWS IoT Greengrass, DynamoDB, CloudWatch alerts, and QuickSight dashboards.

## Estructura del repositorio

```
docs/                     Reporte (PDF), presentación, diagrama de conexiones e imágenes
firmware/
  esp8266/esp8266_wifi_udp/   Nodo ESP8266 (NodeMCU): sensores → UDP al gateway
  esp32/esp32_wifi_udp/       Nodo ESP32: sensores → UDP al gateway
  esp01_serial/               ESP-01 (PlatformIO)
  k64f/                       FRDM-K64F (FreeRTOS + lwIP): temperatura → UDP por Ethernet
  tools/esp32_prueba/         Sketch de prueba para validar el flasheo de la ESP32
```

## Credenciales WiFi

Los sketches de ESP32/ESP8266 leen la red desde `secrets.h`, que **no** se sube al repo.
Copia `secrets.example.h` como `secrets.h` en la misma carpeta y pon tu SSID y contraseña.
