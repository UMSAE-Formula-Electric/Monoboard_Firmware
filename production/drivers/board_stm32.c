/**
 * @file board_stm32.c
 * @brief STM32F446 board startup and clock verification.
 */

#include "board_stm32.h"

#include <stdbool.h>

#include "main.h"

/* The uploaded firmware uses the internal 16 MHz clock. */
#define BOARD_EXPECTS_HSE_PLL    false
#define BOARD_EXPECTED_SYSCLK_HZ 16000000U

typedef enum {
    CLOCK_POST_NOT_RUN = 0,
    CLOCK_POST_CONFIGURING,
    CLOCK_POST_OK,
    CLOCK_POST_HSI_NOT_READY,
    CLOCK_POST_HSE_NOT_READY,
    CLOCK_POST_PLL_NOT_LOCKED,
    CLOCK_POST_WRONG_PLL_INPUT,
    CLOCK_POST_WRONG_SOURCE,
    CLOCK_POST_WRONG_FREQUENCY,
    CLOCK_POST_SETUP_FAILED
} ClockPostResult;

/* You can inspect this variable in the debugger. */
static volatile ClockPostResult boot_clock_result = CLOCK_POST_NOT_RUN;

/* These are provided by the CubeMX-generated code. */
void                     SystemClock_Config(void);
extern TIM_HandleTypeDef htim6;

void TIM6_DAC_IRQHandler(void);

static ClockPostResult check_system_clock(void)
{
    uint32_t expected_source = RCC_SYSCLKSOURCE_STATUS_HSI;

    if (BOARD_EXPECTS_HSE_PLL) {
        /* Check that the external clock is ready. */
        if (__HAL_RCC_GET_FLAG(RCC_FLAG_HSERDY) == RESET) {
            return CLOCK_POST_HSE_NOT_READY;
        }

        /* Check that the PLL has locked. */
        if (__HAL_RCC_GET_FLAG(RCC_FLAG_PLLRDY) == RESET) {
            return CLOCK_POST_PLL_NOT_LOCKED;
        }

        /* Check that the PLL is using the external clock as its input. */
        if (__HAL_RCC_GET_PLL_OSCSOURCE() != RCC_PLLSOURCE_HSE) {
            return CLOCK_POST_WRONG_PLL_INPUT;
        }

        expected_source = RCC_SYSCLKSOURCE_STATUS_PLLCLK;
    } else {
        /* The current board configuration uses the internal clock. */
        if (__HAL_RCC_GET_FLAG(RCC_FLAG_HSIRDY) == RESET) {
            return CLOCK_POST_HSI_NOT_READY;
        }
    }

    /* Read which clock the STM32 actually selected. */
    if (__HAL_RCC_GET_SYSCLK_SOURCE() != expected_source) {
        return CLOCK_POST_WRONG_SOURCE;
    }

    /* Check the nominal frequency calculated from the clock settings. */
    if (HAL_RCC_GetSysClockFreq() != BOARD_EXPECTED_SYSCLK_HZ) {
        return CLOCK_POST_WRONG_FREQUENCY;
    }

    return CLOCK_POST_OK;
}

void cubemx_error_callback(void)
{
    /* CubeMX can enter Error_Handler() before clock setup finishes. */
    if (boot_clock_result == CLOCK_POST_CONFIGURING) {
        const ClockPostResult observed = check_system_clock();

        if (observed == CLOCK_POST_OK) {
            /* The clock registers look correct, but setup returned an error. */
            boot_clock_result = CLOCK_POST_SETUP_FAILED;
        } else {
            boot_clock_result = observed;
        }
    }
}

void board_stm32_init(void)
{
    (void)HAL_Init();

    boot_clock_result = CLOCK_POST_CONFIGURING;
    SystemClock_Config();

    boot_clock_result = check_system_clock();

    if (boot_clock_result != CLOCK_POST_OK) {
        Error_Handler();
    }
}

/* TIM6 provides the clock tick used by the STM32 HAL. */
void TIM6_DAC_IRQHandler(void)
{
    HAL_TIM_IRQHandler(&htim6);
}