/**
 * @file healthrun_rtos.c
 * @brief FreeRTOS-backed stack and runtime-share collection for Healthrun.
 */
#include "healthrun_rtos.h"

#include <stddef.h>
#include <string.h>

#include "time_if.h"
#include "timers.h"

static HealthReportResetCause report_reset_cause(WdgResetCause cause)
{
    switch (cause) {
        case WDG_RESET_CAUSE_POWER_ON:
            return HEALTH_REPORT_RESET_POWER_ON;
        case WDG_RESET_CAUSE_PIN:
            return HEALTH_REPORT_RESET_PIN;
        case WDG_RESET_CAUSE_WATCHDOG:
            return HEALTH_REPORT_RESET_WATCHDOG;
        case WDG_RESET_CAUSE_SOFTWARE:
            return HEALTH_REPORT_RESET_SOFTWARE;
        case WDG_RESET_CAUSE_UNKNOWN:
        default:
            return HEALTH_REPORT_RESET_UNKNOWN;
    }
}

static bool copy_task_name(char destination[HEALTH_REPORT_NAME_LENGTH], const char *source)
{
    size_t i;

    if (source == NULL) {
        return false;
    }

    for (i = 0U; (i + 1U) < HEALTH_REPORT_NAME_LENGTH && source[i] != '\0'; i++) {
        destination[i] = source[i];
    }
    destination[i] = '\0';
    return true;
}

void healthrun_rtos_provider_init(HealthrunRtosProvider *provider, WdgResetCause reset_cause)
{
    if (provider != NULL) {
        (void)memset(provider, 0, sizeof(*provider));
        provider->reset_cause = report_reset_cause(reset_cause);
    }
}

IfStatus healthrun_rtos_register_task(HealthrunRtosProvider *provider,
                                      TaskHandle_t           task,
                                      volatile uint32_t     *deadline_misses)
{
    uint32_t i;

    if ((provider == NULL) || (task == NULL)) {
        return IF_HW_FAULT;
    }
    if (provider->task_count > HEALTH_REPORT_MAX_TASKS) {
        return IF_HW_FAULT;
    }

    for (i = 0U; i < provider->task_count; i++) {
        if (provider->tasks[i].handle == task) {
            if ((provider->tasks[i].deadline_misses != NULL) && (deadline_misses != NULL)
                && (provider->tasks[i].deadline_misses != deadline_misses)) {
                return IF_HW_FAULT;
            }
            if (provider->tasks[i].deadline_misses == NULL) {
                provider->tasks[i].deadline_misses = deadline_misses;
            }
            return IF_OK;
        }
    }

    if (provider->task_count >= HEALTH_REPORT_MAX_TASKS) {
        return IF_HW_FAULT;
    }

    provider->tasks[provider->task_count].handle          = task;
    provider->tasks[provider->task_count].deadline_misses = deadline_misses;
    provider->task_count++;
    return IF_OK;
}

IfStatus healthrun_rtos_register_queue(HealthrunRtosProvider *provider,
                                       const char            *name,
                                       HealthrunQueueReadFn   read,
                                       const void            *ctx)
{
    uint32_t i;
    size_t   name_length = 0U;

    if ((provider == NULL) || (name == NULL) || (read == NULL)
        || (provider->queue_count > HEALTH_REPORT_MAX_QUEUES)) {
        return IF_HW_FAULT;
    }

    while ((name_length < HEALTH_REPORT_NAME_LENGTH) && (name[name_length] != '\0')) {
        name_length++;
    }
    if ((name_length == 0U) || (name_length >= HEALTH_REPORT_NAME_LENGTH)) {
        return IF_HW_FAULT;
    }

    for (i = 0U; i < provider->queue_count; i++) {
        if (strcmp(provider->queues[i].name, name) == 0) {
            return IF_BUSY;
        }
    }
    if (provider->queue_count >= HEALTH_REPORT_MAX_QUEUES) {
        return IF_HW_FAULT;
    }

    (void)memcpy(provider->queues[provider->queue_count].name, name, name_length + 1U);
    provider->queues[provider->queue_count].ctx  = ctx;
    provider->queues[provider->queue_count].read = read;
    provider->queue_count++;
    return IF_OK;
}

static IfStatus register_kernel_tasks(HealthrunRtosProvider *provider, TaskHandle_t *idle_task)
{
    TaskHandle_t idle  = xTaskGetIdleTaskHandle();
    TaskHandle_t timer = xTimerGetTimerDaemonTaskHandle();

    *idle_task = idle;
    if ((idle != NULL) && (healthrun_rtos_register_task(provider, idle, NULL) != IF_OK)) {
        return IF_HW_FAULT;
    }
    if ((timer != NULL) && (healthrun_rtos_register_task(provider, timer, NULL) != IF_OK)) {
        return IF_HW_FAULT;
    }
    return IF_OK;
}

static uint32_t percent_of_total(configRUN_TIME_COUNTER_TYPE runtime,
                                 configRUN_TIME_COUNTER_TYPE total_runtime)
{
    uint64_t percent = ((uint64_t)runtime * 100U) / (uint64_t)total_runtime;

    if (percent > 100U) {
        percent = 100U;
    }
    return (uint32_t)percent;
}

IfStatus healthrun_rtos_collect(void *ctx, HealthReport *out)
{
    HealthrunRtosProvider      *provider  = (HealthrunRtosProvider *)ctx;
    TaskHandle_t                idle_task = NULL;
    uint32_t                    i;
    configRUN_TIME_COUNTER_TYPE total_runtime   = 0U;
    bool                        all_cpu_valid   = true;
    bool                        deadlines_valid = false;

    if ((provider == NULL) || (out == NULL)) {
        return IF_HW_FAULT;
    }

    if (provider->task_count > HEALTH_REPORT_MAX_TASKS) {
        return IF_HW_FAULT;
    }
    if (provider->queue_count > HEALTH_REPORT_MAX_QUEUES) {
        return IF_HW_FAULT;
    }
    (void)memset(out, 0, sizeof(*out));
    if (register_kernel_tasks(provider, &idle_task) != IF_OK) {
        return IF_HW_FAULT;
    }

    out->uptime_ms                = now_ms();
    out->valid_metrics            = HEALTH_REPORT_METRIC_UPTIME | HEALTH_REPORT_METRIC_STACK;
    out->task_count               = provider->task_count;
    out->worst_stack_margin_words = UINT32_MAX;
    out->reset_cause              = provider->reset_cause;
    if (provider->reset_cause != HEALTH_REPORT_RESET_UNKNOWN) {
        out->valid_metrics |= HEALTH_REPORT_METRIC_RESET_CAUSE;
    }

    for (i = 0U; i < provider->task_count; i++) {
        HealthrunTaskEntry *entry       = &provider->tasks[i];
        HealthTaskReport   *task_report = &out->tasks[i];
        const char         *name        = pcTaskGetName(entry->handle);
        uint32_t            stack_margin;

        if (!copy_task_name(task_report->name, name)) {
            return IF_HW_FAULT;
        }

        stack_margin                        = (uint32_t)uxTaskGetStackHighWaterMark2(entry->handle);
        task_report->stack_high_water_words = stack_margin;
        task_report->valid_metrics          = HEALTH_TASK_METRIC_STACK;
        if (stack_margin < out->worst_stack_margin_words) {
            out->worst_stack_margin_words = stack_margin;
        }

        if (entry->deadline_misses != NULL) {
            task_report->deadline_misses = *entry->deadline_misses;
            task_report->valid_metrics |= HEALTH_TASK_METRIC_DEADLINES;
            out->deadline_miss_total += task_report->deadline_misses;
            deadlines_valid = true;
        }

        entry->current_runtime = ulTaskGetRunTimeCounter(entry->handle);
        if (entry->has_runtime_baseline) {
            entry->runtime_delta = (configRUN_TIME_COUNTER_TYPE)(entry->current_runtime
                                                                 - entry->previous_runtime);
            total_runtime = (configRUN_TIME_COUNTER_TYPE)(total_runtime + entry->runtime_delta);
        } else {
            all_cpu_valid = false;
        }
    }

    if (provider->task_count == 0U) {
        out->worst_stack_margin_words = 0U;
    }

    if (deadlines_valid) {
        out->valid_metrics |= HEALTH_REPORT_METRIC_DEADLINES;
    }

    if (all_cpu_valid && (total_runtime > 0U)) {
        bool idle_cpu_valid = false;

        for (i = 0U; i < provider->task_count; i++) {
            const HealthrunTaskEntry *entry       = &provider->tasks[i];
            HealthTaskReport         *task_report = &out->tasks[i];

            task_report->cpu_share_percent = percent_of_total(entry->runtime_delta, total_runtime);
            task_report->valid_metrics |= HEALTH_TASK_METRIC_CPU;
            if (entry->handle == idle_task) {
                out->idle_share_percent = task_report->cpu_share_percent;
                idle_cpu_valid          = true;
            }
        }
        if (idle_cpu_valid) {
            out->valid_metrics |= HEALTH_REPORT_METRIC_IDLE_SHARE;
        }
    }

    for (i = 0U; i < provider->task_count; i++) {
        provider->tasks[i].previous_runtime     = provider->tasks[i].current_runtime;
        provider->tasks[i].has_runtime_baseline = true;
    }

    out->queue_count = provider->queue_count;
    for (i = 0U; i < provider->queue_count; i++) {
        const HealthrunQueueEntry *entry = &provider->queues[i];
        HealthQueueReport         *queue = &out->queues[i];

        if (!entry->read(entry->ctx, &queue->depth, &queue->peak_depth, &queue->capacity)
            || (queue->capacity == 0U) || (queue->depth > queue->capacity)
            || (queue->peak_depth > queue->capacity) || (queue->peak_depth < queue->depth)) {
            return IF_HW_FAULT;
        }
        (void)memcpy(queue->name, entry->name, sizeof(queue->name));
    }
    if (provider->queue_count > 0U) {
        out->valid_metrics |= HEALTH_REPORT_METRIC_QUEUES;
    }

    return IF_OK;
}
