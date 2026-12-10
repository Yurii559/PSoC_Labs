#include "project.h"

#define I2C_TIMEOUT_MS      (5u)
#define I2C_WAIT_STEP_US    (10u)
#define I2C_WAIT_STEPS      (500u)    /* 500 * 10 мкс = 5 мс */
#define I2C_MAX_PAYLOAD     (16u)
#define USE_REPEATED_START  (1u)

#define LSM_ADDR            (0x6Au)
#define LSM_REG_OUTX_L_XL   (0x28u)
#define VAR16_ITERATIONS    (100u)
#define ACC_NOISE_TOL_MG    (20)      /* Допустиме відхилення через шум, мг */

typedef enum
{
    I2C_RES_OK = 0,
    I2C_RES_NACK,
    I2C_RES_BUS,
    I2C_RES_TIMEOUT
} I2cResult;

static uint8 txBuf[I2C_MAX_PAYLOAD + 1u];
static uint8 lsmReady = 0u;

static void Print(const char *text)
{
    SW_Tx_UART_PutString(text);
}

static void PrintI32(int32 value)
{
    char   buf[12];
    uint8  pos = (uint8)sizeof(buf);
    uint32 u;
    if (value < 0)
    {
        SW_Tx_UART_PutChar((uint8)'-');
        u = (uint32)(-(value + 1)) + 1u;
    }
    else
    {
        u = (uint32)value;
    }
    buf[--pos] = '\0';
    do
    {
        buf[--pos] = (char)('0' + (u % 10u));
        u /= 10u;
    } while (u != 0u);
    Print(&buf[pos]);
}

static const char *ResultName(I2cResult result)
{
    switch (result)
    {
        case I2C_RES_OK:   return "OK";
        case I2C_RES_NACK: return "NACK";
        case I2C_RES_BUS:  return "BUS";
        default:           return "TIMEOUT";
    }
}

static I2cResult I2cWaitDone(uint32 doneMask)
{
    uint32 steps = I2C_WAIT_STEPS;
    uint32 status;
    for (;;)
    {
        status = I2C_I2CMasterStatus();
        if (0u != (status & (doneMask | I2C_I2C_MSTAT_ERR_XFER)))
        {
            break;
        }
        if (steps == 0u)
        {
            return I2C_RES_TIMEOUT;
        }
        steps--;
        CyDelayUs(I2C_WAIT_STEP_US);
    }
    if (0u != (status & I2C_I2C_MSTAT_ERR_ADDR_NAK))
    {
        return I2C_RES_NACK;
    }
    if (0u != (status & I2C_I2C_MSTAT_ERR_MASK))
    {
        return I2C_RES_BUS;
    }
    return I2C_RES_OK;
}

static I2cResult I2cWriteRaw(uint8 addr, uint8 *data, uint32 len, uint32 mode)
{
    (void)I2C_I2CMasterClearStatus();
    if (I2C_I2C_MSTR_NO_ERROR != I2C_I2CMasterWriteBuf(addr, data, len, mode))
    {
        return I2C_RES_BUS;
    }
    return I2cWaitDone(I2C_I2C_MSTAT_WR_CMPLT);
}

static I2cResult I2cReadRaw(uint8 addr, uint8 *data, uint32 len, uint32 mode)
{
    (void)I2C_I2CMasterClearStatus();
    if (I2C_I2C_MSTR_NO_ERROR != I2C_I2CMasterReadBuf(addr, data, len, mode))
    {
        return I2C_RES_BUS;
    }
    return I2cWaitDone(I2C_I2C_MSTAT_RD_CMPLT);
}

static I2cResult I2cWriteReg(uint8 addr, uint8 reg, const uint8 *data, uint8 len)
{
    I2cResult result;
    uint8     i;
    if (len > I2C_MAX_PAYLOAD)
    {
        return I2C_RES_BUS;
    }
    txBuf[0] = reg;
    for (i = 0u; i < len; i++)
    {
        txBuf[1u + i] = data[i];
    }
    Pin_Mark_Write(1u);
    result = I2cWriteRaw(addr, txBuf, (uint32)len + 1u, I2C_I2C_MODE_COMPLETE_XFER);
    Pin_Mark_Write(0u);
    return result;
}

static I2cResult I2cWriteReg8(uint8 addr, uint8 reg, uint8 value)
{
    return I2cWriteReg(addr, reg, &value, 1u);
}

static I2cResult I2cReadReg(uint8 addr, uint8 reg, uint8 *data, uint8 len)
{
    I2cResult result;
    txBuf[0] = reg;
    Pin_Mark_Write(1u);
#if USE_REPEATED_START
    result = I2cWriteRaw(addr, txBuf, 1u, I2C_I2C_MODE_NO_STOP);
    if (result == I2C_RES_OK)
    {
        result = I2cReadRaw(addr, data, len, I2C_I2C_MODE_REPEAT_START);
    }
#else
    result = I2cWriteRaw(addr, txBuf, 1u, I2C_I2C_MODE_COMPLETE_XFER);
    if (result == I2C_RES_OK)
    {
        result = I2cReadRaw(addr, data, len, I2C_I2C_MODE_COMPLETE_XFER);
    }
#endif
    Pin_Mark_Write(0u);
    return result;
}

static int16 S16Le(const uint8 *p)
{
    return (int16)(((uint16)p[1] << 8) | p[0]);
}

static int32 AbsI32(int32 v)
{
    return (v < 0) ? -v : v;
}

static void LsmInit(void)
{
    uint8 ctrl = 0u;
    uint8 tries;
    I2cResult res;

    res = I2cWriteReg8(LSM_ADDR, 0x12u, 0x01u); /* CTRL3_C: SW_RESET */
    if (res != I2C_RES_OK)
    {
        Print("LSM init error: ");
        Print(ResultName(res));
        Print("\r\n");
        return;
    }

    for (tries = 0u; tries < 20u; tries++)
    {
        CyDelay(1u);
        if (I2C_RES_OK == I2cReadReg(LSM_ADDR, 0x12u, &ctrl, 1u))
        {
            if (0u == (ctrl & 0x01u))
            {
                break;
            }
        }
    }

    (void)I2cWriteReg8(LSM_ADDR, 0x12u, 0x44u); /* BDU = 1, IF_INC = 1 */
    (void)I2cWriteReg8(LSM_ADDR, 0x10u, 0x40u); /* CTRL1_XL: 104 Гц, +-2 g */
    (void)I2cWriteReg8(LSM_ADDR, 0x11u, 0x40u); /* CTRL2_G: 104 Гц, 250 dps */
    lsmReady = 1u;
}

static I2cResult ReadAccSingle(uint8 *d)
{
    uint8 i;
    I2cResult res;
    for (i = 0u; i < 6u; i++)
    {
        res = I2cReadReg(LSM_ADDR, (uint8)(LSM_REG_OUTX_L_XL + i), &d[i], 1u);
        if (res != I2C_RES_OK)
        {
            return res;
        }
    }
    return I2C_RES_OK;
}

static I2cResult ReadAccBurst(uint8 *d)
{
    return I2cReadReg(LSM_ADDR, LSM_REG_OUTX_L_XL, d, 6u);
}

static void VariantTask(void)
{
    uint8  s[6];
    uint8  b[6];
    uint8  iter;
    uint8  equal;
    int32  sx, sy, sz;
    int32  bx, by, bz;
    I2cResult resS, resB;

    if (!lsmReady)
    {
        Print("LSM not ready\r\n");
        CyDelay(1000u);
        return;
    }

    Print("\r\n--- Variant 16: 100 iterations (Single vs Burst) ---\r\n");

    for (iter = 0u; iter < VAR16_ITERATIONS; iter++)
    {
        resS = ReadAccSingle(s);
        CyDelay(5u);
        resB = ReadAccBurst(b);
        CyDelay(5u);

        if ((resS != I2C_RES_OK) || (resB != I2C_RES_OK))
        {
            Print("I2C ERR single=");
            Print(ResultName(resS));
            Print(" burst=");
            Print(ResultName(resB));
            Print("\r\n");
            continue;
        }

        sx = ((int32)S16Le(&s[0]) * 61) / 1000;
        sy = ((int32)S16Le(&s[2]) * 61) / 1000;
        sz = ((int32)S16Le(&s[4]) * 61) / 1000;

        bx = ((int32)S16Le(&b[0]) * 61) / 1000;
        by = ((int32)S16Le(&b[2]) * 61) / 1000;
        bz = ((int32)S16Le(&b[4]) * 61) / 1000;

        equal = (uint8)((AbsI32(sx - bx) <= ACC_NOISE_TOL_MG) &&
                        (AbsI32(sy - by) <= ACC_NOISE_TOL_MG) &&
                        (AbsI32(sz - bz) <= ACC_NOISE_TOL_MG));

        Print("single: ");
        PrintI32(sx); Print(" "); PrintI32(sy); Print(" "); PrintI32(sz);
        Print("  burst: ");
        PrintI32(bx); Print(" "); PrintI32(by); Print(" "); PrintI32(bz);
        Print("  equal: ");
        Print(equal ? "yes\r\n" : "no\r\n");
    }

    CyDelay(3000u);
}

int main(void)
{
    CyGlobalIntEnable;
    Pin_Mark_Write(0u);
    SW_Tx_UART_Start();
    I2C_Start();

    Print("\r\n=== Lab_3 I2C (Variant 16) ===\r\n");
    LsmInit();

    for (;;)
    {
        VariantTask();
    }
}