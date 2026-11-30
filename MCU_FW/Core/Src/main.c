/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file           : main.c
  * @brief          : Main program body
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */
/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "i2c.h"
#include "tim.h"
#include "gpio.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "charlie_disp.h"
#include <stdbool.h>

/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/* ---- I2C: MUST match your CubeMX pinout ---- */
#define INA_I2C             I2C2
#define I2C_PORT            GPIOA
#define I2C_SCL_PIN         LL_GPIO_PIN_11
#define I2C_SDA_PIN         LL_GPIO_PIN_12
#define MX_INA_I2C_Init()   MX_I2C2_Init()
#define I2C_TIMEOUT_MS      5U

/* ---- INA226 ---- */
#define INA_ADDR            (0x40U << 1)    /* A1 = A0 = GND */

#define INA_REG_CONFIG      0x00U
#define INA_REG_SHUNT       0x01U
#define INA_REG_BUS         0x02U
#define INA_REG_MFG_ID      0xFEU

#define INA_MFG_ID          0x5449U         /* "TI" */
/* AVG = 64, Vbus CT = Vsh CT = 588 us, continuous: new result every ~75 ms */
#define INA_CONFIG          0x46DFU

/* ---- Scaling ---- */
#define SHUNT_OHM           0.010f          /* R2. Full scale = 81.92 mV / R2 = 8.19 A */
#define SHUNT_LSB_V         2.5e-6f
#define BUS_LSB_V           1.25e-3f
#define CURRENT_GAIN        1.000f          /* calibrate: I_real / I_shown */
#define CURRENT_OFFSET_A    0.000f          /* calibrate: reading at zero load */
#define CURRENT_DEADBAND_A  0.003f          /* hides "-0.00" flicker */

/* ---- Display ---- */
#define ROW_VOLTAGE         0U
#define ROW_CURRENT         1U
#define DISP_ERROR          (-99.0f)        /* no answer from INA226 */
#define DISP_OVERLOAD       999.0f          /* shunt ADC saturated */

#define POLL_PERIOD_MS      100U

/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/

/* USER CODE BEGIN PV */

/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
void SystemClock_Config(void);
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* ================= I2C bus recovery ================= */

static void I2C_BitDelay(void)
{
    /* at least 5 us */
    for (volatile uint32_t i = SystemCoreClock / 1000000U; i != 0U; i--) { }
}

static bool I2C_LinesHigh(void)
{
    return LL_GPIO_IsInputPinSet(I2C_PORT, I2C_SCL_PIN) &&
           LL_GPIO_IsInputPinSet(I2C_PORT, I2C_SDA_PIN);
}

static void I2C_SetLine(uint32_t pin, bool high)
{
    if (high) {
        LL_GPIO_SetOutputPin(I2C_PORT, pin);      /* open drain: released */
    } else {
        LL_GPIO_ResetOutputPin(I2C_PORT, pin);
    }
    I2C_BitDelay();
}

/* Frees a slave that holds SDA low, then restores the peripheral.
 * Returns false if a line is still stuck (short, no pull-up, dead chip). */
static bool I2C_Recover(void)
{
    LL_I2C_Disable(INA_I2C);        /* also resets BUSY and error flags */

    LL_GPIO_SetOutputPin(I2C_PORT, I2C_SCL_PIN | I2C_SDA_PIN);
    LL_GPIO_SetPinOutputType(I2C_PORT, I2C_SCL_PIN | I2C_SDA_PIN,
                             LL_GPIO_OUTPUT_OPENDRAIN);
    LL_GPIO_SetPinMode(I2C_PORT, I2C_SCL_PIN, LL_GPIO_MODE_OUTPUT);
    LL_GPIO_SetPinMode(I2C_PORT, I2C_SDA_PIN, LL_GPIO_MODE_OUTPUT);
    I2C_BitDelay();

    /* up to 9 clocks until the slave releases SDA */
    for (uint32_t i = 0U; i < 9U; i++) {
        if (LL_GPIO_IsInputPinSet(I2C_PORT, I2C_SDA_PIN)) {
            break;
        }
        I2C_SetLine(I2C_SCL_PIN, false);
        I2C_SetLine(I2C_SCL_PIN, true);
    }

    /* STOP: SDA rises while SCL is high */
    I2C_SetLine(I2C_SCL_PIN, false);
    I2C_SetLine(I2C_SDA_PIN, false);
    I2C_SetLine(I2C_SCL_PIN, true);
    I2C_SetLine(I2C_SDA_PIN, true);

    bool released = I2C_LinesHigh();

    MX_INA_I2C_Init();              /* pins back to AF, peripheral re-enabled */

    return released;
}

/* ================= I2C transfers ================= */

/* Wait for an ISR flag. Fails on NACK, bus error, lost arbitration, timeout.
 * Uses the 1 ms SysTick set up by LL_Init1msTick(), no interrupt needed. */
static bool I2C_WaitFlag(uint32_t flag)
{
    uint32_t ms = I2C_TIMEOUT_MS;
    (void)LL_SYSTICK_IsActiveCounterFlag();       /* clear old COUNTFLAG */

    for (;;) {
        uint32_t isr = INA_I2C->ISR;

        if (isr & (I2C_ISR_NACKF | I2C_ISR_BERR | I2C_ISR_ARLO)) {
            return false;
        }
        if (isr & flag) {
            return true;
        }
        if (LL_SYSTICK_IsActiveCounterFlag() && (--ms == 0U)) {
            return false;
        }
    }
}

static bool I2C_WaitNotBusy(void)
{
    uint32_t ms = I2C_TIMEOUT_MS;
    (void)LL_SYSTICK_IsActiveCounterFlag();

    while (LL_I2C_IsActiveFlag_BUSY(INA_I2C)) {
        if (LL_SYSTICK_IsActiveCounterFlag() && (--ms == 0U)) {
            return false;
        }
    }
    return true;
}

static bool I2C_SendByte(uint8_t data)
{
    if (!I2C_WaitFlag(I2C_ISR_TXIS)) {
        return false;
    }
    LL_I2C_TransmitData8(INA_I2C, data);
    return true;
}

static bool I2C_ReceiveByte(uint8_t *data)
{
    if (!I2C_WaitFlag(I2C_ISR_RXNE)) {
        return false;
    }
    *data = LL_I2C_ReceiveData8(INA_I2C);
    return true;
}

static bool I2C_Finish(void)
{
    if (!I2C_WaitFlag(I2C_ISR_STOPF)) {
        return false;
    }
    LL_I2C_ClearFlag_STOP(INA_I2C);
    return true;
}

/* ================= INA226 ================= */

static bool INA_WriteReg(uint8_t reg, uint16_t value)
{
    bool ok = I2C_WaitNotBusy();

    if (ok) {
        LL_I2C_HandleTransfer(INA_I2C, INA_ADDR, LL_I2C_ADDRSLAVE_7BIT, 3U,
                              LL_I2C_MODE_AUTOEND, LL_I2C_GENERATE_START_WRITE);
        ok = I2C_SendByte(reg)
          && I2C_SendByte((uint8_t)(value >> 8))
          && I2C_SendByte((uint8_t)value)
          && I2C_Finish();
    }
    if (!ok) {
        (void)I2C_Recover();
    }
    return ok;
}

static bool INA_ReadReg(uint8_t reg, uint16_t *value)
{
    uint8_t hi = 0U, lo = 0U;
    bool ok = I2C_WaitNotBusy();

    if (ok) {
        /* set register pointer, no STOP */
        LL_I2C_HandleTransfer(INA_I2C, INA_ADDR, LL_I2C_ADDRSLAVE_7BIT, 1U,
                              LL_I2C_MODE_SOFTEND, LL_I2C_GENERATE_START_WRITE);
        ok = I2C_SendByte(reg) && I2C_WaitFlag(I2C_ISR_TC);
    }
    if (ok) {
        /* repeated START, read 2 bytes, MSB first */
        LL_I2C_HandleTransfer(INA_I2C, INA_ADDR, LL_I2C_ADDRSLAVE_7BIT, 2U,
                              LL_I2C_MODE_AUTOEND, LL_I2C_GENERATE_START_READ);
        ok = I2C_ReceiveByte(&hi) && I2C_ReceiveByte(&lo) && I2C_Finish();
    }

    if (ok) {
        *value = (uint16_t)(((uint16_t)hi << 8) | lo);
    } else {
        (void)I2C_Recover();
    }
    return ok;
}

static bool INA_Init(void)
{
    uint16_t id = 0U;

    /* stuck bus, e.g. MCU was reset in the middle of a read */
    if (!I2C_LinesHigh() || LL_I2C_IsActiveFlag_BUSY(INA_I2C)) {
        if (!I2C_Recover()) {
            return false;
        }
    }

    if (!INA_ReadReg(INA_REG_MFG_ID, &id) || (id != INA_MFG_ID)) {
        return false;
    }
    return INA_WriteReg(INA_REG_CONFIG, INA_CONFIG);
}

/* Reads the sensor and updates both display rows */
static bool INA_Update(void)
{
    uint16_t cfg, raw_shunt, raw_bus;

    /* If the INA226 lost power, its config is back to default: re-init */
    if (!INA_ReadReg(INA_REG_CONFIG, &cfg) || (cfg != INA_CONFIG)) {
        return false;
    }
    if (!INA_ReadReg(INA_REG_SHUNT, &raw_shunt) ||
        !INA_ReadReg(INA_REG_BUS, &raw_bus)) {
        return false;
    }

    float voltage = (float)raw_bus * BUS_LSB_V;
    Disp_SetFloat(ROW_VOLTAGE, voltage);

    int16_t shunt = (int16_t)raw_shunt;           /* two's complement */

    if ((shunt == INT16_MAX) || (shunt == INT16_MIN)) {
        Disp_SetFloat(ROW_CURRENT, DISP_OVERLOAD);
    } else {
        float current = (float)shunt * (SHUNT_LSB_V / SHUNT_OHM);
        current = (current - CURRENT_OFFSET_A) * CURRENT_GAIN;

        if ((current < CURRENT_DEADBAND_A) && (current > -CURRENT_DEADBAND_A)) {
            current = 0.0f;
        }
        Disp_SetFloat(ROW_CURRENT, current);
    }
    return true;
}

/* USER CODE END 0 */

/**
  * @brief  The application entry point.
  * @retval int
  */
int main(void)
{

  /* USER CODE BEGIN 1 */

  /* USER CODE END 1 */

  /* MCU Configuration--------------------------------------------------------*/

  /* Reset of all peripherals, Initializes the Flash interface and the Systick. */
  LL_APB2_GRP1_EnableClock(LL_APB2_GRP1_PERIPH_SYSCFG);
  LL_APB1_GRP1_EnableClock(LL_APB1_GRP1_PERIPH_PWR);

  /* SysTick_IRQn interrupt configuration */
  NVIC_SetPriority(SysTick_IRQn, 3);

  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* Configure the system clock */
  SystemClock_Config();

  /* USER CODE BEGIN SysInit */

  /* USER CODE END SysInit */

  /* Initialize all configured peripherals */
  MX_GPIO_Init();
  MX_TIM1_Init();
  MX_I2C2_Init();
  /* USER CODE BEGIN 2 */
  Disp_Init();
  
  LL_TIM_GenerateEvent_UPDATE(TIM1);
  LL_TIM_ClearFlag_UPDATE(TIM1);
  LL_TIM_EnableIT_UPDATE(TIM1);
  LL_TIM_EnableCounter(TIM1);
  
  bool ina_ready = false;
  LL_mDelay(10);                    /* let the 3v3 rail and INA226 settle */
  /* USER CODE END 2 */

  /* Infinite loop */
  /* USER CODE BEGIN WHILE */
  Disp_SetFloat(0, 0.0f);
  Disp_SetFloat(1, 0.0f);
  
  while (1)
  {
      if (!ina_ready) {
          ina_ready = INA_Init();   /* first data on the next pass */
          if (!ina_ready) {
              Disp_SetFloat(ROW_VOLTAGE, DISP_ERROR);
              Disp_SetFloat(ROW_CURRENT, DISP_ERROR);
          }
      } else {
          ina_ready = INA_Update();
          if (!ina_ready) {
              Disp_SetFloat(ROW_VOLTAGE, DISP_ERROR);
              Disp_SetFloat(ROW_CURRENT, DISP_ERROR);
          }
      }

      LL_mDelay(POLL_PERIOD_MS);    /* ~10 Hz */
    /* USER CODE END WHILE */

    /* USER CODE BEGIN 3 */
  }
  /* USER CODE END 3 */
}

/**
  * @brief System Clock Configuration
  * @retval None
  */
void SystemClock_Config(void)
{
  LL_FLASH_SetLatency(LL_FLASH_LATENCY_2);
  while(LL_FLASH_GetLatency() != LL_FLASH_LATENCY_2)
  {
  }

  /* HSI configuration and activation */
  LL_RCC_HSI_Enable();
  while(LL_RCC_HSI_IsReady() != 1)
  {
  }

  /* Main PLL configuration and activation */
  LL_RCC_PLL_ConfigDomain_SYS(LL_RCC_PLLSOURCE_HSI, LL_RCC_PLLM_DIV_1, 8, LL_RCC_PLLR_DIV_2);
  LL_RCC_PLL_Enable();
  LL_RCC_PLL_EnableDomain_SYS();
  while(LL_RCC_PLL_IsReady() != 1)
  {
  }

  /* Set AHB prescaler*/
  LL_RCC_SetAHBPrescaler(LL_RCC_SYSCLK_DIV_1);

  /* Sysclk activation on the main PLL */
  LL_RCC_SetSysClkSource(LL_RCC_SYS_CLKSOURCE_PLL);
  while(LL_RCC_GetSysClkSource() != LL_RCC_SYS_CLKSOURCE_STATUS_PLL)
  {
  }

  /* Set APB1 prescaler*/
  LL_RCC_SetAPB1Prescaler(LL_RCC_APB1_DIV_1);

  LL_Init1msTick(64000000);

  /* Update CMSIS variable (which can be updated also through SystemCoreClockUpdate function) */
  LL_SetSystemCoreClock(64000000);
}

/* USER CODE BEGIN 4 */

/* USER CODE END 4 */

/**
  * @brief  This function is executed in case of error occurrence.
  * @retval None
  */
void Error_Handler(void)
{
  /* USER CODE BEGIN Error_Handler_Debug */
  /* User can add his own implementation to report the HAL error return state */
  __disable_irq();
  while (1)
  {
  }
  /* USER CODE END Error_Handler_Debug */
}
#ifdef USE_FULL_ASSERT
/**
  * @brief  Reports the name of the source file and the source line number
  *         where the assert_param error has occurred.
  * @param  file: pointer to the source file name
  * @param  line: assert_param error line source number
  * @retval None
  */
void assert_failed(uint8_t *file, uint32_t line)
{
  /* USER CODE BEGIN 6 */
  /* User can add his own implementation to report the file name and line number,
     ex: printf("Wrong parameters value: file %s on line %d\r\n", file, line) */
  /* USER CODE END 6 */
}
#endif /* USE_FULL_ASSERT */
