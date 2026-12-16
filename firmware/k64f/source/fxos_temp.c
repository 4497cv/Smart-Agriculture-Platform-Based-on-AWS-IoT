/*
 * fxos_temp.c
 * Driver minimo para leer la temperatura del FXOS8700CQ (acelerometro +
 * magnetometro de la FRDM-K64F) por I2C0 (PTE24 = SCL, PTE25 = SDA).
 */
#include "fxos_temp.h"

#include "fsl_common.h"
#include "fsl_clock.h"
#include "fsl_port.h"
#include "fsl_i2c.h"
#include "fsl_debug_console.h"

/*******************************************************************************
 * Definiciones
 ******************************************************************************/
#define FXOS_I2C          I2C0
#define FXOS_I2C_CLK_SRC  I2C0_CLK_SRC
#define FXOS_I2C_BAUDRATE 100000U

#define FXOS_REG_WHO_AM_I    0x0DU
#define FXOS_REG_CTRL_REG1   0x2AU
#define FXOS_REG_TEMP        0x51U
#define FXOS_REG_M_CTRL_REG1 0x5BU
#define FXOS_WHO_AM_I_VALUE  0xC7U

/* CTRL_REG1: dr = 101 (6.25 Hz en modo hibrido), active = 1 */
#define FXOS_CTRL_REG1_STANDBY 0x00U
#define FXOS_CTRL_REG1_ACTIVE  0x29U
/* M_CTRL_REG1: m_os = 111 (oversampling max), m_hms = 11 (acel + mag) */
#define FXOS_M_CTRL_REG1_HYBRID 0x1FU

/*******************************************************************************
 * Variables
 ******************************************************************************/
static uint8_t s_addr       = 0U;
static bool s_i2cConfigured = false;

/*******************************************************************************
 * Codigo
 ******************************************************************************/
static status_t fxos_write(uint8_t reg, uint8_t value)
{
    i2c_master_transfer_t xfer = {0};
    xfer.slaveAddress          = s_addr;
    xfer.direction             = kI2C_Write;
    xfer.subaddress            = reg;
    xfer.subaddressSize        = 1U;
    xfer.data                  = &value;
    xfer.dataSize              = 1U;
    xfer.flags                 = kI2C_TransferDefaultFlag;
    return I2C_MasterTransferBlocking(FXOS_I2C, &xfer);
}

static status_t fxos_read(uint8_t reg, uint8_t *value)
{
    i2c_master_transfer_t xfer = {0};
    xfer.slaveAddress          = s_addr;
    xfer.direction             = kI2C_Read;
    xfer.subaddress            = reg;
    xfer.subaddressSize        = 1U;
    xfer.data                  = value;
    xfer.dataSize              = 1U;
    xfer.flags                 = kI2C_TransferDefaultFlag;
    return I2C_MasterTransferBlocking(FXOS_I2C, &xfer);
}

static void fxos_i2c_hw_init(void)
{
    if (s_i2cConfigured)
    {
        return;
    }

    /* PTE24 = I2C0_SCL, PTE25 = I2C0_SDA (ALT5), open drain con pull-up. */
    const port_pin_config_t i2cPin = {
        .pullSelect          = kPORT_PullUp,
        .slewRate            = kPORT_FastSlewRate,
        .passiveFilterEnable = kPORT_PassiveFilterDisable,
        .openDrainEnable     = kPORT_OpenDrainEnable,
        .driveStrength       = kPORT_LowDriveStrength,
        .mux                 = kPORT_MuxAlt5,
    };
    CLOCK_EnableClock(kCLOCK_PortE);
    PORT_SetPinConfig(PORTE, 24U, &i2cPin);
    PORT_SetPinConfig(PORTE, 25U, &i2cPin);

    i2c_master_config_t cfg;
    I2C_MasterGetDefaultConfig(&cfg);
    cfg.baudRate_Bps = FXOS_I2C_BAUDRATE;
    I2C_MasterInit(FXOS_I2C, &cfg, CLOCK_GetFreq(FXOS_I2C_CLK_SRC));

    s_i2cConfigured = true;
}

bool FXOS_Temp_Init(void)
{
    /* Direcciones posibles del FXOS8700 segun SA1/SA0. En la FRDM-K64F es 0x1D. */
    static const uint8_t candidates[] = {0x1DU, 0x1CU, 0x1EU, 0x1FU};
    uint8_t who                       = 0U;

    fxos_i2c_hw_init();

    s_addr = 0U;
    for (uint32_t i = 0U; i < ARRAY_SIZE(candidates); i++)
    {
        s_addr = candidates[i];
        if ((fxos_read(FXOS_REG_WHO_AM_I, &who) == kStatus_Success) && (who == FXOS_WHO_AM_I_VALUE))
        {
            break;
        }
        s_addr = 0U;
    }

    if (s_addr == 0U)
    {
        PRINTF("[FXOS] No se encontro el FXOS8700 en I2C0\r\n");
        return false;
    }

    /* La configuracion solo se puede cambiar en standby. */
    if ((fxos_write(FXOS_REG_CTRL_REG1, FXOS_CTRL_REG1_STANDBY) != kStatus_Success) ||
        (fxos_write(FXOS_REG_M_CTRL_REG1, FXOS_M_CTRL_REG1_HYBRID) != kStatus_Success) ||
        (fxos_write(FXOS_REG_CTRL_REG1, FXOS_CTRL_REG1_ACTIVE) != kStatus_Success))
    {
        PRINTF("[FXOS] Error configurando el sensor\r\n");
        s_addr = 0U;
        return false;
    }

    PRINTF("[FXOS] FXOS8700 listo en direccion 0x%02X\r\n", s_addr);
    return true;
}

bool FXOS_Temp_ReadCenti(int32_t *centiC)
{
    uint8_t raw = 0U;

    if ((s_addr == 0U) || (centiC == NULL))
    {
        return false;
    }
    if (fxos_read(FXOS_REG_TEMP, &raw) != kStatus_Success)
    {
        return false;
    }

    /* 0.96 C/LSB  ->  96 centesimas por LSB */
    *centiC = ((int32_t)(int8_t)raw * 96) + FXOS_TEMP_OFFSET_CENTI;
    return true;
}
