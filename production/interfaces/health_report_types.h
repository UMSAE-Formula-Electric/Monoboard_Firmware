/**
 * @file health_report_types.h
 * @brief Fixed-size, transport-independent Healthrun report types.
 */
#ifndef HEALTH_REPORT_TYPES_H
#define HEALTH_REPORT_TYPES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Current compositions have at most 12 tasks including kernel tasks. Keep
 * spare capacity, and fail collection rather than silently truncating. */
#define HEALTH_REPORT_MAX_TASKS   16U
#define HEALTH_REPORT_MAX_QUEUES  16U
#define HEALTH_REPORT_NAME_LENGTH 16U

#define HEALTH_REPORT_METRIC_UPTIME      (1UL << 0)
#define HEALTH_REPORT_METRIC_STACK       (1UL << 1)
#define HEALTH_REPORT_METRIC_IDLE_SHARE  (1UL << 2)
#define HEALTH_REPORT_METRIC_DEADLINES   (1UL << 3)
#define HEALTH_REPORT_METRIC_QUEUES      (1UL << 4)
#define HEALTH_REPORT_METRIC_RESET_CAUSE (1UL << 5)
#define HEALTH_REPORT_METRIC_FAULT_COUNT (1UL << 6)

#define HEALTH_TASK_METRIC_STACK     (1UL << 0)
#define HEALTH_TASK_METRIC_CPU       (1UL << 1)
#define HEALTH_TASK_METRIC_DEADLINES (1UL << 2)

#define HEALTH_REPORT_WARNING_LOW_STACK      (1UL << 0)
#define HEALTH_REPORT_WARNING_LOW_IDLE_SHARE (1UL << 1)
#define HEALTH_REPORT_WARNING_QUEUE_CAPACITY (1UL << 2)

#define HEALTH_TASK_WARNING_LOW_STACK (1UL << 0)
#define HEALTH_QUEUE_WARNING_CAPACITY (1UL << 0)

/** Reset cause values reported independently of a concrete watchdog driver. */
typedef enum {
    HEALTH_REPORT_RESET_UNKNOWN = 0,
    HEALTH_REPORT_RESET_POWER_ON,
    HEALTH_REPORT_RESET_PIN,
    HEALTH_REPORT_RESET_WATCHDOG,
    HEALTH_REPORT_RESET_SOFTWARE,
} HealthReportResetCause;

/** One task's measurements for a HealthReport. Percent values are 0-100. */
typedef struct {
    char     name[HEALTH_REPORT_NAME_LENGTH];
    uint32_t stack_high_water_words;
    uint32_t cpu_share_percent;
    uint32_t deadline_misses;
    uint32_t valid_metrics;
    uint32_t warnings;
} HealthTaskReport;

/**
 * One queue's current and peak depth, measured in queue items. The peak is
 * retained by the queue owner; capacity is its fixed maximum depth.
 */
typedef struct {
    char     name[HEALTH_REPORT_NAME_LENGTH];
    uint32_t depth;
    uint32_t peak_depth;
    uint32_t capacity;
    uint32_t warnings;
} HealthQueueReport;

/**
 * One complete fixed-size system health snapshot.
 *
 * Collectors must check task_count and queue_count against the capacities
 * above before filling the arrays. If capacity is exceeded, report an error;
 * do not truncate the snapshot.
 */
typedef struct {
    uint32_t               valid_metrics;
    uint32_t               warnings;
    uint32_t               uptime_ms;
    uint32_t               idle_share_percent;
    uint32_t               worst_stack_margin_words;
    uint32_t               deadline_miss_total;
    uint32_t               fault_count; /* valid only when the fault-count metric bit is set */
    HealthReportResetCause reset_cause;
    uint32_t               task_count;
    HealthTaskReport       tasks[HEALTH_REPORT_MAX_TASKS];
    uint32_t               queue_count;
    HealthQueueReport      queues[HEALTH_REPORT_MAX_QUEUES];
} HealthReport;

#ifdef __cplusplus
}
#endif

#endif /* HEALTH_REPORT_TYPES_H */
