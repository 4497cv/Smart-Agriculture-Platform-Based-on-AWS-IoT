#include <Arduino.h>

// ESP-01: transmision serial basica
// - Cada segundo manda un contador por el puerto serial (115200 baud)
// - Todo lo que reciba lo regresa (eco)

unsigned long ultimoEnvio = 0;
unsigned long contador = 0;

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println();
  Serial.println("ESP-01 listo");
}

void loop() {
  // Enviar un dato cada segundo
  if (millis() - ultimoEnvio >= 1000) {
    ultimoEnvio = millis();
    Serial.print("Dato: ");
    Serial.println(contador++);
  }

  // Eco: regresar lo que llegue por serial
  while (Serial.available()) {
    char c = Serial.read();
    Serial.print("Recibido: ");
    Serial.println(c);
  }
}
