/**
 * @file healthrun_rtos.h
 * @brief Static task registry and FreeRTOS measurement provider for Healthrun.
 */
#ifndef HEALTHRUN_RTOS_H
#define HEALTHRUN_RTOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "FreeRTOS.h"
#include "health_report_types.h"
#include "if_status.h"
#include "task.h"
#include "wdg_if.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    TaskHandle_t                handle;
    configRUN_TIME_COUNTER_TYPE previous_runtime;
    configRUN_TIME_COUNTER_TYPE current_runtime;
    configRUN_TIME_COUNTER_TYPE runtime_delta;
    volatile uint32_t          *deadline_misses;
    bool                        has_runtime_baseline;
} HealthrunTaskEntry;

/** Read a queue's current/high-water depth and fixed capacity. */
typedef bool (*HealthrunQueueReadFn)(const void *ctx,
                                     uint32_t   *depth,
                                     uint32_t   *peak_depth,
                                     uint32_t   *capacity);

typedef struct {
    char                 name[HEALTH_REPORT_NAME_LENGTH];
    const void          *ctx;
    HealthrunQueueReadFn read;
} HealthrunQueueEntry;

typedef struct {
    HealthrunTaskEntry     tasks[HEALTH_REPORT_MAX_TASKS];
    uint32_t               task_count;
    HealthrunQueueEntry    queues[HEALTH_REPORT_MAX_QUEUES];
    uint32_t               queue_count;
    HealthReportResetCause reset_cause;
} HealthrunRtosProvider;

void healthrun_rtos_provider_init(HealthrunRtosProvider *provider, WdgResetCause reset_cause);

IfStatus healthrun_rtos_register_task(HealthrunRtosProvider *provider,
                                      TaskHandle_t           task,
                                      volatile uint32_t     *deadline_misses);

IfStatus healthrun_rtos_register_queue(HealthrunRtosProvider *provider,
                                       const char            *name,
                                       HealthrunQueueReadFn   read,
                                       const void            *ctx);

IfStatus healthrun_rtos_collect(void *ctx, HealthReport *out);

#ifdef __cplusplus
}
#endif

#endif /* HEALTHRUN_RTOS_H */
