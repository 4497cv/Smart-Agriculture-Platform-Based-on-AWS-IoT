/*
 * K64F -> Jetson (Greengrass) : telemetria de temperatura por UDP
 *
 * Integrado en el proyecto frdmk64f_aws_greengrass_discovery_enet.
 * Este main_enet.c reemplaza al demo de Greengrass discovery (MQTT/TLS):
 * la K64F ya no habla con AWS directamente; manda UDP al Jetson y el
 * componente Greengrass del Jetson lo publica en IoT Core.
 * El main_enet.c original quedo respaldado en
 *   Electronics\k64f_udp_firmware\backup_greengrass\main_enet.c
 *
 *  - Ethernet + lwIP con DHCP (red "shared" del Jetson, 10.42.0.x)
 *  - Lee la temperatura del FXOS8700CQ de la placa (I2C0)
 *  - Cada SEND_PERIOD_MS envia un datagrama JSON a GATEWAY_IP:GATEWAY_PORT
 *  - Monitorea el enlace del PHY: si se desconecta el cable deja de enviar,
 *    y al reconectar lwIP vuelve a pedir DHCP sin bloquear nada.
 */
/*******************************************************************************
 * Includes
 ******************************************************************************/
#include <stdio.h>
#include <string.h>

#include "lwip/opt.h"

#if LWIP_IPV4 && LWIP_DHCP && LWIP_SOCKET

#include "lwip/dhcp.h"
#include "lwip/ip_addr.h"
#include "lwip/netifapi.h"
#include "lwip/prot/dhcp.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "lwip/sys.h"
#include "enet_ethernetif.h"

#include "pin_mux.h"
#include "clock_config.h"
#include "board.h"
#include "fsl_debug_console.h"
#include "fsl_enet.h"
#include "fsl_phy.h"
#include "fsl_phyksz8081.h"
#include "fsl_enet_mdio.h"
#include "fsl_device_registers.h"

#include "FreeRTOS.h"
#include "task.h"

#include "ksdk_mbedtls.h"
#include "iot_logging_task.h"
#include "fxos_temp.h"

/*******************************************************************************
 * Configuracion de la aplicacion
 ******************************************************************************/
#define GATEWAY_IP     "10.42.0.1"
#define GATEWAY_PORT   5005U
#define DEVICE_ID      "k64f-01"
#define SEND_PERIOD_MS (20U * 60U * 1000U) /* 20 minutos */
#define SEND_RETRY_MS  5000U               /* reintento si falla el envio */
#define LINK_POLL_MS   500U

/* MAC address configuration. */
#ifndef configMAC_ADDR
#define configMAC_ADDR                     \
    {                                      \
        0x02, 0x12, 0x13, 0x10, 0x15, 0x11 \
    }
#endif

/* Address of PHY interface. */
#define EXAMPLE_PHY_ADDRESS BOARD_ENET0_PHY_ADDRESS
/* MDIO operations. */
#define EXAMPLE_MDIO_OPS enet_ops
/* PHY operations. */
#define EXAMPLE_PHY_OPS phyksz8081_ops
/* ENET clock frequency. */
#define EXAMPLE_CLOCK_FREQ CLOCK_GetFreq(kCLOCK_CoreSysClk)

#ifndef EXAMPLE_NETIF_INIT_FN
#define EXAMPLE_NETIF_INIT_FN ethernetif0_init
#endif

#define INIT_THREAD_STACKSIZE 1024
#define INIT_THREAD_PRIO      DEFAULT_THREAD_PRIO
#define APP_THREAD_STACKSIZE  1536
#define APP_THREAD_PRIO       DEFAULT_THREAD_PRIO

/*******************************************************************************
 * Variables
 ******************************************************************************/
static mdio_handle_t mdioHandle = {.ops = &EXAMPLE_MDIO_OPS};
static phy_handle_t phyHandle   = {.phyAddr = EXAMPLE_PHY_ADDRESS, .mdioHandle = &mdioHandle, .ops = &EXAMPLE_PHY_OPS};
static struct netif s_netif;

/*******************************************************************************
 * Utilidades
 ******************************************************************************/
/* Formatea centesimas de grado como "23.04" / "-5.76" sin usar float. */
static void format_centi(char *buf, size_t len, int32_t centi)
{
    const char *sign = (centi < 0) ? "-" : "";
    uint32_t absval  = (centi < 0) ? (uint32_t)(-centi) : (uint32_t)centi;
    (void)snprintf(buf, len, "%s%lu.%02lu", sign, (unsigned long)(absval / 100U), (unsigned long)(absval % 100U));
}

/* Revisa el PHY y propaga cambios de enlace a lwIP. Devuelve el estado actual. */
static bool link_monitor(bool *lastLink, phy_speed_t *curSpeed, phy_duplex_t *curDuplex)
{
    bool link = false;

    if (PHY_GetLinkStatus(&phyHandle, &link) != kStatus_Success)
    {
        return *lastLink;
    }

    if (link != *lastLink)
    {
        if (link)
        {
            phy_speed_t speed;
            phy_duplex_t duplex;

            PHY_GetLinkSpeedDuplex(&phyHandle, &speed, &duplex);
            /* Si el cable se conecto despues del arranque, el MAC pudo quedar con
             * otra velocidad/duplex: se ajusta para que coincida con el PHY. */
            if ((speed != *curSpeed) || (duplex != *curDuplex))
            {
                ENET_SetMII(ENET, (enet_mii_speed_t)speed, (enet_mii_duplex_t)duplex);
                *curSpeed  = speed;
                *curDuplex = duplex;
            }
            PRINTF("[NET] Cable conectado (%s, %s duplex). Pidiendo DHCP...\r\n",
                   (speed == kPHY_Speed100M) ? "100M" : "10M", (duplex == kPHY_FullDuplex) ? "full" : "half");
            /* netif_set_link_up() reinicia DHCP automaticamente. */
            netifapi_netif_set_link_up(&s_netif);
        }
        else
        {
            PRINTF("[NET] Cable desconectado. Pausando envios.\r\n");
            netifapi_netif_set_link_down(&s_netif);
        }
        *lastLink = link;
    }
    return link;
}

static bool ip_ready(void)
{
    return netif_is_link_up(&s_netif) && dhcp_supplied_address(&s_netif);
}

/*******************************************************************************
 * Tarea principal: sensor + UDP
 ******************************************************************************/
static void app_task(void *arg)
{
    LWIP_UNUSED_ARG(arg);

    int sock = -1;
    struct sockaddr_in gw;
    char payload[128];
    char tempStr[16];
    uint32_t seq       = 0U;
    uint32_t lastIp    = 0U;
    bool sensorOk      = false;
    bool lastLink      = true; /* el port de lwIP arranca la netif con LINK_UP */
    phy_speed_t speed  = kPHY_Speed100M;  /* default del MAC si no hubo enlace al arrancar */
    phy_duplex_t duplex = kPHY_FullDuplex;
    TickType_t nextSend = xTaskGetTickCount(); /* primer envio en cuanto haya IP */
    bool pendingNotified = false;

    memset(&gw, 0, sizeof(gw));
    gw.sin_len         = sizeof(gw);
    gw.sin_family      = AF_INET;
    gw.sin_port        = lwip_htons(GATEWAY_PORT);
    gw.sin_addr.s_addr = ipaddr_addr(GATEWAY_IP);

    /* Estado real del PHY al arrancar. */
    {
        bool link = false;
        (void)PHY_GetLinkStatus(&phyHandle, &link);
        if (link)
        {
            PHY_GetLinkSpeedDuplex(&phyHandle, &speed, &duplex);
        }
        else
        {
            PRINTF("[NET] Sin cable al arrancar. Esperando enlace...\r\n");
            netifapi_netif_set_link_down(&s_netif);
        }
        lastLink = link;
    }

    sensorOk = FXOS_Temp_Init();

    PRINTF("[APP] Destino UDP %s:%u, periodo %lu min\r\n", GATEWAY_IP, GATEWAY_PORT,
           (unsigned long)(SEND_PERIOD_MS / 60000U));

    for (;;)
    {
        (void)link_monitor(&lastLink, &speed, &duplex);

        /* Reporta cambios de IP (obtenida / perdida). */
        if (ip_ready())
        {
            uint32_t ip = ip4_addr_get_u32(netif_ip4_addr(&s_netif));
            if (ip != lastIp)
            {
                PRINTF("[NET] IP obtenida por DHCP: %s\r\n", ip4addr_ntoa(netif_ip4_addr(&s_netif)));
                PRINTF("      Mascara: %s  Gateway: %s\r\n", ip4addr_ntoa(netif_ip4_netmask(&s_netif)),
                       ip4addr_ntoa(netif_ip4_gw(&s_netif)));
                lastIp = ip;
            }
        }
        else if (lastIp != 0U)
        {
            PRINTF("[NET] Sin IP. Esperando DHCP...\r\n");
            lastIp = 0U;
        }

        /* Toca enviar. Si no hay enlace/IP el envio queda pendiente y sale en
         * cuanto haya IP, sin esperar otro periodo completo. */
        if (((int32_t)(xTaskGetTickCount() - nextSend) >= 0) && !ip_ready())
        {
            if (!pendingNotified)
            {
                PRINTF("[APP] Envio pendiente (%s). Se enviara en cuanto haya IP.\r\n",
                       netif_is_link_up(&s_netif) ? "esperando DHCP" : "sin cable");
                pendingNotified = true;
            }
        }
        else if ((int32_t)(xTaskGetTickCount() - nextSend) >= 0)
        {
            bool sentOk     = false;
            pendingNotified = false;

            /* 1) Leer sensor (reintenta inicializar si fallo antes). */
            int32_t centi = 0;
            if (!sensorOk)
            {
                sensorOk = FXOS_Temp_Init();
            }
            bool haveTemp = sensorOk && FXOS_Temp_ReadCenti(&centi);
            if (sensorOk && !haveTemp)
            {
                PRINTF("[FXOS] Error de lectura, se reintentara\r\n");
                sensorOk = false;
            }
            if (haveTemp)
            {
                format_centi(tempStr, sizeof(tempStr), centi);
            }
            else
            {
                (void)strcpy(tempStr, "null");
            }

            /* 2) Enviar (aqui ya hay enlace e IP). */
            {
                if (sock < 0)
                {
                    sock = lwip_socket(AF_INET, SOCK_DGRAM, 0);
                    if (sock < 0)
                    {
                        PRINTF("[UDP] No se pudo crear el socket (errno %d)\r\n", errno);
                    }
                }

                if (sock >= 0)
                {
                    uint32_t uptime = (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ);
                    int len         = snprintf(payload, sizeof(payload),
                                               "{\"id\":\"%s\",\"temp\":%s,\"uptime\":%lu,\"seq\":%lu}", DEVICE_ID,
                                               tempStr, (unsigned long)uptime, (unsigned long)seq);

                    int sent = lwip_sendto(sock, payload, (size_t)len, 0, (struct sockaddr *)&gw, sizeof(gw));
                    if (sent == len)
                    {
                        PRINTF("[UDP] -> %s:%u  %s\r\n", GATEWAY_IP, GATEWAY_PORT, payload);
                        seq++;
                        sentOk = true;
                    }
                    else
                    {
                        PRINTF("[UDP] Error en sendto (ret %d, errno %d). Se recrea el socket.\r\n", sent, errno);
                        (void)lwip_close(sock);
                        sock = -1;
                    }
                }
            }

            /* 3) Programar el siguiente envio desde ahora. */
            if (sentOk)
            {
                nextSend = xTaskGetTickCount() + pdMS_TO_TICKS(SEND_PERIOD_MS);
                PRINTF("[APP] Siguiente envio en %lu s\r\n", (unsigned long)(SEND_PERIOD_MS / 1000U));
            }
            else
            {
                nextSend = xTaskGetTickCount() + pdMS_TO_TICKS(SEND_RETRY_MS);
                PRINTF("[APP] Reintento en %lu s\r\n", (unsigned long)(SEND_RETRY_MS / 1000U));
            }
        }

        vTaskDelay(pdMS_TO_TICKS(LINK_POLL_MS));
    }
}

/*******************************************************************************
 * Inicializacion de lwIP (igual que el ejemplo del SDK)
 ******************************************************************************/
static void stack_init(void *arg)
{
    ip4_addr_t netif_ipaddr, netif_netmask, netif_gw;
    ethernetif_config_t enet_config = {
        .phyHandle  = &phyHandle,
        .macAddress = configMAC_ADDR,
    };

    LWIP_UNUSED_ARG(arg);

    mdioHandle.resource.csrClock_Hz = EXAMPLE_CLOCK_FREQ;

    IP4_ADDR(&netif_ipaddr, 0U, 0U, 0U, 0U);
    IP4_ADDR(&netif_netmask, 0U, 0U, 0U, 0U);
    IP4_ADDR(&netif_gw, 0U, 0U, 0U, 0U);

    tcpip_init(NULL, NULL);

    netifapi_netif_add(&s_netif, &netif_ipaddr, &netif_netmask, &netif_gw, &enet_config, EXAMPLE_NETIF_INIT_FN,
                       tcpip_input);
    netifapi_netif_set_default(&s_netif);
    netifapi_netif_set_up(&s_netif);
    netifapi_dhcp_start(&s_netif);

    PRINTF("\r\n************************************************\r\n");
    PRINTF(" K64F -> Jetson : temperatura por UDP\r\n");
    PRINTF("************************************************\r\n");

    if (sys_thread_new("app", app_task, NULL, APP_THREAD_STACKSIZE, APP_THREAD_PRIO) == NULL)
    {
        LWIP_ASSERT("stack_init(): Task creation failed.", 0);
    }

    vTaskDelete(NULL);
}

/* Este proyecto tiene configUSE_DAEMON_TASK_STARTUP_HOOK = 1: el kernel llama
 * a este hook al arrancar el scheduler. Solo crea la tarea de red y regresa. */
void vApplicationDaemonTaskStartupHook(void)
{
    if (sys_thread_new("net_init", stack_init, NULL, INIT_THREAD_STACKSIZE, INIT_THREAD_PRIO) == NULL)
    {
        PRINTF("No se pudo crear la tarea de red\r\n");
    }
}

/* Usado por configPRINT_STRING (logging de FreeRTOS). */
void print_string(const char *string)
{
    PRINTF(string);
}

/* Usado por mbedTLS (se sigue compilando en el proyecto). */
void *pvPortCalloc(size_t xNum, size_t xSize)
{
    void *pvReturn = pvPortMalloc(xNum * xSize);
    if (pvReturn != NULL)
    {
        memset(pvReturn, 0x00, xNum * xSize);
    }
    return pvReturn;
}

#define LOGGING_TASK_PRIORITY   (tskIDLE_PRIORITY + 1)
#define LOGGING_TASK_STACK_SIZE (200)
#define LOGGING_QUEUE_LENGTH    (16)

int main(void)
{
    SYSMPU_Type *base = SYSMPU;
    BOARD_InitBootPins();
    BOARD_InitBootClocks();
    BOARD_InitDebugConsole();
    /* Disable SYSMPU. */
    base->CESR &= ~SYSMPU_CESR_VLD_MASK;
    CRYPTO_InitHardware();

    xLoggingTaskInitialize(LOGGING_TASK_STACK_SIZE, LOGGING_TASK_PRIORITY, LOGGING_QUEUE_LENGTH);

    vTaskStartScheduler();

    for (;;)
    {
    }
}

#else
#error "Este firmware necesita LWIP_IPV4, LWIP_DHCP y LWIP_SOCKET habilitados en lwipopts.h"
#endif
