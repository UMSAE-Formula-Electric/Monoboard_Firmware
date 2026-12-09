/**
 * @file rtos_system.c
 * @brief The one place queues, tasks, priorities and stack sizes are set.
 *
 * Compiled into both the firmware and the desktop simulation, so a change
 * here reaches both. Keep it platform-neutral: no *_stm32.h, no *_fake.h,
 * no HAL. Drivers only arrive through RtosSystemDrivers; the desktop build
 * fails if a target-only header gets included here.
 *
 * Executable-specific tasks stay in their own main (the sim's control and
 * probe tasks).
 *
 * Adding a periodic service:
 *   1. Priority, period and stack: add XXX_* below.
 *   2. Storage: add a file-scope StaticTask_t and StackType_t array, the
 *      service's context struct, and a StaticQueue_t and item buffer for
 *      each queue it owns.
 *   3. Wiring: in rtos_system_create(), set the context's drivers (and
 *      queues) from @p drivers, then add a PeriodicTask below pointing at
 *      the context, and its xTaskCreateStatic() call. Create any queues at
 *      the top of that function, before the tasks using them. If the
 *      service needs its drivers brought up, give it an init hook returning
 *      IfStatus (see boot_service_init()): hooks run in the task, with the
 *      scheduler live, so HAL timeouts tick, and a failure asserts.
 */
#include "rtos_system.h"

#include <stddef.h>
#include <stdint.h>

#include "FreeRTOS.h"
#include "boot_service.h"
#include "can_ids.h"
#include "can_router_service.h"
#include "cli_service.h"
#include "healthrun.h"
#include "healthrun_rtos.h"
#include "service_stubs.h"
#include "task.h"

/* -------------------------------------------------------------------------
 * Priorities and stack sizes: all of them, for schedulability review.
 * Highest application priority is configMAX_PRIORITIES - 2; the timer
 * daemon sits above it.
 *
 * Priorities follow the starting order in #24. Equal priorities time-slice.
 * Periods come from #19 (pedal) and #20 (motor controller); the rest, and
 * every stack size, are PLACEHOLDERS until #24 and #55 set measured values.
 *
 * Boot sits at the highest application priority, so its init hook runs
 * before any other service's first step.
 * ---------------------------------------------------------------------- */

#define BOOT_PRIORITY       ((UBaseType_t)(configMAX_PRIORITIES - 2U))
#define CAN_ROUTER_PRIORITY ((UBaseType_t)(tskIDLE_PRIORITY + 5U))
#define PEDAL_PRIORITY      ((UBaseType_t)(tskIDLE_PRIORITY + 4U))
#define MC_PRIORITY         ((UBaseType_t)(tskIDLE_PRIORITY + 3U))
#define BMS_PRIORITY        ((UBaseType_t)(tskIDLE_PRIORITY + 2U))
#define IMD_PRIORITY        ((UBaseType_t)(tskIDLE_PRIORITY + 2U))
#define HEALTHRUN_PRIORITY  ((UBaseType_t)(tskIDLE_PRIORITY + 1U))
#define CLI_PRIORITY        ((UBaseType_t)(tskIDLE_PRIORITY + 1U))

#define CAN_ROUTER_PERIOD_MS 5U
#define PEDAL_PERIOD_MS      1U
#define MC_PERIOD_MS         15U
#define BMS_PERIOD_MS        100U
#define IMD_PERIOD_MS        100U
#define HEALTHRUN_PERIOD_MS  1000U
#define BOOT_PERIOD_MS       500U
#define CLI_PERIOD_MS        20U

#define CAN_ROUTER_STACK_WORDS 256U
#define PEDAL_STACK_WORDS      256U
#define MC_STACK_WORDS         256U
#define BMS_STACK_WORDS        256U
#define IMD_STACK_WORDS        256U
#define HEALTHRUN_STACK_WORDS  256U
#define BOOT_STACK_WORDS       256U
#define CLI_STACK_WORDS        512U /* handlers format text with vsnprintf */

/* Debug CLI link (issue #51): 8 data bits, no parity, 1 stop bit.
 * PLACEHOLDER baud rate until the team confirms one. */
#define CLI_UART_BAUD_BPS 115200U

/* CAN bit rates (issue #37): 500 kbit/s on both buses. From the 16 MHz
 * APB1 clock that is an exact prescaler of 2 (see can_stm32.c). */
#define CAN_MAIN_BITRATE_BPS   500000U
#define CAN_SENSOR_BITRATE_BPS 500000U

/* Debug builds: the router sends a heartbeat (can_heartbeat.h) on the
 * sensor bus at this period, to prove its TX path on a bench. CMake sets
 * MONOBOARD_BUS_HEARTBEAT to 1 for Debug and 0 for every other build. */
#define CAN_HEARTBEAT_PERIOD_MS 1000U

#if (CAN_HEARTBEAT_PERIOD_MS % CAN_ROUTER_PERIOD_MS) != 0U
#    error "CAN_HEARTBEAT_PERIOD_MS must be a whole multiple of CAN_ROUTER_PERIOD_MS"
#endif

/* -------------------------------------------------------------------------
 * Static storage
 * ---------------------------------------------------------------------- */
static StaticTask_t can_router_tcb;
static StackType_t  can_router_stack[CAN_ROUTER_STACK_WORDS];

static StaticTask_t pedal_tcb;
static StackType_t  pedal_stack[PEDAL_STACK_WORDS];

static StaticTask_t mc_tcb;
static StackType_t  mc_stack[MC_STACK_WORDS];

static StaticTask_t bms_tcb;
static StackType_t  bms_stack[BMS_STACK_WORDS];

static StaticTask_t imd_tcb;
static StackType_t  imd_stack[IMD_STACK_WORDS];

static StaticTask_t healthrun_tcb;
static StackType_t  healthrun_stack[HEALTHRUN_STACK_WORDS];

static StaticTask_t boot_tcb;
static StackType_t  boot_stack[BOOT_STACK_WORDS];

static StaticTask_t cli_tcb;
static StackType_t  cli_stack[CLI_STACK_WORDS];

/* Service contexts. rtos_system_create() fills in each one's drivers (and,
 * later, its queues) before creating the task that uses it. */
static BootService           boot_svc;
static CanRouterService      can_router_svc;
static CliService            cli_svc;
static HealthrunCtx          healthrun_svc;
static HealthrunRtosProvider healthrun_rtos_provider;

typedef struct {
    CanRouterBus bus;
} HealthrunCanQueueContext;

static HealthrunCanQueueContext healthrun_can_queue_contexts[CAN_ROUTER_BUS_COUNT] = {
    [CAN_ROUTER_BUS_MAIN]   = {.bus = CAN_ROUTER_BUS_MAIN},
    [CAN_ROUTER_BUS_SENSOR] = {.bus = CAN_ROUTER_BUS_SENSOR},
};

/* -------------------------------------------------------------------------
 * Wiring
 * ---------------------------------------------------------------------- */

/* A service's init and step take its context as void * so they slot in here
 * directly, with no adapter per service.
 *
 * Each bus is brought up by the init hook of the service that owns it: the
 * UART by the debug CLI's, both CAN buses by the CAN router's.
 *
 * SEAM: PWM gets an init hook once it has a channel plan. The ADC needs
 * none (its service calls start_scan). */
typedef struct {
    void *ctx;                   /* the service's context, handed to init and step */
    IfStatus (*init)(void *ctx); /* once, in the task, before the first step; may be NULL */
    void (*step)(void *ctx);
    uint32_t          period_ms;
    volatile uint32_t deadline_misses;
} PeriodicTask;

static PeriodicTask can_router_task = {
    .ctx       = &can_router_svc,
    .init      = can_router_service_init,
    .step      = vCANRouterServiceStep,
    .period_ms = CAN_ROUTER_PERIOD_MS,
};

/* Stub services take no context yet: ctx and init stay NULL. */
static PeriodicTask pedal_task = {
    .step      = vPedalServiceStep,
    .period_ms = PEDAL_PERIOD_MS,
};
static PeriodicTask mc_task = {
    .step      = vMotorcontrollerServiceStep,
    .period_ms = MC_PERIOD_MS,
};
static PeriodicTask bms_task = {
    .step      = vBMSServiceStep,
    .period_ms = BMS_PERIOD_MS,
};
static PeriodicTask imd_task = {
    .step      = vIMDServiceStep,
    .period_ms = IMD_PERIOD_MS,
};
static PeriodicTask healthrun_task = {
    .ctx       = &healthrun_svc,
    .init      = healthrun_service_init,
    .step      = vHealthrunServiceStep,
    .period_ms = HEALTHRUN_PERIOD_MS,
};
static PeriodicTask boot_task = {
    .ctx       = &boot_svc,
    .init      = boot_service_init,
    .step      = vBootServiceStep,
    .period_ms = BOOT_PERIOD_MS,
};
static PeriodicTask cli_task = {
    .ctx       = &cli_svc,
    .init      = cli_service_init,
    .step      = vCliServiceStep,
    .period_ms = CLI_PERIOD_MS,
};

/* Fail closed: nothing can tell the CLI that the vehicle is parked with the
 * tractive system off until the vehicle state machine exists (#25), so every
 * CLI write command is refused. Replace this with the state machine's query
 * when #25 lands; do not make it return true to "unblock" a command. */
static bool cli_is_safe_state(void)
{
    return false;
}

static bool
healthrun_read_can_queue(const void *ctx, uint32_t *depth, uint32_t *peak_depth, uint32_t *capacity)
{
    const HealthrunCanQueueContext *queue_ctx = (const HealthrunCanQueueContext *)ctx;
    CanRouterQueueStats             stats;

    if ((queue_ctx == NULL) || (depth == NULL) || (peak_depth == NULL) || (capacity == NULL)
        || !can_router_get_queue_stats(queue_ctx->bus, &stats)) {
        return false;
    }

    *depth      = stats.depth;
    *peak_depth = stats.peak_depth;
    *capacity   = stats.capacity;
    return true;
}

/* Body shared by every periodic service. vTaskDelayUntil keeps the period
 * fixed: the step's own run time does not stretch it. */
/* cppcheck-suppress constParameterCallback ; signature fixed by TaskFunction_t */
static void periodic_task(void *param)
{
    PeriodicTask    *task  = (PeriodicTask *)param;
    const TickType_t delay = pdMS_TO_TICKS(task->period_ms);
    TickType_t       last_wake;
    bool             first_iteration = true;

    /* A failed init is a wiring bug, not a runtime condition: assert (and
     * reset the MCU) rather than run the service on a dead driver. */
    if (task->init != NULL) {
        const IfStatus status = task->init(task->ctx);

        configASSERT(status == IF_OK);
    }

    last_wake = xTaskGetTickCount();
    for (;;) {
        if (!first_iteration && ((TickType_t)(xTaskGetTickCount() - last_wake) > 0U)) {
            task->deadline_misses++;
        }
        task->step(task->ctx);
        vTaskDelayUntil(&last_wake, delay);
        first_iteration = false;
    }
}

static bool create_monitored_task(TaskFunction_t         entry,
                                  const char            *name,
                                  configSTACK_DEPTH_TYPE stack_depth,
                                  void                  *param,
                                  UBaseType_t            priority,
                                  StackType_t           *stack,
                                  StaticTask_t          *tcb,
                                  volatile uint32_t     *deadline_misses)
{
    TaskHandle_t task = xTaskCreateStatic(entry, name, stack_depth, param, priority, stack, tcb);

    return (task != NULL)
           && (healthrun_rtos_register_task(&healthrun_rtos_provider, task, deadline_misses)
               == IF_OK);
}

bool rtos_system_create(const RtosSystemDrivers *drivers, WdgResetCause reset_cause)
{
    if (drivers == NULL) {
        return false;
    }

    healthrun_rtos_provider_init(&healthrun_rtos_provider, reset_cause);
    if ((healthrun_rtos_register_queue(&healthrun_rtos_provider, "can_main_tx",
                                       healthrun_read_can_queue,
                                       &healthrun_can_queue_contexts[CAN_ROUTER_BUS_MAIN])
         != IF_OK)
        || (healthrun_rtos_register_queue(&healthrun_rtos_provider, "can_sensor_tx",
                                          healthrun_read_can_queue,
                                          &healthrun_can_queue_contexts[CAN_ROUTER_BUS_SENSOR])
            != IF_OK)) {
        return false;
    }
    healthrun_svc.stats_ctx     = &healthrun_rtos_provider;
    healthrun_svc.collect       = healthrun_rtos_collect;
    healthrun_svc.publisher_ctx = NULL;
    healthrun_svc.publish       = NULL;

    /* Inject each service's drivers before its task can run. (The boot
     * service currently needs none; see boot_service.h.) */
    cli_svc.uart                      = drivers->uart;
    cli_svc.uart_config.baud_rate_bps = CLI_UART_BAUD_BPS;
    cli_svc.uart_config.data_bits     = 8U;
    cli_svc.uart_config.parity        = UART_IF_PARITY_NONE;
    cli_svc.uart_config.stop_bits     = UART_STOP_BITS_1;
    cli_svc.ports.is_safe_state       = cli_is_safe_state;
    cli_svc.ports.gpio                = drivers->gpio;

    /* No service subscribes to a CAN ID yet, so the routing table is empty
     * and every received frame is counted as unmatched. SEAM: the MC, BMS
     * and IMD services add their routes here as they land (#20, #21, #36). */
    can_router_svc.buses[CAN_ROUTER_BUS_MAIN].can                  = drivers->main_can;
    can_router_svc.buses[CAN_ROUTER_BUS_MAIN].config.bitrate_bps   = CAN_MAIN_BITRATE_BPS;
    can_router_svc.buses[CAN_ROUTER_BUS_MAIN].config.loopback      = false;
    can_router_svc.buses[CAN_ROUTER_BUS_SENSOR].can                = drivers->sensor_can;
    can_router_svc.buses[CAN_ROUTER_BUS_SENSOR].config.bitrate_bps = CAN_SENSOR_BITRATE_BPS;
    can_router_svc.buses[CAN_ROUTER_BUS_SENSOR].config.loopback    = false;
    can_router_svc.routes                                          = NULL;
    can_router_svc.route_count                                     = 0U;
#if defined(MONOBOARD_BUS_HEARTBEAT) && (MONOBOARD_BUS_HEARTBEAT == 1)
    can_router_svc.heartbeat.enabled     = true;
    can_router_svc.heartbeat.bus         = CAN_ROUTER_BUS_SENSOR;
    can_router_svc.heartbeat.can_id      = CAN_ID_SENS_HEARTBEAT;
    can_router_svc.heartbeat.every_steps = CAN_HEARTBEAT_PERIOD_MS / CAN_ROUTER_PERIOD_MS;
#endif

    if (!create_monitored_task(periodic_task, "boot", (configSTACK_DEPTH_TYPE)BOOT_STACK_WORDS,
                               (void *)&boot_task, BOOT_PRIORITY, boot_stack, &boot_tcb,
                               &boot_task.deadline_misses)) {
        return false;
    }

    if (!create_monitored_task(periodic_task, "can_router",
                               (configSTACK_DEPTH_TYPE)CAN_ROUTER_STACK_WORDS,
                               (void *)&can_router_task, CAN_ROUTER_PRIORITY, can_router_stack,
                               &can_router_tcb, &can_router_task.deadline_misses)) {
        return false;
    }

    if (!create_monitored_task(periodic_task, "pedal", (configSTACK_DEPTH_TYPE)PEDAL_STACK_WORDS,
                               (void *)&pedal_task, PEDAL_PRIORITY, pedal_stack, &pedal_tcb,
                               &pedal_task.deadline_misses)) {
        return false;
    }

    if (!create_monitored_task(periodic_task, "mc", (configSTACK_DEPTH_TYPE)MC_STACK_WORDS,
                               (void *)&mc_task, MC_PRIORITY, mc_stack, &mc_tcb,
                               &mc_task.deadline_misses)) {
        return false;
    }

    if (!create_monitored_task(periodic_task, "bms", (configSTACK_DEPTH_TYPE)BMS_STACK_WORDS,
                               (void *)&bms_task, BMS_PRIORITY, bms_stack, &bms_tcb,
                               &bms_task.deadline_misses)) {
        return false;
    }

    if (!create_monitored_task(periodic_task, "imd", (configSTACK_DEPTH_TYPE)IMD_STACK_WORDS,
                               (void *)&imd_task, IMD_PRIORITY, imd_stack, &imd_tcb,
                               &imd_task.deadline_misses)) {
        return false;
    }


    if (!create_monitored_task(periodic_task, "healthrun",
                               (configSTACK_DEPTH_TYPE)HEALTHRUN_STACK_WORDS,
                               (void *)&healthrun_task, HEALTHRUN_PRIORITY, healthrun_stack,
                               &healthrun_tcb, &healthrun_task.deadline_misses)) {
        return false;
    }

    if (!create_monitored_task(periodic_task, "cli", (configSTACK_DEPTH_TYPE)CLI_STACK_WORDS,
                               (void *)&cli_task, CLI_PRIORITY, cli_stack, &cli_tcb,
                               &cli_task.deadline_misses)) {
        return false;
    }

    return true;
}

bool rtos_system_register_monitored_task(TaskHandle_t task, volatile uint32_t *deadline_misses)
{
    return healthrun_rtos_register_task(&healthrun_rtos_provider, task, deadline_misses) == IF_OK;
}

IfStatus rtos_system_copy_latest_health_report(HealthReport *out)
{
    return healthrun_copy_latest_report(&healthrun_svc, out);
}
