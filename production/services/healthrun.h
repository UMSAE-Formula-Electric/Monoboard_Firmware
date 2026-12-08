/**
 * @file healthrun.h
 * @brief Testable Healthrun report pipeline and RTOS measurement contract.
 */
#ifndef HEALTHRUN_H
#define HEALTHRUN_H

#include <stdbool.h>
#include <stdint.h>

#include "health_report_types.h"
#include "if_status.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef HEALTHRUN_STACK_WARNING_WORDS
/** Initial warning threshold; override at build time after stack measurement. */
#    define HEALTHRUN_STACK_WARNING_WORDS 32U
#endif

#define HEALTHRUN_IDLE_WARNING_PERCENT 15U

/*
 * The scheduled task collects and retains the latest valid report. TODO(#38):
 * add a publisher, finish queue coverage as queues are added, and implement
 * fault-manager integration (#59). Threshold conditions are recorded as
 * report warning flags; fault_count remains invalid until the manager exists.
 * Publishing depends on logging service (#23); verify report size against its
 * queue.
 */

/**
 * Collects one report; implementations may use RTOS data or a desktop fake.
 * The callback runs in the Healthrun task; it must not allocate or block for
 * more than one tick. It must not write beyond the report's fixed capacities.
 */
typedef IfStatus (*HealthrunCollectFn)(void *ctx, HealthReport *out);

/**
 * Publishes a completed report through the selected output. The callback
 * runs in the Healthrun task; it must not allocate or block for more than
 * one tick. The report is context-owned storage and must be copied if the
 * publisher needs it after returning.
 */
typedef IfStatus (*HealthrunPublishFn)(void *ctx, const HealthReport *report);

/** Wiring for one Healthrun instance. Storage is owned by the composition root. */
typedef struct {
    void              *stats_ctx;
    HealthrunCollectFn collect;
    void              *publisher_ctx;
    HealthrunPublishFn publish;
    HealthReport       report_buffers[2];
    uint32_t           report_readers[2];
    uint32_t           active_report;
    IfStatus           last_status;
    bool               report_ready;
    bool               ready;
} HealthrunCtx;

/**
 * Validate and mark a Healthrun context ready. A publisher is optional until
 * the logging service is wired.
 * @return #IF_OK, or #IF_HW_FAULT if the context or collector is missing
 */
IfStatus healthrun_service_init(void *ctx);

/**
 * Collect and retain one complete report without publishing it.
 * The last successful report remains available if collection fails.
 */
IfStatus healthrun_collect_report(HealthrunCtx *ctx);

/** Copy the latest complete report; returns #IF_BUSY before the first one. */
IfStatus healthrun_copy_latest_report(HealthrunCtx *ctx, HealthReport *out);

/** Latest collection/publication status, for diagnostics and tests. */
IfStatus healthrun_get_last_status(const HealthrunCtx *ctx);

/**
 * Collect and publish one report. This logic has no FreeRTOS dependency so
 * tests can inject fake collection and publishing callbacks.
 * @return the first collection/publication error, or #IF_OK
 */
IfStatus healthrun_task_step(HealthrunCtx *ctx);

/** Periodic collect-only entry point used by rtos_system.c. */
void vHealthrunServiceStep(void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* HEALTHRUN_H */