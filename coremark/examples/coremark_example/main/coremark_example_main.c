/*
 * SPDX-FileCopyrightText: 2019-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */

#include <stdio.h>
#include "sdkconfig.h"

#define CPU_FREQ CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ

// Entry point of coremark benchmark
extern int main(void);

void app_main(void)
{
    printf("Running coremark...\n");
    main();
    printf("CPU frequency: %d MHz\n", CPU_FREQ);
}
