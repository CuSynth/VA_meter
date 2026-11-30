#include "charlie_disp.h"
#include "main.h"   /* CubeMX main.h pulls in the LL headers; otherwise include stm32xxxx_ll_gpio.h + _cortex.h */

/* ======================================================================
 * 1. EDIT THIS: which MCU pin is PIN1..PIN9 of your sketch
 * ==================================================================== */
#define DISP_NPINS 9

static GPIO_TypeDef *const k_port[DISP_NPINS] = {
    DSP_1_GPIO_Port, DSP_2_GPIO_Port, DSP_3_GPIO_Port, DSP_4_GPIO_Port, DSP_5_GPIO_Port, DSP_6_GPIO_Port, DSP_7_GPIO_Port, DSP_8_GPIO_Port, DSP_9_GPIO_Port   /* PIN1 ... PIN9 */
};
static const uint32_t k_pin[DISP_NPINS] = {
    DSP_1_Pin, DSP_2_Pin, DSP_3_Pin, DSP_4_Pin, DSP_5_Pin, 
   DSP_6_Pin, DSP_7_Pin, DSP_8_Pin, DSP_9_Pin
};

/* ======================================================================
 * 2. Segment map taken from the sketch: S(anode, cathode), 1-based PIN numbers
 *    order: a, b, c, d, e, f, g, dp
 * ==================================================================== */
typedef struct { uint8_t a, k; } seg_t;
#define S(an, ca) { (an) - 1, (ca) - 1 }

static const seg_t k_seg[2][3][8] = {
    { /* row 0 (top) */
        { S(1,2), S(1,3), S(1,4), S(1,5), S(1,6), S(1,7), S(1,8), S(1,9) },
        { S(2,1), S(3,1), S(4,1), S(5,1), S(6,1), S(7,1), S(8,1), S(9,1) },
        { S(2,3), S(2,4), S(2,5), S(2,6), S(2,7), S(2,8), S(2,9), S(5,6) },
    },
    { /* row 1 (bottom) */
        { S(3,2), S(4,2), S(5,2), S(6,2), S(7,2), S(8,2), S(9,2), S(6,5) },
        { S(3,4), S(3,5), S(3,6), S(3,7), S(3,8), S(3,9), S(5,7), S(5,8) },
        { S(4,3), S(5,3), S(6,3), S(7,3), S(8,3), S(9,3), S(7,5), S(8,5) },
    }
};

/* ======================================================================
 * 3. Float -> 3 digit segment bytes  (bit0=a ... bit6=g, bit7=dp)
 * ==================================================================== */
#define SEG_MINUS 0x40u
#define SEG_DP    0x80u
static const uint8_t k_font[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };

/* Shows as many decimals as fit in 3 positions (sign takes one position).
 * 1.234 -> "1.23"   12.34 -> "12.3"   123.4 -> "123"   -1.25 -> "-1.3"   overflow/NaN -> "---" */
static void fmt_float(float v, uint8_t out[3])
{
    static const float pw[3] = { 1.0f, 10.0f, 100.0f };
    uint8_t neg = (v < 0.0f);
    if (neg) v = -v;
    uint8_t  nd  = neg ? 2u : 3u;
    uint32_t lim = neg ? 100u : 1000u;

    for (int dec = nd - 1; dec >= 0; dec--) {
        float p = v * pw[dec] + 0.5f;
        if (!(p < (float)lim)) continue;          /* too big (also catches NaN/inf) */

        uint32_t r = (uint32_t)p;
        uint8_t  show_minus = neg && (r != 0);
        uint8_t  d[3] = { 0, 0, 0 };
        uint8_t  first = 3u - nd;
        for (int i = 2; i >= first; i--) { d[i] = r % 10u; r /= 10u; }

        uint8_t unit = 2u - (uint8_t)dec;         /* digit that carries the decimal point */
        uint8_t fnb  = first;                     /* first non-blank digit */
        while (fnb < unit && d[fnb] == 0) fnb++;

        for (int i = 0; i < 3; i++) out[i] = (i < fnb) ? 0u : k_font[d[i]];
        if (show_minus && fnb > 0) out[fnb - 1] = SEG_MINUS;
        if (dec > 0) out[unit] |= SEG_DP;
        return;
    }
    out[0] = out[1] = out[2] = SEG_MINUS;
}

/* ======================================================================
 * 4. Frame buffer + driver
 * ==================================================================== */
#ifdef LL_GPIO_MODE_FLOATING            /* STM32F1 */
  #define DISP_HIZ_MODE LL_GPIO_MODE_FLOATING
#else
  #define DISP_HIZ_MODE LL_GPIO_MODE_INPUT
#endif

static uint8_t           s_chars[2][3];           /* segment bytes per digit              */
static volatile uint16_t s_frame[DISP_NPINS];     /* per anode: bitmask of cathodes to sink */

static void rebuild_frame(void)
{
    uint16_t f[DISP_NPINS] = { 0 };
    for (int r = 0; r < 2; r++)
        for (int c = 0; c < 3; c++)
            for (int s = 0; s < 8; s++)
                if (s_chars[r][c] & (1u << s))
                    f[k_seg[r][c][s].a] |= (uint16_t)(1u << k_seg[r][c][s].k);

    uint32_t pm = __get_PRIMASK();                /* swap atomically w.r.t. the TIM IRQ */
    __disable_irq();
    for (int i = 0; i < DISP_NPINS; i++) s_frame[i] = f[i];
    __set_PRIMASK(pm);
}

void Disp_Init(void)
{
    LL_GPIO_InitTypeDef g;
    LL_GPIO_StructInit(&g);
    g.Mode       = DISP_HIZ_MODE;
    g.Speed      = LL_GPIO_SPEED_FREQ_LOW;
    g.OutputType = LL_GPIO_OUTPUT_PUSHPULL;
    g.Pull       = LL_GPIO_PULL_NO;
    for (int i = 0; i < DISP_NPINS; i++) {
        g.Pin = k_pin[i];
        LL_GPIO_Init(k_port[i], &g);
    }
}

void Disp_SetFloat(uint8_t row, float value)
{
    if (row > 1) return;
    fmt_float(value, s_chars[row]);
    rebuild_frame();
}

/* One time slot = one anode line. Every lit segment of that anode is lit at once
 * by pulling its cathode low; all other lines are Hi-Z. */
void Disp_Scan(void)
{
    static uint8_t  slot;
    static uint16_t driven;                       /* lines currently driven (bit n = PIN n+1) */
    uint32_t i;

    /* No CLZ/CTZ/RBIT on Cortex-M0, so walk the 9 bits with a plain loop. */
    for (i = 0; i < DISP_NPINS; i++)              /* 1) everything that was driven -> Hi-Z */
        if (driven & (1u << i))
            LL_GPIO_SetPinMode(k_port[i], k_pin[i], DISP_HIZ_MODE);
    driven = 0;

    uint16_t cat = s_frame[slot];
    if (cat) {
        LL_GPIO_SetOutputPin(k_port[slot], k_pin[slot]);              /* 2) preload levels while Hi-Z */
        for (i = 0; i < DISP_NPINS; i++)
            if (cat & (1u << i))
                LL_GPIO_ResetOutputPin(k_port[i], k_pin[i]);
        LL_GPIO_SetPinMode(k_port[slot], k_pin[slot], LL_GPIO_MODE_OUTPUT);   /* 3) enable outputs */
        for (i = 0; i < DISP_NPINS; i++)
            if (cat & (1u << i))
                LL_GPIO_SetPinMode(k_port[i], k_pin[i], LL_GPIO_MODE_OUTPUT);
        driven = (uint16_t)(cat | (1u << slot));
    }
    if (++slot >= DISP_NPINS) slot = 0;
}
