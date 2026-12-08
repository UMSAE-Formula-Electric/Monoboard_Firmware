/**
 * @file test_healthrun.c
 * @brief Exercises Healthrun's testable collect/publish pipeline.
 */
#include <stddef.h>

#include "healthrun.h"
#include "healthrun_rtos.h"
#include "test_framework.h"

typedef struct {
    HealthReport collected;
    HealthReport published;
    IfStatus     collect_status;
    IfStatus     publish_status;
    unsigned int collect_calls;
    unsigned int publish_calls;
} FakeHealthrun;

static IfStatus fake_collect(void *ctx, HealthReport *out)
{
    FakeHealthrun *fake = (FakeHealthrun *)ctx;

    fake->collect_calls++;
    *out = fake->collected;
    return fake->collect_status;
}

static IfStatus fake_publish(void *ctx, const HealthReport *report)
{
    FakeHealthrun *fake = (FakeHealthrun *)ctx;

    fake->publish_calls++;
    fake->published = *report;
    return fake->publish_status;
}

static bool
fake_queue_read(const void *ctx, uint32_t *depth, uint32_t *peak_depth, uint32_t *capacity)
{
    (void)ctx;
    *depth      = 2U;
    *peak_depth = 4U;
    *capacity   = 8U;
    return true;
}

static HealthrunCtx make_context(FakeHealthrun *fake)
{
    HealthrunCtx ctx = {
        .stats_ctx     = fake,
        .collect       = fake_collect,
        .publisher_ctx = fake,
        .publish       = fake_publish,
        .ready         = false,
    };

    return ctx;
}

TEST(healthrun, init_rejects_missing_context_or_callbacks)
{
    HealthrunCtx ctx = {0};

    CHECK(healthrun_service_init(NULL) == IF_HW_FAULT);
    CHECK(healthrun_service_init(&ctx) == IF_HW_FAULT);
}

TEST(healthrun, step_collects_then_publishes_report)
{
    FakeHealthrun fake = {
        .collected =
            {
                .valid_metrics = HEALTH_REPORT_METRIC_UPTIME | HEALTH_REPORT_METRIC_DEADLINES
                                 | HEALTH_REPORT_METRIC_RESET_CAUSE,
                .uptime_ms                = 1000U,
                .idle_share_percent       = 72U,
                .worst_stack_margin_words = 48U,
                .deadline_miss_total      = 2U,
                .fault_count              = 1U,
                .reset_cause              = HEALTH_REPORT_RESET_WATCHDOG,
            },
        .collect_status = IF_OK,
        .publish_status = IF_OK,
    };
    HealthrunCtx ctx = make_context(&fake);

    CHECK(healthrun_task_step(&ctx) == IF_HW_FAULT);
    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_task_step(&ctx) == IF_OK);
    CHECK(fake.collect_calls == 1U);
    CHECK(fake.publish_calls == 1U);
    CHECK(fake.published.uptime_ms == fake.collected.uptime_ms);
    CHECK(fake.published.idle_share_percent == fake.collected.idle_share_percent);
    CHECK(fake.published.worst_stack_margin_words == fake.collected.worst_stack_margin_words);
    CHECK(fake.published.deadline_miss_total == fake.collected.deadline_miss_total);
    CHECK(fake.published.fault_count == fake.collected.fault_count);
    CHECK(fake.published.reset_cause == fake.collected.reset_cause);
    CHECK(fake.published.valid_metrics == fake.collected.valid_metrics);
}

TEST(healthrun, collect_only_retains_latest_valid_report_without_publishing)
{
    FakeHealthrun fake = {
        .collected      = {.uptime_ms = 2500U},
        .collect_status = IF_OK,
        .publish_status = IF_OK,
    };
    HealthrunCtx ctx    = make_context(&fake);
    HealthReport report = {0};

    ctx.publish       = NULL;
    ctx.publisher_ctx = NULL;
    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_copy_latest_report(&ctx, &report) == IF_BUSY);
    CHECK(healthrun_collect_report(&ctx) == IF_OK);
    CHECK(healthrun_copy_latest_report(&ctx, &report) == IF_OK);
    CHECK(report.uptime_ms == 2500U);
    CHECK(fake.publish_calls == 0U);
    CHECK(healthrun_get_last_status(&ctx) == IF_OK);

    fake.collected.uptime_ms = 3000U;
    fake.collect_status      = IF_TIMEOUT;
    CHECK(healthrun_collect_report(&ctx) == IF_TIMEOUT);
    CHECK(healthrun_copy_latest_report(&ctx, &report) == IF_OK);
    CHECK(report.uptime_ms == 2500U);
    CHECK(healthrun_get_last_status(&ctx) == IF_TIMEOUT);
}

TEST(healthrun, collection_sets_stack_idle_and_queue_capacity_warnings)
{
    FakeHealthrun fake = {
        .collected =
            {
                .valid_metrics      = HEALTH_REPORT_METRIC_STACK | HEALTH_REPORT_METRIC_IDLE_SHARE,
                .idle_share_percent = HEALTHRUN_IDLE_WARNING_PERCENT - 1U,
                .task_count         = 1U,
                .tasks              = {{
                                 .stack_high_water_words = HEALTHRUN_STACK_WARNING_WORDS - 1U,
                                 .valid_metrics          = HEALTH_TASK_METRIC_STACK,
                }},
                .queue_count        = 1U,
                .queues             = {{
                                .peak_depth = 8U,
                                .capacity   = 8U,
                }},
            },
        .collect_status = IF_OK,
        .publish_status = IF_OK,
    };
    HealthrunCtx ctx    = make_context(&fake);
    HealthReport report = {0};

    ctx.publish = NULL;
    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_collect_report(&ctx) == IF_OK);
    CHECK(healthrun_copy_latest_report(&ctx, &report) == IF_OK);
    CHECK((report.warnings & HEALTH_REPORT_WARNING_LOW_STACK) != 0U);
    CHECK((report.warnings & HEALTH_REPORT_WARNING_LOW_IDLE_SHARE) != 0U);
    CHECK((report.warnings & HEALTH_REPORT_WARNING_QUEUE_CAPACITY) != 0U);
    CHECK((report.tasks[0].warnings & HEALTH_TASK_WARNING_LOW_STACK) != 0U);
    CHECK((report.queues[0].warnings & HEALTH_QUEUE_WARNING_CAPACITY) != 0U);
    CHECK((report.valid_metrics & HEALTH_REPORT_METRIC_FAULT_COUNT) == 0U);
}

TEST(healthrun, threshold_boundaries_do_not_warn)
{
    FakeHealthrun fake = {
        .collected =
            {
                .valid_metrics      = HEALTH_REPORT_METRIC_STACK | HEALTH_REPORT_METRIC_IDLE_SHARE,
                .idle_share_percent = HEALTHRUN_IDLE_WARNING_PERCENT,
                .task_count         = 1U,
                .tasks              = {{
                                 .stack_high_water_words = HEALTHRUN_STACK_WARNING_WORDS,
                                 .valid_metrics          = HEALTH_TASK_METRIC_STACK,
                }},
                .queue_count        = 1U,
                .queues             = {{
                                .peak_depth = 7U,
                                .capacity   = 8U,
                }},
            },
        .collect_status = IF_OK,
        .publish_status = IF_OK,
    };
    HealthrunCtx ctx    = make_context(&fake);
    HealthReport report = {0};

    ctx.publish = NULL;
    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_collect_report(&ctx) == IF_OK);
    CHECK(healthrun_copy_latest_report(&ctx, &report) == IF_OK);
    CHECK(report.warnings == 0U);
}

TEST(healthrun, collection_error_is_returned_without_publishing)
{
    FakeHealthrun fake = {
        .collect_status = IF_TIMEOUT,
        .publish_status = IF_OK,
    };
    HealthrunCtx ctx = make_context(&fake);

    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_task_step(&ctx) == IF_TIMEOUT);
    CHECK(fake.collect_calls == 1U);
    CHECK(fake.publish_calls == 0U);
}

TEST(healthrun, publish_error_is_returned)
{
    FakeHealthrun fake = {
        .collect_status = IF_OK,
        .publish_status = IF_BUSY,
    };
    HealthrunCtx ctx = make_context(&fake);

    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_task_step(&ctx) == IF_BUSY);
    CHECK(fake.publish_calls == 1U);
}

TEST(healthrun, report_exceeding_fixed_capacity_is_not_published)
{
    FakeHealthrun fake = {
        .collected      = {.task_count = HEALTH_REPORT_MAX_TASKS + 1U},
        .collect_status = IF_OK,
        .publish_status = IF_OK,
    };
    HealthrunCtx ctx = make_context(&fake);

    CHECK(healthrun_service_init(&ctx) == IF_OK);
    CHECK(healthrun_task_step(&ctx) == IF_HW_FAULT);
    CHECK(fake.collect_calls == 1U);
    CHECK(fake.publish_calls == 0U);
}

TEST(healthrun, rtos_provider_registers_reset_cause_and_queue_sources)
{
    HealthrunRtosProvider provider;

    healthrun_rtos_provider_init(&provider, WDG_RESET_CAUSE_WATCHDOG);
    CHECK(provider.reset_cause == HEALTH_REPORT_RESET_WATCHDOG);
    CHECK(healthrun_rtos_register_queue(&provider, "can_tx", fake_queue_read, NULL) == IF_OK);
    CHECK(healthrun_rtos_register_queue(&provider, "can_tx", fake_queue_read, NULL) == IF_BUSY);
    CHECK(provider.queue_count == 1U);
}
