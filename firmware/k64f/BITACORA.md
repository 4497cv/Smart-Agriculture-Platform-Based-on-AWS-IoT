# Bitácora: FRDM-K64F → Jetson Orin Nano → AWS IoT Core

Última actualización: 2026-11-30

## Objetivo

La FRDM-K64F lee temperatura y la manda por **UDP** a una Jetson Orin Nano
(gateway) conectada por **cable Ethernet directo**. En la Jetson, un componente
de AWS IoT Greengrass escucha en `10.42.0.1:5005` y publica cada datagrama en
el tópico MQTT `k64f/telemetry` de AWS IoT Core.

```
FXOS8700 --I2C0--> K64F --UDP JSON--> Jetson enP8p1s0 10.42.0.1:5005
                   10.42.0.x (DHCP)     componente Greengrass --MQTT--> IoT Core "k64f/telemetry"
```

## Estado actual

| Parte | Estado |
|---|---|
| Red K64F ↔ Jetson | **Funciona.** La K64F obtuvo `10.42.0.198` por DHCP de la Jetson (visto en COM3). |
| Gateway Jetson (UDP → IoT Core) | **Funciona**, según el usuario: `echo '{"temp": 23.5}' \| nc -u -w1 10.42.0.1 5005` llegó a IoT Core. |
| Firmware UDP | **Escrito e integrado.** Compila sin errores ni advertencias (`gcc -c` con las rutas y símbolos reales del proyecto). |
| Build completo, enlazado y flasheo en el IDE | **Pendiente.** El usuario no ha reportado resultado. |
| Prueba en hardware (COM3 / tcpdump / IoT Core) | **Pendiente.** |

## Configuración de red en la Jetson (hecha)

- La interfaz Ethernet se llama `enP8p1s0` (nombre predecible: en = Ethernet,
  P8 = dominio PCI 8, p1 = bus 1, s0 = slot 0; Realtek por PCIe).
- Modo "shared" de NetworkManager: DHCP, DNS y NAT hacia el Wi-Fi.

```bash
sudo nmcli con add type ethernet ifname enP8p1s0 con-name k64f ipv4.method shared ipv6.method disabled
sudo nmcli con up k64f
ip addr show enP8p1s0      # inet 10.42.0.1/24
ip neigh show dev enP8p1s0 # IP de la K64F
```

## Decisiones tomadas por el usuario

| Tema | Decisión |
|---|---|
| Sensor | **FXOS8700CQ de la placa** (registro TEMP), sin hardware extra |
| Proyecto base | Primero se planeó importar `lwip_dhcp_freertos`; luego el usuario pidió **integrarlo en `frdmk64f_aws_greengrass_discovery_enet`** |
| JSON | `{"id":"k64f-01","temp":27.84,"uptime":120,"seq":24}` |
| Periodo | **20 minutos** (primero era 5 s) |
| Transporte | UDP simple; la K64F **ya no** usa Greengrass discovery, MQTT ni TLS |

## Archivos

Proyecto activo del IDE:
`C:\Users\cvh44\Documents\MCUXpressoIDE_25.6.136\workspace\frdmk64f_aws_greengrass_discovery_enet\`

| Archivo | Cambio |
|---|---|
| `source\main_enet.c` | **Reemplazado** por el firmware UDP |
| `source\fxos_temp.c/.h` | Nuevo: driver mínimo del FXOS8700 |
| `drivers\fsl_i2c.c/.h` | Nuevo: driver I2C del SDK 2.11 (copiado del zip del SDK) |

Carpeta de referencia (esta carpeta):
`...\Proyecto\Electronics\k64f_udp_firmware\`

- `source\` y `drivers\`: copia idéntica de lo integrado
- `backup_greengrass\main_enet.c`: **el `main_enet.c` original del demo de Greengrass** (para revertir, cópialo de vuelta)
- `README.md`: instrucciones de compilación y prueba
- `BITACORA.md`: este archivo

No se modificó ningún otro archivo del proyecto (en particular
`iot_secure_sockets.c` no se tocó; el código de AWS sigue compilándose, pero
nadie lo llama).

## Cómo funciona `main_enet.c`

- `main()`: inicializa la placa, `CRYPTO_InitHardware()` y la tarea de logging, y arranca el scheduler.
- `vApplicationDaemonTaskStartupHook()` (el proyecto tiene `configUSE_DAEMON_TASK_STARTUP_HOOK=1`): crea la tarea `net_init`. Ya **no** llama a `vDevModeKeyProvisioning()` ni a `SYSTEM_Init()`.
- `stack_init()`: `tcpip_init`, `netifapi_netif_add`, set_default, set_up y `netifapi_dhcp_start`. Luego crea `app_task`.
- `app_task()`, que hace un ciclo cada 500 ms (`LINK_POLL_MS`):
  - `link_monitor()`: lee el PHY (KSZ8081) con `PHY_GetLinkStatus`. Si cambia el enlace llama a `netifapi_netif_set_link_up/down`; `link_up` reinicia DHCP. Al reconectar ajusta el MAC con `ENET_SetMII` si cambió la velocidad o el duplex. El port de lwIP del SDK 2.11 **no** rastrea el enlace por sí mismo: arranca la netif con `NETIF_FLAG_LINK_UP` fijo.
  - Imprime la IP cuando se obtiene o se pierde (`dhcp_supplied_address`).
  - **Envío:** cuando vence `nextSend`:
    - sin enlace o sin IP: queda pendiente, se avisa una vez, y se envía en cuanto haya IP;
    - con IP: lee el sensor, arma el JSON con `snprintf` y llama a `lwip_sendto` hacia `10.42.0.1:5005`;
    - si sale bien, el siguiente envío es en `SEND_PERIOD_MS` (20 min); si falla, reintenta en `SEND_RETRY_MS` (5 s) y recrea el socket.
  - El primer envío ocurre en cuanto hay IP después del RESET.
- La temperatura se maneja sin float, en centésimas (`format_centi`), porque el proyecto usa `CR_INTEGER_PRINTF` y `PRINTF_FLOAT_ENABLE=0`.
- `errno` lo provee lwIP (`LWIP_PROVIDE_ERRNO`, definido en `lwip/port/sys_arch.c`). **No** incluir `<errno.h>`: choca con las definiciones de lwIP.

Parámetros al inicio de `main_enet.c`: `GATEWAY_IP`, `GATEWAY_PORT`,
`DEVICE_ID`, `SEND_PERIOD_MS`, `SEND_RETRY_MS`, `LINK_POLL_MS`.

## Sensor FXOS8700CQ (`fxos_temp.c`)

- I2C0: PTE24 = SCL y PTE25 = SDA (ALT5, open drain y pull-up), 100 kHz.
- Busca la dirección en 0x1D, 0x1C, 0x1E y 0x1F, verificando `WHO_AM_I` (0x0D) = 0xC7. En la FRDM-K64F debería ser 0x1D.
- Configuración: `CTRL_REG1`=0x00 (standby), luego `M_CTRL_REG1`=0x1F (modo híbrido; TEMP solo se actualiza con el magnetómetro activo) y `CTRL_REG1`=0x29 (activo, 6.25 Hz).
- `TEMP` (0x51): int8 × 0.96 °C, más `FXOS_TEMP_OFFSET_CENTI`. El offset no está calibrado de fábrica y la lectura sube en pasos de 0.96 °C.
- Si falla la lectura, `temp` se manda como `null` y se reintenta inicializar el sensor en el siguiente envío.

## Pendientes y riesgos conocidos

1. **Build y flasheo en el IDE:** Refresh → Build → Debug → RESET. Ver COM3.
2. **Opcional, recomendado:** agregar el símbolo `I2C_RETRY_TIMES=20000U` (Properties → C/C++ Build → Settings → MCU C Compiler → Preprocessor). Sin él, `I2C_MasterTransferBlocking` espera para siempre si el bus se traba.
3. Verificar en la Jetson con `sudo tcpdump -i enP8p1s0 -n -A udp port 5005` y en el MQTT test client de IoT Core (`k64f/telemetry`).
4. Probar desconectando y reconectando el cable: debe pausar y reanudar sin colgarse.
5. **Riesgo:** llamar a `ENET_SetMII` en caliente al reconectar. Solo se llama si cambian la velocidad o el duplex; no se ha probado en hardware.
6. Calibrar `FXOS_TEMP_OFFSET_CENTI` contra un termómetro, si hace falta precisión.
7. Si el firewall de la Jetson bloquea: `sudo ufw allow in on enP8p1s0 to any port 5005 proto udp`.

## Historial relevante

- Con el demo original de Greengrass discovery, la K64F obtenía IP, pero el log se cortaba justo después (`5 2746 [Tmr Sv`). Probablemente era un cuelgue o *hard fault* por credenciales vacías (endpoint `""` y certificado `NULL`); no se confirmó. Ese demo quedó reemplazado.
- Se habló de usar Greengrass V2 con client devices (Auth, Moquette, Bridge y discovery) frente a MQTT directo. Al final el usuario montó un componente UDP en la Jetson, que es la arquitectura actual.

## Herramientas en esta PC (Windows 11)

- IDE: MCUXpresso IDE 25.6.136, workspace `C:\Users\cvh44\Documents\MCUXpressoIDE_25.6.136\workspace`
- SDK: `C:\Users\cvh44\mcuxpresso\02\SDKPackages\...frdm-k64f_p2site_2.11.0...zip` (SDK 2.11; trae `lwip_dhcp`, `lwip_udpecho`, `fsl_i2c` y `fxos8700cq`)
- GCC: `C:\nxp\MCUXpressoIDE_25.6.136\ide\plugins\com.nxp.mcuxpresso.tools.win32_25.6.0.202501151204\tools\bin\arm-none-eabi-gcc.exe` (14.2.1), Redlib en `...\tools\redlib\include`
- Placa: OpenSDA con firmware J-Link, consola en **COM3**, 115200 8N1

Leer COM3 durante 45 s (PowerShell):

```powershell
$p = New-Object System.IO.Ports.SerialPort 'COM3',115200,'None',8,'One'; $p.Open(); $end=(Get-Date).AddSeconds(45); $out=''; while((Get-Date) -lt $end){ $out += $p.ReadExisting(); Start-Sleep -Milliseconds 200 }; $p.Close(); $out
```

Verificar que compila sin el IDE (bash): toma las rutas `-I` de
`.cproject` (`workspace_loc:/${ProjName}/...`, quitando la `}` final) y estos
símbolos:
`CPU_MK64FN1M0VLL12 CPU_MK64FN1M0VLL12_cm4 CR_INTEGER_PRINTF FRDM_K64F FREEDOM LWIP_DISABLE_PBUF_POOL_SIZE_SANITY_CHECKS=1 MBEDTLS_CONFIG_FILE="aws_mbedtls_config.h" MCUXPRESSO_SDK MFLASH_FILE_BASEADDR=983040 PRINTF_FLOAT_ENABLE=0 SDK_DEBUGCONSOLE=1 SDK_OS_FREE_RTOS SERIAL_PORT_TYPE_UART=1 USE_RTOS=1 __MCUXPRESSO __REDLIB__ __USE_CMSIS DEBUG _mmcau`.
Flags: `-std=gnu99 -mcpu=cortex-m4 -mfpu=fpv4-sp-d16 -mfloat-abi=hard -mthumb -fno-builtin -isystem <redlib/include> -c`.
Esto solo compila, no enlaza: el enlazado lo hace el Build del IDE.
