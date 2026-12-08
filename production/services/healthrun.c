/**
 * @file healthrun.c
 * @brief Healthrun's provider-to-publisher step.
 */
#include "healthrun.h"

#include <stddef.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

static void evaluate_report_warnings(HealthReport *report)
{
    uint32_t i;

    for (i = 0U; i < report->task_count; i++) {
        HealthTaskReport *task = &report->tasks[i];

        if (((task->valid_metrics & HEALTH_TASK_METRIC_STACK) != 0U)
            && (task->stack_high_water_words < HEALTHRUN_STACK_WARNING_WORDS)) {
            task->warnings |= HEALTH_TASK_WARNING_LOW_STACK;
            report->warnings |= HEALTH_REPORT_WARNING_LOW_STACK;
        }
    }

    if (((report->valid_metrics & HEALTH_REPORT_METRIC_IDLE_SHARE) != 0U)
        && (report->idle_share_percent < HEALTHRUN_IDLE_WARNING_PERCENT)) {
        report->warnings |= HEALTH_REPORT_WARNING_LOW_IDLE_SHARE;
    }

    for (i = 0U; i < report->queue_count; i++) {
        HealthQueueReport *queue = &report->queues[i];

        if ((queue->capacity > 0U) && (queue->peak_depth >= queue->capacity)) {
            queue->warnings |= HEALTH_QUEUE_WARNING_CAPACITY;
            report->warnings |= HEALTH_REPORT_WARNING_QUEUE_CAPACITY;
        }
    }
}

static void set_last_status(HealthrunCtx *ctx, IfStatus status)
{
    taskENTER_CRITICAL();
    ctx->last_status = status;
    taskEXIT_CRITICAL();
}

static const HealthReport *acquire_latest_report(HealthrunCtx *ctx, uint32_t *index)
{
    const HealthReport *report = NULL;

    taskENTER_CRITICAL();
    if (ctx->report_ready && (ctx->report_readers[ctx->active_report] < UINT32_MAX)) {
        *index = ctx->active_report;
        ctx->report_readers[*index]++;
        report = &ctx->report_buffers[*index];
    }
    taskEXIT_CRITICAL();
    return report;
}

static void release_report(HealthrunCtx *ctx, uint32_t index)
{
    taskENTER_CRITICAL();
    ctx->report_readers[index]--;
    taskEXIT_CRITICAL();
}

IfStatus healthrun_service_init(void *ctx)
{
    HealthrunCtx *svc = (HealthrunCtx *)ctx;

    if (svc == NULL) {
        return IF_HW_FAULT;
    }

    svc->ready = false;
    if (svc->collect == NULL) {
        return IF_HW_FAULT;
    }

    svc->active_report     = 0U;
    svc->report_readers[0] = 0U;
    svc->report_readers[1] = 0U;
    svc->report_ready      = false;
    svc->last_status       = IF_OK;
    svc->ready             = true;
    return IF_OK;
}

IfStatus healthrun_collect_report(HealthrunCtx *ctx)
{
    HealthReport *report;
    uint32_t      write_index;
    IfStatus      status;

    if ((ctx == NULL) || !ctx->ready || (ctx->collect == NULL)) {
        return IF_HW_FAULT;
    }

    taskENTER_CRITICAL();
    write_index = ctx->report_ready ? (ctx->active_report ^ 1U) : 0U;
    if (ctx->report_readers[write_index] != 0U) {
        taskEXIT_CRITICAL();
        set_last_status(ctx, IF_BUSY);
        return IF_BUSY;
    }
    report = &ctx->report_buffers[write_index];
    taskEXIT_CRITICAL();

    (void)memset(report, 0, sizeof(*report));
    status = ctx->collect(ctx->stats_ctx, report);
    if (status != IF_OK) {
        set_last_status(ctx, status);
        return status;
    }

    if ((report->task_count > HEALTH_REPORT_MAX_TASKS)
        || (report->queue_count > HEALTH_REPORT_MAX_QUEUES)) {
        set_last_status(ctx, IF_HW_FAULT);
        return IF_HW_FAULT;
    }

    evaluate_report_warnings(report);

    taskENTER_CRITICAL();
    ctx->active_report = write_index;
    ctx->report_ready  = true;
    ctx->last_status   = IF_OK;
    taskEXIT_CRITICAL();
    return IF_OK;
}

IfStatus healthrun_copy_latest_report(HealthrunCtx *ctx, HealthReport *out)
{
    const HealthReport *report;
    uint32_t            index;

    if ((ctx == NULL) || (out == NULL) || !ctx->ready) {
        return IF_HW_FAULT;
    }

    report = acquire_latest_report(ctx, &index);
    if (report == NULL) {
        return IF_BUSY;
    }

    *out = *report;
    release_report(ctx, index);
    return IF_OK;
}

IfStatus healthrun_get_last_status(const HealthrunCtx *ctx)
{
    IfStatus status;

    if (ctx == NULL) {
        return IF_HW_FAULT;
    }

    taskENTER_CRITICAL();
    status = ctx->last_status;
    taskEXIT_CRITICAL();
    return status;
}

IfStatus healthrun_task_step(HealthrunCtx *ctx)
{
    const HealthReport *report;
    uint32_t            index;
    IfStatus            status;

    if ((ctx == NULL) || !ctx->ready || (ctx->collect == NULL) || (ctx->publish == NULL)) {
        return IF_HW_FAULT;
    }

    status = healthrun_collect_report(ctx);
    if (status != IF_OK) {
        return status;
    }

    report = acquire_latest_report(ctx, &index);
    if (report == NULL) {
        set_last_status(ctx, IF_BUSY);
        return IF_BUSY;
    }
    status = ctx->publish(ctx->publisher_ctx, report);
    release_report(ctx, index);
    set_last_status(ctx, status);
    return status;
}

void vHealthrunServiceStep(void *ctx)
{
    (void)healthrun_collect_report((HealthrunCtx *)ctx);
}