/**
 * @file rtos_system.h
 * @brief The RTOS object graph shared by every executable that runs the
 * scheduler (see ARCHITECTURE.md, Composition Root).
 *
 * main_stm32.c and main_desktop.c each pick concrete drivers and pass them
 * in here. Everything else -- queues, tasks, priorities, stack sizes -- is
 * defined once in rtos_system.c, so the target and the simulation cannot
 * drift apart.
 */
#ifndef RTOS_SYSTEM_H
#define RTOS_SYSTEM_H

#include <stdbool.h>

#include "FreeRTOS.h"
#include "adc_if.h"
#include "can_if.h"
#include "gpio_if.h"
#include "health_report_types.h"
#include "pwm_if.h"
#include "task.h"
#include "uart_if.h"
#include "wdg_if.h"

/** The concrete driver behind each interface, chosen by the calling main. */
typedef struct {
    const AdcIf  *adc;
    const CanIf  *main_can;   /* main vehicle bus */
    const CanIf  *sensor_can; /* sensor bus */
    const GpioIf *gpio;
    const PwmIf  *pwm;
    const UartIf *uart;
    const WdgIf  *wdg;
} RtosSystemDrivers;

/**
 * Create every shared queue and task. Does not start the scheduler; the
 * caller does that, because only it knows what must run first.
 * @param drivers  driver set to inject into the services; must outlive the
 *                 tasks
 * @param reset_cause reset cause captured during boot
 * @return true if every object was created
 */
bool rtos_system_create(const RtosSystemDrivers *drivers, WdgResetCause reset_cause);

/** Register an executable-specific task created by a composition root. */
bool rtos_system_register_monitored_task(TaskHandle_t task, volatile uint32_t *deadline_misses);

/** Copy the latest complete Healthrun snapshot from the shared system context. */
IfStatus rtos_system_copy_latest_health_report(HealthReport *out);

#endif /* RTOS_SYSTEM_H */
