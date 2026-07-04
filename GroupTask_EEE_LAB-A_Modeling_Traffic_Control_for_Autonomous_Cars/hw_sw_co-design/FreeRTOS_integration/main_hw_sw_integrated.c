#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

typedef struct {
    uint8_t requested_mask;
    uint8_t valid_route;
    uint8_t conflict;
    uint8_t free_slot;
} HwCheckResult;

static HwCheckResult hw_check_slot(uint8_t origin,
                                   uint8_t intent,
                                   uint8_t occupied_mask);



/* ------------------------------------------------------------
 * Simulation configuration
 * ------------------------------------------------------------ */
#define NUM_LANES     4
#define NUM_CZ        4      /* CZ1=SW  CZ2=SE  CZ3=NW  CZ4=NE */
#define NUM_SLOTS     64
#define NO_VEH       -1
#define T_EARLY       3      /* earliest arrival -> FAST   */
#define T_NORMAL      6      /* normal arrival   -> NORMAL */
#define T_LATE        20     /* latest arrival   -> SLOW   */
#define SIM_MS        300    /* ms per simulation tick */
#define NUM_CROSSERS  8
#define NO_CZ         255    /* zone slot unused */
#define STATS_PRINT_EVERY 10
#define SIM_END_TICK 400
#define CZ_HOLD       1      /* one tick per critical zone */

/*
 * Same-lane no-overtaking rule:
 * A new vehicle from the same lane may not be assigned an entry time
 * before the previous scheduled vehicle from that lane has cleared
 * its complete route.
 */
#define LANE_HEADWAY  1

/* ------------------------------------------------------------
 * Scheduling policies
 * ------------------------------------------------------------ */
#define POLICY_FIFO              0
#define POLICY_SHORTEST_ROUTE    1
#define POLICY_LONGEST_ROUTE     2

#define SCHED_POLICY POLICY_FIFO
#define ALLOW_SPEED_UP 1

typedef enum { NORTH, SOUTH, EAST, WEST } Lane;
typedef enum { STRAIGHT, TURN_RIGHT, TURN_LEFT } Intent;
typedef enum { SPEED_FAST, SPEED_NORMAL, SPEED_SLOW, SPEED_STOP } SpeedMode;

typedef struct {
    uint16_t id;
    Lane lane;
    Intent intent;
    bool emergency;

    uint8_t czA;
    uint8_t czB;
    uint8_t czC;

    uint8_t approach;      /* entry - gTick */
    uint32_t entry;
    uint32_t slack;

    SpeedMode speed;
} Vehicle;

/* ------------------------------------------------------------
 * Route map
 * ------------------------------------------------------------ */
static const uint8_t CZ_MAP[NUM_LANES][3][3] = {
    /* NORTH */
    {
        {2, 0, NO_CZ},        /* straight: CZ3 -> CZ1 */
        {2, NO_CZ, NO_CZ},    /* right: CZ3 */
        {2, 0, 1}             /* left: CZ3 -> CZ1 -> CZ2 */
    },

    /* SOUTH */
    {
        {1, 3, NO_CZ},        /* straight: CZ2 -> CZ4 */
        {1, NO_CZ, NO_CZ},    /* right: CZ2 */
        {1, 3, 2}             /* left: CZ2 -> CZ4 -> CZ3 */
    },

    /* EAST */
    {
        {3, 2, NO_CZ},        /* straight: CZ4 -> CZ3 */
        {3, 2, 0},            /* right: CZ4 -> CZ3 -> CZ1 */
        {3, NO_CZ, NO_CZ}     /* left: CZ4 */
    },

    /* WEST */
    {
        {0, 1, NO_CZ},        /* straight: CZ1 -> CZ2 */
        {0, 1, 3},            /* right: CZ1 -> CZ2 -> CZ4 */
        {0, NO_CZ, NO_CZ}     /* left: CZ1 */
    }
};

/* destination compass direction for printing: [lane][intent] */
static const uint8_t DEST_MAP[NUM_LANES][3] = {
    { SOUTH, WEST,  EAST  },
    { NORTH, EAST,  WEST  },
    { WEST,  SOUTH, NORTH },
    { EAST,  NORTH, SOUTH }
};

static const char *LANE_STR[]  = { "NORTH", "SOUTH", "EAST", "WEST" };
static const char *SPEED_STR[] = { "FAST", "NORMAL", "SLOW", "STOP" };

/* ------------------------------------------------------------
 * Shared simulation state
 * ------------------------------------------------------------ */
static int32_t  czTable[NUM_CZ][NUM_SLOTS];
static uint32_t gTick  = 0;
static uint16_t nextID = 0;

/*
 * laneNextEntry[lane] stores the earliest allowed absolute entry tick
 * for the next vehicle from that same lane.
 *
 * This prevents:
 * Car A from NORTH scheduled at entry 25
 * Car B from NORTH scheduled later but entry 14
 *
 * That would be same-lane overtaking. This array blocks that.
 */
static uint32_t laneNextEntry[NUM_LANES] = {0, 0, 0, 0};

static uint32_t totalDetected  = 0;
static uint32_t totalScheduled = 0;
static uint32_t totalFailed    = 0;
static uint32_t totalCrossed   = 0;

static FILE *statsFile = NULL;
static unsigned long runId = 0;

static QueueHandle_t laneQ[NUM_LANES];
static QueueHandle_t crossQ;
static SemaphoreHandle_t xMutex;

/* ------------------------------------------------------------
 * Helper functions
 * ------------------------------------------------------------ */
static void initCzTable(void) {
    for (int c = 0; c < NUM_CZ; c++) {
        for (int s = 0; s < NUM_SLOTS; s++) {
            czTable[c][s] = NO_VEH;
        }
    }
}

static void czLabel(const Vehicle *v, char *buf, size_t n) {
    if (v->czB == NO_CZ) {
        snprintf(buf, n, "CZ%d only", v->czA + 1);
    } else if (v->czC == NO_CZ) {
        snprintf(buf, n, "CZ%d->CZ%d", v->czA + 1, v->czB + 1);
    } else {
        snprintf(buf, n, "CZ%d->CZ%d->CZ%d", v->czA + 1, v->czB + 1, v->czC + 1);
    }
}

static uint8_t zoneCount(const Vehicle *v) {
    if (v->czB == NO_CZ) {
        return 1;
    }

    if (v->czC == NO_CZ) {
        return 2;
    }

    return 3;
}

static bool hasHigherPriority(const Vehicle *candidate, const Vehicle *current) {
    uint8_t candidateZones = zoneCount(candidate);
    uint8_t currentZones   = zoneCount(current);

#if SCHED_POLICY == POLICY_SHORTEST_ROUTE
    if (candidateZones != currentZones) {
        return candidateZones < currentZones;
    }
#elif SCHED_POLICY == POLICY_LONGEST_ROUTE
    if (candidateZones != currentZones) {
        return candidateZones > currentZones;
    }
#endif

    /* FIFO tie-breaker */
    return candidate->id < current->id;
}

static void initStatsFile(void) {
    statsFile = fopen("simulation_results.csv", "a");

    if (statsFile == NULL) {
        printf("[WARN]   Could not open simulation_results.csv for writing.\n");
        fflush(stdout);
        return;
    }

    fseek(statsFile, 0, SEEK_END);

    if (ftell(statsFile) == 0) {
        fprintf(statsFile,
                "run_id,tick,T_NORMAL,T_LATE,NUM_CROSSERS,NUM_SLOTS,SIM_MS,"
                "detected,scheduled,crossed,pending,failed,"
                "sched_success_percent,failure_percent\n");
        fflush(statsFile);
    }
}

static void printStats(void) {
    uint32_t resolved = totalScheduled + totalFailed;
    uint32_t pending  = totalScheduled - totalCrossed;

    uint32_t successRate = 0;
    uint32_t failureRate = 0;

    if (resolved > 0) {
        successRate = (totalScheduled * 100U) / resolved;
        failureRate = (totalFailed * 100U) / resolved;
    }

    printf("[STATS]  t=%-3lu  detected=%-3lu  scheduled=%-3lu  crossed=%-3lu  "
           "pending=%-3lu  failed=%-3lu  sched_success=%lu%%  failure=%lu%%\n",
           (unsigned long)gTick,
           (unsigned long)totalDetected,
           (unsigned long)totalScheduled,
           (unsigned long)totalCrossed,
           (unsigned long)pending,
           (unsigned long)totalFailed,
           (unsigned long)successRate,
           (unsigned long)failureRate);
    fflush(stdout);

    if (statsFile != NULL) {
        fprintf(statsFile,
                "%lu,%lu,%d,%d,%d,%d,%d,%lu,%lu,%lu,%lu,%lu,%lu,%lu\n",
                runId,
                (unsigned long)gTick,
                T_NORMAL,
                T_LATE,
                NUM_CROSSERS,
                NUM_SLOTS,
                SIM_MS,
                (unsigned long)totalDetected,
                (unsigned long)totalScheduled,
                (unsigned long)totalCrossed,
                (unsigned long)pending,
                (unsigned long)totalFailed,
                (unsigned long)successRate,
                (unsigned long)failureRate);
        fflush(statsFile);
    }
}
static uint8_t zone_to_mask(uint8_t zone)
{
    if (zone == NO_CZ) {
        return 0;
    }

    return (uint8_t)(1U << zone);
}

static uint8_t route_to_mask(const Vehicle *v)
{
    uint8_t mask = 0;

    mask |= zone_to_mask(v->czA);
    mask |= zone_to_mask(v->czB);
    mask |= zone_to_mask(v->czC);

    return mask;
}

static uint8_t occupied_mask_at_time(uint32_t slot)
{
    uint8_t mask = 0;

    for (uint8_t cz = 0; cz < NUM_CZ; cz++) {
        if (czTable[cz][slot % NUM_SLOTS] != NO_VEH) {
            mask |= zone_to_mask(cz);
        }
    }

    return mask;
}

static HwCheckResult hw_check_slot(uint8_t origin,
                                   uint8_t intent,
                                   uint8_t occupied_mask)
{
    HwCheckResult r = {0, 0, 0, 0};

    /* Validate software-visible route encoding. */
    if (origin >= NUM_LANES || intent >= 3U) {
        return r;
    }

    /*
     * Build the requested-zone mask from the same CZ_MAP
     * already used by the FreeRTOS scheduler.
     */
    r.requested_mask |= zone_to_mask(CZ_MAP[origin][intent][0]);
    r.requested_mask |= zone_to_mask(CZ_MAP[origin][intent][1]);
    r.requested_mask |= zone_to_mask(CZ_MAP[origin][intent][2]);

    r.valid_route = 1U;

    /*
     * Same logical operation as the VHDL conflict checker:
     * requested_zones AND occupied_zones
     */
    r.conflict =
        ((r.requested_mask & occupied_mask) != 0U) ? 1U : 0U;

    r.free_slot =
        (r.valid_route && !r.conflict) ? 1U : 0U;

    return r;
}
/* ------------------------------------------------------------
 * Reservation scheduler
 * ------------------------------------------------------------ */
static bool trySchedule(Vehicle *v, uint32_t *outEntry) {
    uint8_t zones[3] = { v->czA, v->czB, v->czC };

    uint32_t startT  = ALLOW_SPEED_UP ? T_EARLY : T_NORMAL;
    uint32_t earliest = gTick + startT;
    uint32_t latest   = gTick + T_LATE;

    if (laneNextEntry[v->lane] > earliest) {
        earliest = laneNextEntry[v->lane];
    }

    if (earliest > latest) {
        return false;
    }

    for (uint32_t t = earliest; t <= latest; t++) {
        bool ok = true;
        uint32_t cur = t;

        /*
         * HW/SW co-design integration:
         * For each future critical-zone step, build an occupied mask
         * and call the C hardware-checker stub that mirrors the VHDL logic.
         */
        for (int z = 0; z < 3 && ok; z++) {
            if (zones[z] == NO_CZ) {
                break;
            }

            for (int d = 0; d < CZ_HOLD; d++) {
                uint32_t slot = cur + d;
                uint8_t occupied_mask = occupied_mask_at_time(slot);

                /*
                 * Remove this vehicle's own route-wide mask and check only
                 * whether the specific current zone is free at this time.
                 */
                HwCheckResult hw = hw_check_slot((uint8_t)v->lane,
                                                 (uint8_t)v->intent,
                                                 occupied_mask);

                if (!hw.valid_route) {
                    ok = false;
                    break;
                }

                if (czTable[zones[z]][slot % NUM_SLOTS] != NO_VEH) {
                    ok = false;
                    break;
                }
            }

            cur += CZ_HOLD;
        }

        if (!ok) {
            continue;
        }

        /* Reserve the selected future zone slots. */
        cur = t;

        for (int z = 0; z < 3; z++) {
            if (zones[z] == NO_CZ) {
                break;
            }

            for (int d = 0; d < CZ_HOLD; d++) {
                czTable[zones[z]][(cur + d) % NUM_SLOTS] = (int32_t)v->id;
            }

            cur += CZ_HOLD;
        }

        *outEntry = t;

        uint32_t clearTime = (uint32_t)zoneCount(v) * CZ_HOLD;

        if (clearTime < LANE_HEADWAY) {
            clearTime = LANE_HEADWAY;
        }

        laneNextEntry[v->lane] = t + clearTime;

        return true;
    }

    return false;
}

/* Free every reservation slot owned by this vehicle. */
static void releaseSlots(uint16_t id) {
    for (int c = 0; c < NUM_CZ; c++) {
        for (int s = 0; s < NUM_SLOTS; s++) {
            if (czTable[c][s] == (int32_t)id) {
                czTable[c][s] = NO_VEH;
            }
        }
    }
}

/* ------------------------------------------------------------
 * Arrival task — one per lane
 * ------------------------------------------------------------ */
static void vArrivalTask(void *arg) {
    Lane lane = (Lane)(intptr_t)arg;

    vTaskDelay(pdMS_TO_TICKS(200 + lane * 150));

    for (;;) {
        Vehicle v;
        memset(&v, 0, sizeof v);

        xSemaphoreTake(xMutex, portMAX_DELAY);
        v.id = nextID++;
        totalDetected++;
        xSemaphoreGive(xMutex);

        v.lane      = lane;
        v.intent    = (Intent)(rand() % 3);
        v.emergency = false;

        v.czA = CZ_MAP[lane][v.intent][0];
        v.czB = CZ_MAP[lane][v.intent][1];
        v.czC = CZ_MAP[lane][v.intent][2];

        char cz[24];
        czLabel(&v, cz, sizeof cz);

        printf("[DETECT] Car#%-3u  lane=%-5s  route=%-5s  CZ:[%s]%s\n",
               (unsigned)v.id,
               LANE_STR[lane],
               LANE_STR[DEST_MAP[lane][v.intent]],
               cz,
               v.emergency ? "  *** EMERGENCY ***" : "");
        fflush(stdout);

        xQueueSend(laneQ[lane], &v, portMAX_DELAY);

        vTaskDelay(pdMS_TO_TICKS(700 + rand() % 900));
    }
}

/* ------------------------------------------------------------
 * Controller task
 * ------------------------------------------------------------ */
static void vControllerTask(void *arg) {
    (void)arg;

    printf("[CTRL]  Controller running.\n");
    fflush(stdout);

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(SIM_MS));
        gTick++;

        Vehicle toCross[NUM_LANES];
        int nCross = 0;

        xSemaphoreTake(xMutex, portMAX_DELAY);

        /*
         * Only the first vehicle of each lane is considered.
         * This gives lane-level FIFO behaviour before scheduling.
         */
        Vehicle cands[NUM_LANES];
        bool hasCand[NUM_LANES];

        for (int i = 0; i < NUM_LANES; i++) {
            hasCand[i] = (xQueuePeek(laneQ[i], &cands[i], 0) == pdTRUE);
        }

        int order[NUM_LANES] = { 0, 1, 2, 3 };

        /*
         * Sort the lane candidates according to the selected policy.
         * For FIFO policy, the tie-breaker is the smaller vehicle ID.
         */
        for (int i = 0; i < NUM_LANES - 1; i++) {
            for (int j = i + 1; j < NUM_LANES; j++) {
                int a = order[i];
                int b = order[j];
                bool sw = false;

                if (!hasCand[a] && hasCand[b]) {
                    sw = true;
                } else if (hasCand[a] && hasCand[b]) {
                    if (hasHigherPriority(&cands[b], &cands[a])) {
                        sw = true;
                    }
                }

                if (sw) {
                    int temp = order[i];
                    order[i] = order[j];
                    order[j] = temp;
                }
            }
        }

        for (int k = 0; k < NUM_LANES; k++) {
            int lane = order[k];

            if (!hasCand[lane]) {
                continue;
            }

            Vehicle v = cands[lane];
            uint32_t entry = 0;

            if (trySchedule(&v, &entry)) {
                Vehicle popped;
                xQueueReceive(laneQ[lane], &popped, 0);

                v.entry    = entry;
                v.approach = (uint8_t)(entry - gTick);
                v.slack    = (gTick + T_LATE) - entry;

                if (entry < gTick + T_NORMAL) {
                    v.speed = SPEED_FAST;
                } else if (entry == gTick + T_NORMAL) {
                    v.speed = SPEED_NORMAL;
                } else {
                    v.speed = SPEED_SLOW;
                }

                char cz[24];
                czLabel(&v, cz, sizeof cz);

                totalScheduled++;

                printf("[SCHED]  Car#%-3u  lane=%-5s  %s  entry=%-3lu  approach=%-2u  speed=%s  laneNextEntry=%lu\n",
                       (unsigned)v.id,
                       LANE_STR[v.lane],
                       cz,
                       (unsigned long)v.entry,
                       (unsigned)v.approach,
                       SPEED_STR[v.speed],
                       (unsigned long)laneNextEntry[v.lane]);
                fflush(stdout);

                toCross[nCross++] = v;
            } else {
                Vehicle failed;

                if (xQueueReceive(laneQ[lane], &failed, 0) == pdTRUE) {
                    char cz[24];
                    czLabel(&failed, cz, sizeof cz);

                    totalFailed++;

                    printf("[FAIL]   Car#%-3u  lane=%-5s  %s  no valid reservation inside feasible arrival window.\n",
                           (unsigned)failed.id,
                           LANE_STR[failed.lane],
                           cz);
                    fflush(stdout);
                }
            }
        }

        if ((gTick % STATS_PRINT_EVERY) == 0) {
            printStats();
        }

        if (gTick >= SIM_END_TICK) {
            if ((gTick % STATS_PRINT_EVERY) != 0) {
                printStats();
            }

            if (statsFile != NULL) {
                fclose(statsFile);
                statsFile = NULL;
            }

            xSemaphoreGive(xMutex);

            printf("[DONE]   Simulation finished at t=%lu.\n", (unsigned long)gTick);
            fflush(stdout);

            exit(0);
        }

        xSemaphoreGive(xMutex);

        for (int i = 0; i < nCross; i++) {
            xQueueSend(crossQ, &toCross[i], portMAX_DELAY);
        }
    }
}

/* ------------------------------------------------------------
 * Crosser task — independent concurrent vehicle journey
 * ------------------------------------------------------------ */
static void vCrosserTask(void *arg) {
    (void)arg;

    for (;;) {
        Vehicle v;

        if (xQueueReceive(crossQ, &v, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(v.approach * SIM_MS));

        char cz[24];
        czLabel(&v, cz, sizeof cz);

        xSemaphoreTake(xMutex, portMAX_DELAY);
        printf("[CROSS]  Car#%-3u  entering %s  lane=%-5s  entry=%lu  speed=%s\n",
               (unsigned)v.id,
               cz,
               LANE_STR[v.lane],
               (unsigned long)v.entry,
               SPEED_STR[v.speed]);
        fflush(stdout);
        xSemaphoreGive(xMutex);

        int crossTicks = zoneCount(&v) * CZ_HOLD;
        vTaskDelay(pdMS_TO_TICKS(crossTicks * SIM_MS));

        xSemaphoreTake(xMutex, portMAX_DELAY);

        releaseSlots(v.id);
        totalCrossed++;

        printf("[EXIT]   Car#%-3u  crossed; zones released.\n",
               (unsigned)v.id);
        fflush(stdout);

        xSemaphoreGive(xMutex);
    }
}

/* ------------------------------------------------------------
 * Main
 * ------------------------------------------------------------ */
int main(void) {
    runId = (unsigned long)time(NULL);
    srand((unsigned)runId);

    initStatsFile();

    initCzTable();
    memset(laneNextEntry, 0, sizeof laneNextEntry);

    xMutex = xSemaphoreCreateMutex();
    crossQ = xQueueCreate(32, sizeof(Vehicle));

    for (int i = 0; i < NUM_LANES; i++) {
        laneQ[i] = xQueueCreate(8, sizeof(Vehicle));
    }

    for (int i = 0; i < NUM_LANES; i++) {
        xTaskCreate(vArrivalTask,
                    "Arr",
                    configMINIMAL_STACK_SIZE * 4,
                    (void *)(intptr_t)i,
                    2,
                    NULL);
    }

    xTaskCreate(vControllerTask,
                "Ctrl",
                configMINIMAL_STACK_SIZE * 8,
                NULL,
                4,
                NULL);

    for (int i = 0; i < NUM_CROSSERS; i++) {
        xTaskCreate(vCrosserTask,
                    "Cross",
                    configMINIMAL_STACK_SIZE * 4,
                    NULL,
                    3,
                    NULL);
    }

    vTaskStartScheduler();

    for (;;) {
    }

    return 0;
}