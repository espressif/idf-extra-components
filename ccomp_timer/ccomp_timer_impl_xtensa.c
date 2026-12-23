/*
 * SPDX-FileCopyrightText: 2019-2023 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include "ccomp_timer_impl.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_attr.h"
#include "eri.h"
#include "freertos/FreeRTOS.h"
#include "perfmon.h"
#include "xtensa/xt_perf_consts.h"
#include "xtensa-debug-module.h"
#include "esp_private/esp_clk.h"

/*
 * The timer counts the cycles in which the CPU commits an instruction or has a
 * pipeline bubble, WAITI included. It leaves out the GlobalStall cycles, such as
 * waits for instruction fetches and data accesses. I_STALL and D_STALL
 * cannot be subtracted from CCOUNT instead, because both count a cycle in which
 * an instruction fetch and a data access wait at the same time.
 */
#define INSN_COUNTER_ID     0
#define BUBBLES_COUNTER_ID  1

typedef enum {
    PERF_TIMER_UNINIT = 0,              // timer has not been initialized yet
    PERF_TIMER_IDLE,                    // timer has been initialized but is not tracking elapsed time
    PERF_TIMER_ACTIVE                   // timer is tracking elapsed time
} ccomp_timer_state_t;

typedef struct {
    int insn_ovfl;                      // number of times the instruction counter has overflowed
    int bubbles_ovfl;                   // number of times the bubble counter has overflowed
    ccomp_timer_state_t state;          // state of the timer
    intr_handle_t intr_handle;          // handle to allocated handler for perfmon counter overflows, so that it can be freed during deinit
} ccomp_timer_status_t;

// Each core has its independent timer
ccomp_timer_status_t s_status[] = {
    (ccomp_timer_status_t)
    {
        .insn_ovfl = 0,
        .bubbles_ovfl = 0,
        .state = PERF_TIMER_UNINIT,
        .intr_handle = NULL,
    },
    (ccomp_timer_status_t)
    {
        .insn_ovfl = 0,
        .bubbles_ovfl = 0,
        .state = PERF_TIMER_UNINIT,
        .intr_handle = NULL
    }
};

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static void inline update_overflow(int id, int *cnt)
{
    uint32_t pmstat = eri_read(ERI_PERFMON_PMSTAT0 + id * sizeof(int32_t));
    if (pmstat & PMSTAT_OVFL) {
        *cnt += 1;
        // Clear overflow and PerfMonInt asserted bits. The only valid bits in PMSTAT is the ones we're trying to clear. So it should be
        // ok to just modify the whole register.
        eri_write(ERI_PERFMON_PMSTAT0 + id * sizeof(int32_t), ~0x0);
    }
}

static void IRAM_ATTR perf_counter_overflow_handler(void *args)
{
    update_overflow(INSN_COUNTER_ID, &s_status[xPortGetCoreID()].insn_ovfl);
    update_overflow(BUBBLES_COUNTER_ID, &s_status[xPortGetCoreID()].bubbles_ovfl);
}

static void set_perfmon_interrupt(bool enable)
{
    uint32_t insn_pmctrl = eri_read(ERI_PERFMON_PMCTRL0 + INSN_COUNTER_ID * sizeof(int32_t));
    uint32_t bubbles_pmctrl = eri_read(ERI_PERFMON_PMCTRL0 + BUBBLES_COUNTER_ID * sizeof(int32_t));

    if (enable) {
        insn_pmctrl |= PMCTRL_INTEN;
        bubbles_pmctrl |= PMCTRL_INTEN;
    } else {
        insn_pmctrl &= ~PMCTRL_INTEN;
        bubbles_pmctrl &= ~PMCTRL_INTEN;
    }

    eri_write(ERI_PERFMON_PMCTRL0 + INSN_COUNTER_ID * sizeof(int32_t), insn_pmctrl);
    eri_write(ERI_PERFMON_PMCTRL0 + BUBBLES_COUNTER_ID * sizeof(int32_t), bubbles_pmctrl);
}

esp_err_t ccomp_timer_impl_init(void)
{
    // Keep track of how many times each counter has overflowed.
    esp_err_t err = esp_intr_alloc(ETS_INTERNAL_PROFILING_INTR_SOURCE, 0,
                                   perf_counter_overflow_handler, NULL, &s_status[xPortGetCoreID()].intr_handle);

    if (err != ESP_OK) {
        return err;
    }

    xtensa_perfmon_init(INSN_COUNTER_ID,
                        XTPERF_CNT_INSN,
                        XTPERF_MASK_INSN_ALL, 0, -1);
    xtensa_perfmon_init(BUBBLES_COUNTER_ID,
                        XTPERF_CNT_BUBBLES,
                        XTPERF_MASK_BUBBLES_ALL, 0, -1);

    set_perfmon_interrupt(true);
    s_status[xPortGetCoreID()].state = PERF_TIMER_IDLE;
    return ESP_OK;
}

esp_err_t ccomp_timer_impl_deinit(void)
{
    set_perfmon_interrupt(false);

    esp_err_t err = esp_intr_free(s_status[xPortGetCoreID()].intr_handle);

    if (err != ESP_OK) {
        return err;
    }

    s_status[xPortGetCoreID()].intr_handle = NULL;
    s_status[xPortGetCoreID()].state = PERF_TIMER_UNINIT;
    return ESP_OK;
}

esp_err_t ccomp_timer_impl_start(void)
{
    s_status[xPortGetCoreID()].state = PERF_TIMER_ACTIVE;
    xtensa_perfmon_start();
    return ESP_OK;
}

esp_err_t IRAM_ATTR ccomp_timer_impl_stop(void)
{
    xtensa_perfmon_stop();
    s_status[xPortGetCoreID()].state = PERF_TIMER_IDLE;
    return ESP_OK;
}

/*
 * Called with interrupts masked, so the overflow handler cannot run. An overflow
 * that is pending, or that happens while the value is read, is counted here.
 */
static int64_t IRAM_ATTR read_counter(int id, int *ovfl)
{
    uint32_t value;

    do {
        update_overflow(id, ovfl);
        value = xtensa_perfmon_value(id);
    } while (eri_read(ERI_PERFMON_PMSTAT0 + id * sizeof(int32_t)) & PMSTAT_OVFL);

    int64_t wraps = *ovfl;
    return (wraps << 32) + value;
}

int64_t IRAM_ATTR ccomp_timer_impl_get_time(void)
{
    portENTER_CRITICAL(&s_lock);
    int64_t insns = read_counter(INSN_COUNTER_ID, &s_status[xPortGetCoreID()].insn_ovfl);
    int64_t bubbles = read_counter(BUBBLES_COUNTER_ID, &s_status[xPortGetCoreID()].bubbles_ovfl);
    portEXIT_CRITICAL(&s_lock);
    return ((insns + bubbles) * 1000000) / esp_clk_cpu_freq();
}

esp_err_t ccomp_timer_impl_reset(void)
{
    xtensa_perfmon_reset(INSN_COUNTER_ID);
    xtensa_perfmon_reset(BUBBLES_COUNTER_ID);
    eri_write(ERI_PERFMON_PMSTAT0 + INSN_COUNTER_ID * sizeof(int32_t), ~0x0);
    eri_write(ERI_PERFMON_PMSTAT0 + BUBBLES_COUNTER_ID * sizeof(int32_t), ~0x0);
    s_status[xPortGetCoreID()].insn_ovfl = 0;
    s_status[xPortGetCoreID()].bubbles_ovfl = 0;
    return ESP_OK;
}

bool ccomp_timer_impl_is_init(void)
{
    return s_status[xPortGetCoreID()].state != PERF_TIMER_UNINIT;
}

bool IRAM_ATTR ccomp_timer_impl_is_active(void)
{
    return s_status[xPortGetCoreID()].state == PERF_TIMER_ACTIVE;
}

void IRAM_ATTR ccomp_timer_impl_lock(void)
{
    portENTER_CRITICAL(&s_lock);
}

void IRAM_ATTR ccomp_timer_impl_unlock(void)
{
    portEXIT_CRITICAL(&s_lock);
}
