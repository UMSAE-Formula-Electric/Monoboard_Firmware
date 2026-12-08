/**
 * @file main_desktop.c
 * @brief Desktop simulation composition root (see ARCHITECTURE.md).
 *
 * The host-side sibling of main_stm32.c: the same layers, wired to the
 * *_fake drivers instead of the *_stm32 ones, running on the FreeRTOS
 * POSIX port. It creates real tasks with real (static) allocation and
 * starts the real scheduler, so ordering, blocking and liveness bugs show
 * up on a laptop under gdb / ASan instead of on the car.
 *
 * Usage:
 *   monoboard_sim [--duration-ms N]
 *
 *   --duration-ms N  Run the scheduler for N ms of simulated (tick) time,
 *                    then end it and exit. 0 (the default) runs until
 *                    killed. CI uses a short duration as a smoke test.
 *
 * Exit status: 0 if the scheduler ran and every liveness probe saw CPU
 * time; 1 on a bad command line or a liveness failure.
 *
 * Output: human-readable lines on stdout, plus one machine-readable
 * "SIM_RESULT key=value ..." line at exit for scripts / CTest to match.
 *
 * KNOWN LIMITATION -- read before quoting any number from this program:
 * the POSIX port is NOT a timing model. Tasks are host threads, the tick is
 * a SIGALRM, and the host OS schedules everything underneath. The
 * simulation proves ordering, logic and liveness. It proves nothing about
 * WCET, jitter or interrupt latency.
 *
 * What is NOT here yet (seams marked below):
 *   - services: the service layer is still a stub (#32). Each service gets
 *     its init call + xTaskCreateStatic in rtos_system.c, shared with
 *     main_stm32.c and injected with the fakes from sim_drivers.
 *   - scenario scripting / trace output: drive the fakes' test-control
 *     surfaces (can_fake_inject_rx, adc_fake_push_sample, ...) from a
 *     stimulus task once there are services to observe.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"

#include "adc_fake.h"
#include "can_fake.h"
#include "can_router_service.h"
#include "gpio_fake.h"
#include "pwm_fake.h"
#include "rtos_system.h"
#include "usart_fake.h"
#include "wdg_fake.h"

/* -------------------------------------------------------------------------
 * Priorities and stacks for the sim-only tasks. Shared tasks: rtos_system.c.
 * ---------------------------------------------------------------------- */

/* Control task: highest application priority (below the timer daemon) so
 * a stuck application task can never keep it from ending the run. */
#define SIM_CTRL_PRIORITY ((UBaseType_t)(configMAX_PRIORITIES - 2U))

/* Liveness probe: lowest priority above idle. If it ever stops running,
 * something higher is hogging the CPU -- that is the failure it reports. */
#define SIM_PROBE_PRIORITY ((UBaseType_t)(tskIDLE_PRIORITY + 1U))

/* On the POSIX port each task runs on a host pthread with its own host
 * stack; this buffer only holds port bookkeeping, so the minimum is fine. */
#define SIM_STACK_WORDS ((configSTACK_DEPTH_TYPE)configMINIMAL_STACK_SIZE)

#define SIM_PROBE_PERIOD_MS  10U
#define SIM_CTRL_REPORT_MS   1000U
#define SIM_STRESS_BUSY_MS   150U
#define SIM_STRESS_PERIOD_MS 100U

/* -------------------------------------------------------------------------
 * Driver selection: the one place the desktop build names concrete drivers.
 * ---------------------------------------------------------------------- */

static const RtosSystemDrivers sim_drivers = {
    .adc        = &adc_fake,
    .main_can   = &main_can_fake,
    .sensor_can = &sensor_can_fake,
    .gpio       = &gpio_fake,
    .pwm        = &pwm_fake,
    .uart       = &usart_fake,
    .wdg        = &wdg_fake,
};

/* -------------------------------------------------------------------------
 * Run state. Written by tasks, read by main() only after the scheduler
 * has ended (vTaskEndScheduler hands control back to the main thread).
 * ---------------------------------------------------------------------- */

static uint32_t          sim_duration_ms;
static bool              sim_healthrun_stress;
static volatile uint32_t sim_probe_count;
static volatile uint32_t sim_ctrl_deadline_misses;
static volatile uint32_t sim_probe_deadline_misses;
static volatile uint32_t sim_stress_deadline_misses;
static volatile uint32_t sim_stress_work;

static StaticTask_t sim_ctrl_tcb;
static StackType_t  sim_ctrl_stack[SIM_STACK_WORDS];
static StaticTask_t sim_probe_tcb;
static StackType_t  sim_probe_stack[SIM_STACK_WORDS];
static StaticTask_t sim_stress_tcb;
static StackType_t  sim_stress_stack[SIM_STACK_WORDS];

/* -------------------------------------------------------------------------
 * Tasks
 * ---------------------------------------------------------------------- */

static void sim_probe_task(void *param)
{
    TickType_t wake            = xTaskGetTickCount();
    bool       first_iteration = true;

    (void)param;
    for (;;) {
        if (!first_iteration && ((TickType_t)(xTaskGetTickCount() - wake) > 0U)) {
            sim_probe_deadline_misses++;
        }
        sim_probe_count = sim_probe_count + 1U;
        (void)xTaskDelayUntil(&wake, pdMS_TO_TICKS(SIM_PROBE_PERIOD_MS));
        first_iteration = false;
    }
}

static void sim_healthrun_stress_task(void *param)
{
    TickType_t wake            = xTaskGetTickCount();
    bool       first_iteration = true;

    (void)param;
    for (;;) {
        TickType_t busy_start;

        if (!first_iteration && ((TickType_t)(xTaskGetTickCount() - wake) > 0U)) {
            sim_stress_deadline_misses++;
        }
        first_iteration = false;
        busy_start      = xTaskGetTickCount();
        while ((TickType_t)(xTaskGetTickCount() - busy_start) < pdMS_TO_TICKS(SIM_STRESS_BUSY_MS)) {
            sim_stress_work++;
        }
        vTaskDelay(pdMS_TO_TICKS(1U));
        (void)xTaskDelayUntil(&wake, pdMS_TO_TICKS(SIM_STRESS_PERIOD_MS));
    }
}

static void sim_ctrl_task(void *param)
{
    TickType_t wake            = xTaskGetTickCount();
    uint32_t   elapsed_ms      = 0U;
    bool       first_iteration = true;

    (void)param;
    for (;;) {
        if (!first_iteration && ((TickType_t)(xTaskGetTickCount() - wake) > 0U)) {
            sim_ctrl_deadline_misses++;
        }
        first_iteration  = false;
        uint32_t step_ms = SIM_CTRL_REPORT_MS;

        if ((sim_duration_ms != 0U) && ((sim_duration_ms - elapsed_ms) < step_ms)) {
            step_ms = sim_duration_ms - elapsed_ms;
        }
        (void)xTaskDelayUntil(&wake, pdMS_TO_TICKS(step_ms));
        elapsed_ms += step_ms;

        (void)printf("[sim] t=%lu ms probe=%lu\n", (unsigned long)elapsed_ms,
                     (unsigned long)sim_probe_count);
        (void)fflush(stdout);

        if ((sim_duration_ms != 0U) && (elapsed_ms >= sim_duration_ms)) {
            vTaskEndScheduler(); /* returns control to main() */
        }
    }
}

/* -------------------------------------------------------------------------
 * Composition
 * ---------------------------------------------------------------------- */

/* Put every driver into its power-on state so a run is reproducible. */
static void sim_reset_drivers(void)
{
    adc_fake_reset();
    can_fake_reset(&main_can_fake);
    can_fake_reset(&sensor_can_fake);
    gpio_fake_reset();
    pwm_fake_reset();
    usart_fake_reset();
    wdg_fake_reset();
}

static bool sim_create_sim_tasks(void)
{
    TaskHandle_t ctrl;
    TaskHandle_t probe;

    ctrl  = xTaskCreateStatic(sim_ctrl_task, "sim_ctrl", SIM_STACK_WORDS, NULL, SIM_CTRL_PRIORITY,
                              sim_ctrl_stack, &sim_ctrl_tcb);
    probe = xTaskCreateStatic(sim_probe_task, "sim_probe", SIM_STACK_WORDS, NULL,
                              SIM_PROBE_PRIORITY, sim_probe_stack, &sim_probe_tcb);
    if ((ctrl == NULL) || (probe == NULL)
        || !rtos_system_register_monitored_task(ctrl, &sim_ctrl_deadline_misses)
        || !rtos_system_register_monitored_task(probe, &sim_probe_deadline_misses)) {
        return false;
    }

    if (sim_healthrun_stress) {
        TaskHandle_t stress = xTaskCreateStatic(sim_healthrun_stress_task, "health_stress",
                                                SIM_STACK_WORDS, NULL, tskIDLE_PRIORITY + 1U,
                                                sim_stress_stack, &sim_stress_tcb);

        return (stress != NULL)
               && rtos_system_register_monitored_task(stress, &sim_stress_deadline_misses);
    }
    return true;
}

static void sim_usage(const char *prog)
{
    (void)fprintf(stderr, "usage: %s [--duration-ms N] [--healthrun-stress]\n", prog);
}

/* Returns false on a malformed command line. */
static bool sim_parse_args(int argc, char **argv)
{
    int i;

    for (i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--duration-ms") == 0) && ((i + 1) < argc)) {
            char         *end = NULL;
            unsigned long val;

            i++;
            val = strtoul(argv[i], &end, 10);
            if ((end == argv[i]) || (*end != '\0') || (argv[i][0] == '-') || (val > UINT32_MAX)) {
                return false;
            }
            sim_duration_ms = (uint32_t)val;
        } else if (strcmp(argv[i], "--healthrun-stress") == 0) {
            sim_healthrun_stress = true;
        } else {
            return false;
        }
    }
    return true;
}

/* -------------------------------------------------------------------------
 * FreeRTOS hooks required by FreeRTOSConfig.h (configCHECK_FOR_STACK_OVERFLOW).
 * Desktop-only and deliberately minimal; the shared hook set is #46.
 * ---------------------------------------------------------------------- */


int main(int argc, char **argv)
{
    if (!sim_parse_args(argc, argv)) {
        sim_usage(argv[0]);
        return 1;
    }

    sim_reset_drivers();

    if (!rtos_system_create(&sim_drivers, wdg_fake.read_and_clear_reset_cause())
        || !sim_create_sim_tasks()) {
        (void)fprintf(stderr, "[sim] FATAL: task creation failed\n");
        return 1;
    }

    (void)printf("[sim] starting scheduler (duration=%lu ms%s)\n", (unsigned long)sim_duration_ms,
                 (sim_duration_ms == 0U) ? ", run until killed" : "");
    (void)fflush(stdout);

    vTaskStartScheduler(); /* returns only after vTaskEndScheduler() */

    {
        HealthReport report;
        bool         queues_ready = false;
        bool         stress_ready = !sim_healthrun_stress;
        const bool   report_ready = (rtos_system_copy_latest_health_report(&report) == IF_OK)
                                  && (report.task_count > 0U)
                                  && ((report.valid_metrics & HEALTH_REPORT_METRIC_UPTIME) != 0U)
                                  && ((report.valid_metrics & HEALTH_REPORT_METRIC_STACK) != 0U);
        if (report_ready) {
            bool     main_queue_seen   = false;
            bool     sensor_queue_seen = false;
            uint32_t i;

            for (i = 0U; i < report.queue_count; i++) {
                if ((strcmp(report.queues[i].name, "can_main_tx") == 0)
                    && (report.queues[i].capacity == CAN_ROUTER_TX_QUEUE_DEPTH)) {
                    main_queue_seen = true;
                } else if ((strcmp(report.queues[i].name, "can_sensor_tx") == 0)
                           && (report.queues[i].capacity == CAN_ROUTER_TX_QUEUE_DEPTH)) {
                    sensor_queue_seen = true;
                }
            }
            queues_ready = main_queue_seen && sensor_queue_seen;

            if (sim_healthrun_stress) {
                for (i = 0U; i < report.task_count; i++) {
                    const HealthTaskReport *task = &report.tasks[i];

                    if ((strcmp(task->name, "health_stress") == 0)
                        && ((task->valid_metrics & HEALTH_TASK_METRIC_CPU) != 0U)
                        && (task->cpu_share_percent > 30U)
                        && ((task->valid_metrics & HEALTH_TASK_METRIC_DEADLINES) != 0U)
                        && (task->deadline_misses > 0U)) {
                        stress_ready = true;
                    }
                }
            }
        }
        const bool ok = (sim_probe_count > 0U) && report_ready && queues_ready && stress_ready
                        && (!sim_healthrun_stress || (sim_stress_work > 0U));

        (void)printf("SIM_RESULT status=%s duration_ms=%lu probe=%lu queues=%s stress=%s\n",
                     ok ? "pass" : "fail", (unsigned long)sim_duration_ms,
                     (unsigned long)sim_probe_count, queues_ready ? "pass" : "fail",
                     stress_ready ? "pass" : "fail");
        return ok ? 0 : 1;
    }
}
