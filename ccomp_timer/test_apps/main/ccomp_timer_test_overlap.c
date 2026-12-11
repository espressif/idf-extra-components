/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
#include <stdint.h>
#include <stdlib.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_private/esp_clk.h"
#include "ccomp_timer.h"
#include "freertos/FreeRTOS.h"

#include "unity.h"

#if __XTENSA__

/*
 * Each block is 8 instructions. The flash variant loads one word from flash
 * and moves to the next cache line, so in flash code most blocks wait for an
 * instruction fetch miss and a data miss at about the same time. The reference
 * variant replaces the load by an ALU instruction and runs from IRAM, so it has
 * the same instruction count and no cache miss.
 */
#define TEST_LINE_SIZE          32
#define TEST_INSNS_PER_BLOCK    8
#define TEST_BLOCKS             2048
#define TEST_PASSES             4
#define TEST_REF_BLOCKS         64
#define TEST_WINDOW_SIZE        (TEST_BLOCKS * TEST_LINE_SIZE)
#define TEST_WINDOWS            3

#define STR_(x)                 #x
#define STR(x)                  STR_(x)

#define BLOCK_LOAD  "l32i %1, %0, 0\n addi %0, %0, 32\n nop\n nop\n nop\n nop\n nop\n nop\n"
#define BLOCK_ALU   "addi %1, %0, 0\n addi %0, %0, 32\n nop\n nop\n nop\n nop\n nop\n nop\n"

static const char *TAG = "test_ccomp_timer";

static const uint8_t s_flash_data[TEST_WINDOWS * TEST_WINDOW_SIZE] __attribute__((aligned(TEST_LINE_SIZE))) = {1};

static volatile uint32_t s_sink;

static __attribute__((noinline)) uint32_t flash_code_flash_data(const uint8_t *p)
{
    uint32_t t;
    __asm__ volatile(".rept " STR(TEST_BLOCKS) "\n" BLOCK_LOAD ".endr\n" : "+r"(p), "=&r"(t) :: "memory");
    return t;
}

static __attribute__((noinline)) IRAM_ATTR uint32_t iram_code_no_data(const uint8_t *p)
{
    uint32_t t = 0;
    for (int i = 0; i < TEST_BLOCKS / TEST_REF_BLOCKS; i++) {
        __asm__ volatile(".rept " STR(TEST_REF_BLOCKS) "\n" BLOCK_ALU ".endr\n" : "+r"(p), "=&r"(t) :: "memory");
    }
    return t;
}

static int64_t IRAM_ATTR time_passes(uint32_t (*func)(const uint8_t *))
{
    static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    uint32_t sink = 0;

    portENTER_CRITICAL(&mux);
    ccomp_timer_start();
    for (int i = 0; i < TEST_PASSES; i++) {
        // Walk a window that the previous pass did not touch, so that every load misses
        sink += func(s_flash_data + (i % TEST_WINDOWS) * TEST_WINDOW_SIZE);
    }
    int64_t t = ccomp_timer_stop();
    portEXIT_CRITICAL(&mux);

    s_sink += sink;
    return t;
}

TEST_CASE("instruction and data cache misses at the same time", "[ccomp_timer]")
{
    int64_t t_ref = time_passes(iram_code_no_data);
    int64_t t_miss = time_passes(flash_code_flash_data);

    // A core that issues one instruction per cycle needs at least one cycle per instruction
    int64_t insns = (int64_t)TEST_PASSES * TEST_BLOCKS * TEST_INSNS_PER_BLOCK;
    int64_t t_min = insns * 1000000 / esp_clk_cpu_freq();
    float error = (llabs(t_ref - t_miss) / (float)t_ref) * 100.0f;

    ESP_LOGI(TAG, "Reference Time(us): %lld    Compensated Time(us): %lld    Lower Bound(us): %lld    Error(%%): %f",
             (long long)t_ref, (long long)t_miss, (long long)t_min, error);

    TEST_ASSERT_GREATER_OR_EQUAL_INT32((int32_t)t_min, (int32_t)t_miss);
    TEST_ASSERT(error <= 10.0f);
}

#endif // __XTENSA__
