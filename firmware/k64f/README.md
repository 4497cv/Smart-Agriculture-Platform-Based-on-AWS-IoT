# K64F → Jetson: temperatura por UDP

Firmware para FRDM-K64F (MCUXpresso SDK 2.11, FreeRTOS + lwIP) que lee la
temperatura del FXOS8700CQ de la placa y la envía cada 20 min por UDP a
`10.42.0.1:5005` (componente Greengrass del Jetson → tópico `k64f/telemetry`).

Mensaje (una línea por datagrama):

```json
{"id":"k64f-01","temp":23.04,"uptime":120,"seq":24}
```

`temp` es `null` si falla el sensor. `seq` sube en cada envío exitoso: si hay
huecos se perdieron paquetes, y si vuelve a 0 la placa se reinició.

## Archivos

| Archivo | Va en el proyecto importado | Qué hace |
|---|---|---|
| `source/main_enet.c` | `source/` del proyecto `frdmk64f_aws_greengrass_discovery_enet` (ya copiado; original en `backup_greengrass/`) | lwIP + DHCP, monitor de cable, envío UDP |
| `source/fxos_temp.c/.h` | `source/` | Driver mínimo del FXOS8700 (temperatura) |
| `drivers/fsl_i2c.c/.h` | `drivers/` | Driver I2C del SDK 2.11 (el ejemplo no lo trae) |

Parámetros al inicio de `main_enet.c`: `GATEWAY_IP`, `GATEWAY_PORT`,
`DEVICE_ID`, `SEND_PERIOD_MS` (20 min), `SEND_RETRY_MS` (5 s).
Si al tocar el envío no hay IP, queda pendiente y sale en cuanto haya IP. Calibración del sensor: `FXOS_TEMP_OFFSET_CENTI`
en `fxos_temp.h` (el offset del FXOS no viene calibrado de fábrica).

## Compilar y flashear (MCUXpresso IDE)

1. Los archivos ya están copiados en el proyecto
   `workspace/frdmk64f_aws_greengrass_discovery_enet/` (`source/` y `drivers/`).
2. Clic derecho en el proyecto → **Refresh**.
3. (Recomendado) Timeout en el I2C para que nunca se cuelgue:
   *Project → Properties → C/C++ Build → Settings → MCU C Compiler →
   Preprocessor → Defined symbols* → agrega `I2C_RETRY_TIMES=20000U`.
4. **Build** (martillo).
5. Conecta el USB de OpenSDA (J-Link, COM3) → **Debug** (o *GUI Flash Tool*).
   Después de flashear puedes cerrar el debug y presionar RESET.
6. Terminal serie: COM3, 115200 8N1.

Salida esperada:

```
************************************************
 K64F -> Jetson : temperatura por UDP
************************************************
[FXOS] FXOS8700 listo en direccion 0x1D
[APP] Destino UDP 10.42.0.1:5005, periodo 5000 ms
[NET] IP obtenida por DHCP: 10.42.0.198
      Mascara: 255.255.255.0  Gateway: 10.42.0.1
[UDP] -> 10.42.0.1:5005  {"id":"k64f-01","temp":27.84,"uptime":5,"seq":0}
```

Si desconectas el cable:

```
[NET] Cable desconectado. Pausando envios.
[APP] temp=27.84  (no enviado: sin cable)
[NET] Cable conectado (100M, full duplex). Pidiendo DHCP...
[NET] IP obtenida por DHCP: 10.42.0.198
```

## Verificar en el Jetson (sin la nube)

```bash
# Ver los datagramas en el cable (con contenido ASCII):
sudo tcpdump -i enP8p1s0 -n -A udp port 5005

# Ver la IP que entregó el DHCP de NetworkManager:
ip neigh show dev enP8p1s0
```

Si `tcpdump` muestra los paquetes pero no llegan a IoT Core, revisa el
firewall: `sudo ufw status` → `sudo ufw allow in on enP8p1s0 to any port 5005 proto udp`.

Para escuchar con `nc` hay que detener antes el componente de Greengrass,
porque ocupa el puerto 5005: `nc -u -l 5005`.
