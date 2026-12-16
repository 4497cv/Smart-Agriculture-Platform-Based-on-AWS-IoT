# Plataforma de Agricultura Inteligente basada en AWS IoT

Gateway IoT con **NVIDIA Jetson Orin Nano**, **AWS IoT Greengrass** y servicios serverless de AWS.
Dos nodos sensores miden temperatura, humedad relativa, humedad del suelo y nivel de luz. Sus
lecturas se guardan en **DynamoDB** y se muestran en un panel de **QuickSight**. Cuando las
condiciones de la planta salen de rango, **CloudWatch** y **SNS** avisan por correo.

> Proyecto final de *Aplicaciones y Servicios en la Nube (Cloud Architecture)*, Maestría en Sistemas
> Computacionales, ITESO, diciembre de 2026.
> El reporte completo está en [`docs/Proyecto_ASN_Cesar_Villarreal.pdf`](docs/Proyecto_ASN_Cesar_Villarreal.pdf)
> y la presentación en [`docs/`](docs/).

![Arquitectura del Gateway IoT](docs/img/arquitectura.png)

---

## Contenido

- [Cómo funciona](#cómo-funciona)
- [Hardware](#hardware)
- [Gateway con AWS IoT Greengrass](#gateway-con-aws-iot-greengrass)
- [Servicios en la nube](#servicios-en-la-nube)
- [Resultados](#resultados)
- [Costos](#costos)
- [Problemas y soluciones](#problemas-y-soluciones)
- [Estructura del repositorio](#estructura-del-repositorio)
- [Cómo usar el firmware](#cómo-usar-el-firmware)
- [Conclusiones y trabajo futuro](#conclusiones-y-trabajo-futuro)

---

## Cómo funciona

La arquitectura sigue una **topología de gateway IoT**: los dispositivos solo mandan un mensaje
sencillo dentro de la red local, y la Jetson es la única que necesita certificados y conexión a
internet.

```
Sensores ──UDP/JSON──▶ Jetson (Greengrass) ──MQTT/TLS──▶ IoT Core ──▶ DynamoDB ──▶ Athena ──▶ QuickSight
                                                            │
                                                            └──▶ CloudWatch Logs ──▶ Métricas ──▶ Alarmas ──▶ SNS (correo)
```

1. **Dispositivos.** El nodo `esp32-01` (WiFi) y la FRDM-K64F `k64f-01` (Ethernet directo) envían
   cada lectura como un datagrama UDP con JSON al puerto `5005` de la Jetson.
2. **Gateway.** En la Jetson corre el núcleo de AWS IoT Greengrass v2 con el componente
   `com.example.JetsonGateway`. Este componente recibe los datagramas y los publica por MQTT (QoS 1)
   en el tópico `jetson_gateway/telemetry`. Si se cae internet, Greengrass guarda los mensajes y los
   envía cuando vuelve la conexión.
3. **Ingesta.** La regla de IoT `JetsonToDynamoDB` escribe cada lectura en la tabla
   `jetson_gateway_telemetry` y también la manda a CloudWatch Logs.
4. **Monitoreo y alertas.** Unos filtros de métrica convierten los logs en métricas por dispositivo.
   Las alarmas de CloudWatch publican en SNS cuando el suelo baja de **40 %** o la temperatura pasa
   de **35 °C**.
5. **Panel del cliente.** QuickSight no se conecta directo a DynamoDB, así que la ruta usa Athena,
   el conector de Lambda, el catálogo de Glue y un bucket de S3.

Todos los servicios están en la región **us-east-1**.

---

## Hardware

<p align="center">
  <img src="docs/img/nodo-esp8266-sensores.jpeg" width="48%" alt="Nodo esp32-01 con NodeMCU ESP8266, DHT11, sensor de suelo y fotorresistencia">
  <img src="docs/img/hardware-jetson-k64f.jpeg" width="36%" alt="Jetson Orin Nano conectada por Ethernet a la FRDM-K64F">
</p>
<p align="center"><em>Izquierda: nodo <code>esp32-01</code> (NodeMCU ESP8266 con sus sensores). Derecha: Jetson Orin Nano conectada por Ethernet a la FRDM-K64F.</em></p>

| Nodo | Placa | Conexión | Variables | Periodo |
|---|---|---|---|---|
| `esp32-01` | NodeMCU ESP8266 (ESP-12E). Antes era un ESP32 y conservó el ID | WiFi, red `192.168.100.0/24` | Temperatura y humedad (DHT11), humedad del suelo (sensor capacitivo), luz (LDR), RSSI | 5 min |
| `k64f-01` | NXP FRDM-K64F (FreeRTOS + lwIP) | Ethernet directo a la Jetson, red `10.42.0.0/24` (DHCP) | Temperatura (FXOS8700CQ de la placa) | 20 min |
| Gateway | NVIDIA Jetson Orin Nano | WiFi y Ethernet, internet hacia AWS | — | — |

### Cableado del nodo ESP8266

El ESP8266 tiene **una sola entrada analógica (A0)**. Por eso el sensor de suelo y la fotorresistencia
se alimentan desde sus propios GPIO y se leen por turnos. Mientras se mide uno, el otro queda
desconectado.

| Sensor | Conexión |
|---|---|
| DHT11 | DATA → D2 (GPIO 4), VCC → 3V3, GND → GND |
| Humedad del suelo | AOUT → A0, VCC → D5 (GPIO 14), GND → GND |
| Fotorresistencia | D6 (GPIO 12) — LDR — **A0** — R 10 kΩ — D7 (GPIO 13) |
| Deep sleep (opcional) | D0 (GPIO 16) → RST |

Hay un diagrama interactivo en [`docs/diagrama_conexiones.html`](docs/diagrama_conexiones.html) y el
pinout de la NodeMCU en [`docs/img/esp8266-nodemcu-pinout.webp`](docs/img/esp8266-nodemcu-pinout.webp).

### Formato de los mensajes

Cada datagrama UDP es una línea JSON:

```json
{"id":"esp32-01","temp":24.0,"hum":55.0,"soil":43.5,"soil_mv":1950,"light":62.3,"light_mv":1930,"rssi":-52,"uptime":600,"seq":2}
{"id":"k64f-01","temp":23.04,"uptime":120,"seq":24}
```

- `soil` y `light` van en porcentaje. Se calculan con una calibración en seco y en agua, y a oscuras
  y con luz directa. También se mandan los milivoltios (`soil_mv` y `light_mv`), así se puede volver
  a calibrar sin perder lecturas.
- `seq` sube en cada envío. Un hueco indica un paquete perdido y, si vuelve a 0, el nodo se reinició.
- Si un sensor falla, su campo va como `null`.

---

## Gateway con AWS IoT Greengrass

La Jetson está registrada en IoT Core como el objeto `Jetson_Gateway`, con su certificado X.509.
Sobre el núcleo de Greengrass v2 (2.18.4) se desplegó el componente `com.example.JetsonGateway`, que
ejecuta `gateway.py`. El programa hace lo siguiente:

- Escucha UDP en `0.0.0.0:5005`, es decir, en todas las interfaces. Así recibe a la K64F por el
  cable y al ESP por WiFi.
- Le agrega a cada mensaje la IP de origen (`source`) y la hora de recepción (`received_at`).
- Lo publica con el cliente IPC de Greengrass en `jetson_gateway/telemetry` con QoS 1. El núcleo
  maneja la conexión MQTT y el certificado.
- Si el mensaje no es un JSON válido, lo publica de todas formas en un campo `raw`.

El permiso de IPC del componente solo le deja publicar en ese tópico.

<p align="center">
  <img src="docs/img/gateway-py-code.jpeg" width="49%" alt="Código de gateway.py">
  <img src="docs/img/gateway-telemetry-log.jpeg" width="49%" alt="Log del componente con los mensajes publicados">
</p>
<p align="center"><em>Izquierda: <code>gateway.py</code>. Derecha: log del componente con lecturas del ESP y de la K64F.</em></p>

---

## Servicios en la nube

| Servicio | Recurso | Para qué se usa |
|---|---|---|
| AWS IoT Core | Objeto `Jetson_Gateway`, tópico `jetson_gateway/telemetry` | Recibe por MQTT lo que publica la Jetson |
| Regla de IoT | `JetsonToDynamoDB` (rol `IoTRuleJetsonDynamoDB`) | Escribe en DynamoDB y en CloudWatch Logs |
| DynamoDB | Tabla `jetson_gateway_telemetry` (bajo demanda) | Partición `device`, ordenación `ts` (ms), TTL de 90 días con `expires_at` |
| CloudWatch Logs | `/jetson-gateway/telemetry` (retención de 30 días) | Fuente de las métricas |
| CloudWatch | Namespace `JetsonGateway`, panel `JetsonGateway` | Métricas Temperature, Humidity, Soil Moisture, Light y RSSI por dispositivo |
| CloudWatch Alarms | 3 alarmas | `esp32-01-suelo-bajo` (< 40 %), `esp32-01-temp-alta` y `k64f-01-temp-alta` (> 35 °C) |
| Amazon SNS | Tema `jetson-condition-alerts` | Correo al usuario cuando una alarma cambia a ALARM |
| Athena + Lambda | Catálogo `dynamo` (conector oficial de DynamoDB) | Consultas SQL sobre la tabla, leída en vivo |
| AWS Glue | Base `jetson`, tabla `jetson_gateway_telemetry` | Esquema de 14 columnas. Hace falta porque cada nodo manda campos distintos |
| Amazon S3 | Bucket `jetson-athena-…` | Resultados de Athena y *spill* del conector |
| QuickSight | Origen `jetson-athena`, dataset `telemetria` (SPICE) | Panel del cliente |

**Regla de IoT.** Toma el `id` del mensaje como dispositivo, agrega la marca de tiempo y calcula la
expiración a 90 días:

```sql
SELECT *,
       CASE isUndefined(id) WHEN true THEN 'k64f' ELSE id END AS device,
       timestamp() AS ts,
       floor(timestamp()/1000) + 7776000 AS expires_at
FROM 'jetson_gateway/telemetry'
```

**Alarmas.** Cada alarma promedia la métrica cada 5 minutos y se activa cuando los **3 últimos
promedios** rompen el umbral, o sea, tras 15 minutos seguidos. Así una sola lectura fuera de rango
no manda correo. Si falta un dato, la alarma no se dispara. Los límites se cambian desde la consola
de CloudWatch, sin tocar código.

**Dataset de QuickSight.** Es una consulta SQL personalizada sobre el catálogo completo
`"dynamo"."jetson"."jetson_gateway_telemetry"`, que convierte `ts` en fecha y filtra los últimos
30 días. El dataset se importa a SPICE.

---

## Resultados

Se dejaron los dos nodos enviando datos y se comprobó el recorrido completo, desde el sensor hasta el
panel del cliente.

| Métrica | Valor |
|---|---|
| Registros en DynamoDB (consulta de Athena de 30 días) | 307 en 4.94 s, 15.81 KB analizados |
| Mensajes al mes | 10,800 |
| `esp32-01`: temperatura / humedad relativa / suelo | 15.7–42 °C / ~19–91 % / ~19–100 % |
| `esp32-01`: luz / RSSI | ~64 % / ~−70 dBm |
| `k64f-01`: temperatura | 24.96–26.88 °C |

**Registros en DynamoDB.** El contador `seq` sube de uno en uno, sin saltos.

![Registros del ESP en DynamoDB](docs/img/dynamodb-registros.png)

**Panel de CloudWatch.** El 1 de diciembre la temperatura sube de ~17 °C a más de 40 °C y la humedad
relativa baja de ~70 % a ~20 %.

![Panel JetsonGateway en CloudWatch](docs/img/cloudwatch-panel.png)

**Panel del cliente en QuickSight.** Muestra temperatura, humedad del suelo, humedad relativa y
mediana del RSSI durante un día.

![Panel de QuickSight del ESP32-01](docs/img/quicksight-panel.png)

**Alerta comprobada.** El sensor de suelo marcó 18.8, 18.7 y 18.7 %, abajo del umbral de 40 %. La
alarma `JetsonGateway-esp32-01-suelo-bajo` pasó a ALARM y SNS mandó el correo el 2 de diciembre a las
21:27. Mientras la condición siguió igual, no llegaron correos repetidos.

---

## Costos

Escenario: el sistema funciona 30 días seguidos en us-east-1, con 10,800 mensajes al mes, 3 alarmas,
un refresco diario del dataset y 30 consultas manuales en Athena. QuickSight tiene 1 autor y 1 lector.

| Servicio | Mensual (USD) | Anual (USD) |
|---|---:|---:|
| QuickSight (autor + lector) | 27.00 | 324.00 |
| CloudWatch (panel, métricas y alarmas) | 5.10 | 61.20 |
| IoT Core + Greengrass | 0.17 | 2.04 |
| DynamoDB (escritura + lectura) | 0.02 | 0.24 |
| Athena + Lambda + S3 + Glue | 0.04 | 0.48 |
| SNS + CloudWatch Logs | 0.00 | 0.00 |
| **Total** | **32.33** | **387.96** |

- **QuickSight representa el 84 % del costo**, porque cobra por usuario y no por volumen de datos.
  Sin él, la plataforma cuesta unos **USD 5.33 al mes**, y casi todo eso es CloudWatch.
- Lo que más crece con más nodos son las métricas de CloudWatch: cada nodo tipo ESP suma unos
  USD 1.50 al mes. Con 20 nodos serían unos USD 30 al mes, mientras IoT Core y DynamoDB seguirían
  abajo de USD 1. A esa escala conviene dejar el historial solo en QuickSight.
- Se descartó Ubidots, que costaba unos USD 100 al mes para este volumen.

El desglose completo por recurso está en el reporte (Tabla 1).

---

## Problemas y soluciones

| Área | Problema | Solución |
|---|---|---|
| Greengrass | Se borraron los recursos en IoT Core y la Jetson seguía con un certificado inválido | Recrear el objeto `Jetson_Gateway`, el certificado y el núcleo desde la app de administración |
| Gateway | El ESP enviaba a la IP WiFi de la Jetson y el gateway solo escuchaba en `10.42.0.1` | Escuchar en `0.0.0.0` (todas las interfaces) |
| Regla de IoT | Solo guardaba la temperatura y marcaba todo como `k64f` | SQL con todos los campos y `device` tomado de `id` |
| Nodo | El ESP8266 tiene una sola entrada analógica para suelo y luz | Alimentar cada sensor por GPIO por turnos y recalibrar |
| Athena | El catálogo `dynamo` quedó con un ARN de Lambda sin número de cuenta | Actualizar el catálogo con el ARN real |
| Athena | `COLUMN_NOT_FOUND`, porque la K64F solo manda temperatura | Esquema en Glue (base `jetson`) y política `GlueReadJetson` para el conector |
| QuickSight | `HIVE_UNKNOWN_ERROR`, porque usaba `AwsDataCatalog` | SQL personalizada sobre `"dynamo"` y política `AthenaDynamoConnector` |
| Alertas | La Lambda y el tema de SNS planeados nunca se crearon y la CLI no tenía permisos | Cambiar a alarmas de CloudWatch con una política mínima |

**Lección principal:** la mayoría de las fallas en AWS no estaban en el código, sino en permisos de
IAM que faltaban.

---

## Estructura del repositorio

```
docs/
  Proyecto_ASN_Cesar_Villarreal.pdf       Reporte completo
  Plataforma de Agricultura ... .pptx     Presentación
  diagrama_conexiones.html                Diagrama de conexiones del nodo ESP8266
  img/                                    Imágenes usadas en este README
firmware/
  esp8266/esp8266_wifi_udp/   Nodo esp32-01 (versión final, NodeMCU ESP8266)
  esp32/esp32_wifi_udp/       Versión original del nodo para ESP32
  k64f/                       FRDM-K64F: temperatura del FXOS8700 por UDP (ver su README y BITACORA)
  tools/esp32_prueba/         Prueba de flasheo y escaneo WiFi del ESP32
  tools/esp01_serial/         Prueba de comunicación serial del ESP-01 (PlatformIO)
```

---

## Cómo usar el firmware

### Nodo ESP8266 / ESP32 (Arduino IDE)

1. Instala las librerías **DHT sensor library** y **Adafruit Unified Sensor** (de Adafruit).
2. Copia `secrets.example.h` como `secrets.h` en la carpeta del sketch y pon tu SSID y contraseña.
   `secrets.h` está en `.gitignore` y no se sube al repositorio.
3. En el `.ino`, ajusta `JETSON_HOST` (la IP WiFi de la Jetson o su hostname), `DEVICE_ID` y
   `SEND_PERIOD_S`.
4. Placa: **NodeMCU 1.0 (ESP-12E Module)** o **ESP32 Dev Module**. Monitor serie a 115200.
5. Para calibrar los sensores, pon `SENSOR_TEST_MODE 1`. En ese modo el nodo solo imprime las
   lecturas, sin WiFi.
   Con `LOW_POWER_MODE 1` usa deep sleep entre envíos y, en el ESP8266, hay que unir D0 con RST.

### FRDM-K64F (MCUXpresso)

Las instrucciones de compilación, flasheo y depuración están en [`firmware/k64f/README.md`](firmware/k64f/README.md),
y el historial de pruebas en [`firmware/k64f/BITACORA.md`](firmware/k64f/BITACORA.md).

---

## Conclusiones y trabajo futuro

- Una arquitectura de gateway IoT permite conectar dispositivos sencillos a la nube sin que cada uno
  maneje certificados ni conexión a internet.
- Las reglas de IoT, DynamoDB y CloudWatch automatizan todo el flujo sin servidores propios, por unos
  USD 32 al mes. Con un servidor propio habría que pagar equipo, energía y mantenimiento para procesar
  unos 15 mensajes por hora.
- Ir de DynamoDB a QuickSight requiere Athena, Lambda, Glue y S3.

**Trabajo futuro:** agregar más sensores, reemplazar UDP por un envío con autenticación, usar
LoRa entre los nodos y el gateway y red celular hacia AWS, y llevar el sistema a un invernadero real.

---

**Autor:** César Villarreal Hernández · ITESO, Departamento de Electrónica, Sistemas e Informática (DESI)
· Profesor: Mtro. Rodolfo Luthe Ríos
