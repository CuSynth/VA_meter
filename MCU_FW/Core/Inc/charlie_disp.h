#ifndef CHARLIE_DISP_H
#define CHARLIE_DISP_H

#include <stdint.h>

/*
 * 2 rows x 3 digits of 7-segment + dot, charlieplexed on 9 GPIO lines
 * (PIN1..PIN9). Pure LL, works on any STM32 family that has the LL GPIO API.
 */

void Disp_Init(void);                          /* GPIO clocks must already be enabled   */
void Disp_SetFloat(uint8_t row, float value);  /* row 0 = top, row 1 = bottom           */
void Disp_Scan(void);                          /* call from TIM update IRQ, ~2 kHz      */

#endif
