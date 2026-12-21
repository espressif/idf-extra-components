/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdatomic.h>
#include <stdbool.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_flash_spi_init.h"
#include "esp_private/startup_internal.h"
#include "esp_check.h"
#include "esp_flash_dispatcher.h"
#include "spi_flash_mmap.h"
#include "esp_private/spi_flash_os.h"
#include "esp_memory_utils.h"

static const char *TAG = "flash_dispatcher";

// In no-OS contexts (e.g. coredump, panic handler) the scheduler is gone, so
// the dispatcher task can never run. Detect it and call the real flash ops directly.
static inline bool flash_dispatcher_is_no_os(void)
{
    return spi_flash_guard_get() == &g_flash_guard_no_os_ops;
}

extern esp_err_t __real_esp_flash_read(esp_flash_t *chip, void *buffer, uint32_t address, uint32_t size);
extern esp_err_t __real_esp_flash_write(esp_flash_t *chip, const void *buffer, uint32_t address, uint32_t size);
extern esp_err_t __real_esp_flash_erase_region(esp_flash_t *chip, uint32_t start_address, uint32_t size);
extern esp_err_t __real_esp_flash_erase_chip(esp_flash_t *chip);
extern esp_err_t __real_esp_flash_write_encrypted(esp_flash_t *chip, uint32_t address, const void *buffer, uint32_t length);
extern esp_err_t __real_spi_flash_mmap(size_t src_addr, size_t size, spi_flash_mmap_memory_t memory,
                                       const void **out_ptr, spi_flash_mmap_handle_t *out_handle);
extern esp_err_t __real_spi_flash_mmap_pages(const int *pages, size_t page_count, spi_flash_mmap_memory_t memory,
                                             const void **out_ptr, spi_flash_mmap_handle_t *out_handle);
extern void __real_spi_flash_munmap(spi_flash_mmap_handle_t handle);

// SPI_FLASH_MMAP_DATA became a macro when blocking mmap was introduced.
#if !CONFIG_IDF_TARGET_ESP32 && defined(SPI_FLASH_MMAP_DATA)
#define TRACK_BLOCKING_MMAP 1
#define MMAP_IDLE_BIT BIT(0)

static portMUX_TYPE s_mmap_init_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct flash_mmap_record {
    spi_flash_mmap_handle_t handle;
    struct flash_mmap_record *next;
} flash_mmap_record_t;
#else
#define TRACK_BLOCKING_MMAP 0
#endif

// Operation type for flash requests
typedef enum {
    FLASH_OP_READ = 0,
    FLASH_OP_WRITE,
    FLASH_OP_WRITE_ENCRYPTED,
    FLASH_OP_ERASE_REGION,
    FLASH_OP_ERASE_CHIP,
    FLASH_OP_MMAP,
    FLASH_OP_MMAP_PAGES,
    FLASH_OP_MUNMAP,
} flash_operation_t;

// Structure to hold flash operation requests
typedef struct {
    esp_flash_t *chip;
    flash_operation_t op;            // Operation type to execute
    union {
        struct {
            void *buffer;
            uint32_t address;
            size_t size;
        } read;                 // for FLASH_OP_READ
        struct {
            const void *buffer;
            uint32_t address;
            size_t size;
        } write;          // for FLASH_OP_WRITE
        struct {
            uint32_t address;
            const void *buffer;
            size_t size;
        } write_encrypted;// for FLASH_OP_WRITE_ENCRYPTED
        struct {
            uint32_t start_address;
            size_t size;
        } erase_region;                 // for FLASH_OP_ERASE_REGION
        struct {
            union {
                size_t src_addr;
                const int *pages;
            };
            size_t size;                // Byte length or page count
            spi_flash_mmap_memory_t memory;
            const void **out_ptr;
            spi_flash_mmap_handle_t *out_handle;
        } mmap;                         // for FLASH_OP_MMAP and FLASH_OP_MMAP_PAGES
        struct {
            spi_flash_mmap_handle_t handle;
        } munmap;                       // for FLASH_OP_MUNMAP
    } args;
} flash_operation_request_t;

typedef struct {
    flash_operation_request_t request;  // request slot
    esp_err_t result;                   // result slot
    TaskHandle_t task;
    SemaphoreHandle_t dispatch_mutex;   // serialize concurrent callers
    SemaphoreHandle_t request_sem;      // binary semaphore
    SemaphoreHandle_t result_sem;       // binary semaphore
#if TRACK_BLOCKING_MMAP
    EventGroupHandle_t mmap_event;
    flash_mmap_record_t *blocking_mmaps;
    uint32_t blocking_count;            // Pending and active blocking mappings
    atomic_bool dispatcher_initialized;
#else
    bool dispatcher_initialized;
#endif
} flash_dispatcher_context_t;

// Configuration struct is declared in public header

static flash_dispatcher_context_t s_flash_dispatcher_ctx;

static inline bool flash_dispatcher_should_bypass(void)
{
    return flash_dispatcher_is_no_os() || esp_ptr_in_dram(esp_cpu_get_sp()) || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING;
}

static inline esp_err_t flash_mmap_direct(const flash_operation_request_t *req)
{
    if (req->op == FLASH_OP_MMAP_PAGES) {
        return __real_spi_flash_mmap_pages(req->args.mmap.pages, req->args.mmap.size, req->args.mmap.memory,
                                           req->args.mmap.out_ptr, req->args.mmap.out_handle);
    }
    return __real_spi_flash_mmap(req->args.mmap.src_addr, req->args.mmap.size, req->args.mmap.memory,
                                 req->args.mmap.out_ptr, req->args.mmap.out_handle);
}

#if TRACK_BLOCKING_MMAP
static bool mmap_tracking_enabled(void)
{
    return !flash_dispatcher_is_no_os() && xTaskGetSchedulerState() != taskSCHEDULER_SUSPENDED;
}

static bool flash_operation_writes(flash_operation_t op)
{
    return op == FLASH_OP_WRITE || op == FLASH_OP_WRITE_ENCRYPTED ||
           op == FLASH_OP_ERASE_REGION || op == FLASH_OP_ERASE_CHIP;
}

static void mmap_lock(void)
{
    // Protect early mappings until init hands tracking over to dispatch_mutex.
    if (!s_flash_dispatcher_ctx.dispatcher_initialized) {
        portENTER_CRITICAL(&s_mmap_init_lock);
        if (!s_flash_dispatcher_ctx.dispatcher_initialized) {
            return;
        }
        portEXIT_CRITICAL(&s_mmap_init_lock);
    }
    // The worker's caller already holds dispatch_mutex.
    if (xTaskGetCurrentTaskHandle() != s_flash_dispatcher_ctx.task) {
        xSemaphoreTake(s_flash_dispatcher_ctx.dispatch_mutex, portMAX_DELAY);
    }
}

static void mmap_unlock(void)
{
    if (!s_flash_dispatcher_ctx.dispatcher_initialized) {
        portEXIT_CRITICAL(&s_mmap_init_lock);
    } else if (xTaskGetCurrentTaskHandle() != s_flash_dispatcher_ctx.task) {
        xSemaphoreGive(s_flash_dispatcher_ctx.dispatch_mutex);
    }
}

static void release_blocking_mmap_locked(void)
{
    if (--s_flash_dispatcher_ctx.blocking_count == 0 && s_flash_dispatcher_ctx.dispatcher_initialized) {
        xEventGroupSetBits(s_flash_dispatcher_ctx.mmap_event, MMAP_IDLE_BIT);
    }
}

static esp_err_t flash_dispatcher_mmap(const flash_operation_request_t *req)
{
    flash_dispatcher_context_t *ctx = &s_flash_dispatcher_ctx;
    if (!(req->args.mmap.memory & SPI_FLASH_MMAP_FLAG_BLOCKS_WRITE) || !mmap_tracking_enabled()) {
        return flash_mmap_direct(req);
    }

    flash_mmap_record_t *record = heap_caps_malloc(sizeof(*record), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(record, ESP_ERR_NO_MEM, TAG, "allocate mmap record failed");

    // Reserve before mapping so a dispatched write cannot overtake a DRAM caller.
    mmap_lock();
    if (ctx->blocking_count++ == 0 && ctx->dispatcher_initialized) {
        xEventGroupClearBits(ctx->mmap_event, MMAP_IDLE_BIT);
    }
    mmap_unlock();

    esp_err_t ret = flash_mmap_direct(req);
    mmap_lock();
    if (ret == ESP_OK && req->args.mmap.out_handle != NULL) {
        record->handle = *req->args.mmap.out_handle;
        record->next = ctx->blocking_mmaps;
        ctx->blocking_mmaps = record;
        mmap_unlock();
    } else {
        release_blocking_mmap_locked();
        mmap_unlock();
        heap_caps_free(record);
    }
    return ret;
}

static void flash_dispatcher_munmap(spi_flash_mmap_handle_t handle)
{
    if (!mmap_tracking_enabled()) {
        __real_spi_flash_munmap(handle);
        return;
    }

    // Detach before IDF can reuse the handle, but block writes until unmap returns.
    mmap_lock();
    flash_mmap_record_t **link = &s_flash_dispatcher_ctx.blocking_mmaps;
    while (*link && (*link)->handle != handle) {
        link = &(*link)->next;
    }
    flash_mmap_record_t *record = *link;
    if (record) {
        *link = record->next;
    }
    mmap_unlock();

    __real_spi_flash_munmap(handle);
    if (record) {
        mmap_lock();
        release_blocking_mmap_locked();
        mmap_unlock();
        heap_caps_free(record);
    }
}
#else
#define flash_dispatcher_mmap flash_mmap_direct
#define flash_dispatcher_munmap __real_spi_flash_munmap
#endif

static void flash_dispatcher_task(void *arg)
{
    while (true) {
        xSemaphoreTake(s_flash_dispatcher_ctx.request_sem, portMAX_DELAY);

        const flash_operation_request_t *req = &s_flash_dispatcher_ctx.request;
        esp_err_t result;

        switch (req->op) {
        case FLASH_OP_READ:
            result = __real_esp_flash_read(req->chip,
                                           req->args.read.buffer,
                                           req->args.read.address,
                                           req->args.read.size);
            break;
        case FLASH_OP_WRITE:
            result = __real_esp_flash_write(req->chip,
                                            req->args.write.buffer,
                                            req->args.write.address,
                                            req->args.write.size);
            break;
        case FLASH_OP_WRITE_ENCRYPTED:
            result = __real_esp_flash_write_encrypted(req->chip,
                                                      req->args.write_encrypted.address,
                                                      req->args.write_encrypted.buffer,
                                                      req->args.write_encrypted.size);
            break;
        case FLASH_OP_ERASE_REGION:
            result = __real_esp_flash_erase_region(req->chip,
                                                   req->args.erase_region.start_address,
                                                   req->args.erase_region.size);
            break;
        case FLASH_OP_ERASE_CHIP:
            result = __real_esp_flash_erase_chip(req->chip);
            break;
        case FLASH_OP_MMAP:
        case FLASH_OP_MMAP_PAGES:
            result = flash_dispatcher_mmap(req);
            break;
        case FLASH_OP_MUNMAP:
            flash_dispatcher_munmap(req->args.munmap.handle);
            result = ESP_OK;
            break;
        default:
            ESP_EARLY_LOGE(TAG, "Unsupported flash operation type: %d", (int)req->op);
            result = ESP_FAIL;
            break;
        }

        // Publish result and wake up the caller waiting on result_sem.
        s_flash_dispatcher_ctx.result = result;
        xSemaphoreGive(s_flash_dispatcher_ctx.result_sem);
    }
}

esp_err_t esp_flash_dispatcher_init(const esp_flash_dispatcher_config_t *cfg)
{
    if (s_flash_dispatcher_ctx.dispatcher_initialized) {
        ESP_EARLY_LOGE(TAG, "flash dispatcher already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ESP_ERR_NO_MEM;
    s_flash_dispatcher_ctx.dispatch_mutex = xSemaphoreCreateMutexWithCaps(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(s_flash_dispatcher_ctx.dispatch_mutex, ESP_ERR_NO_MEM, err, TAG, "create dispatch mutex failed");

    s_flash_dispatcher_ctx.request_sem = xSemaphoreCreateBinaryWithCaps(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(s_flash_dispatcher_ctx.request_sem, ESP_ERR_NO_MEM, err, TAG, "create request semaphore failed");

    s_flash_dispatcher_ctx.result_sem = xSemaphoreCreateBinaryWithCaps(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(s_flash_dispatcher_ctx.result_sem, ESP_ERR_NO_MEM, err, TAG, "create result semaphore failed");

#if TRACK_BLOCKING_MMAP
    s_flash_dispatcher_ctx.mmap_event = xEventGroupCreateWithCaps(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(s_flash_dispatcher_ctx.mmap_event, ESP_ERR_NO_MEM, err, TAG, "create mmap event failed");
    // Start clear: a pre-init mapping may still be active. Writers check blocking_count first.
#endif

    BaseType_t rc = xTaskCreatePinnedToCoreWithCaps(flash_dispatcher_task,
                                                    "flash_dispatcher",
                                                    cfg->task_stack_size,
                                                    NULL,
                                                    cfg->task_priority,
                                                    &s_flash_dispatcher_ctx.task,
                                                    cfg->task_core_id,
                                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_GOTO_ON_FALSE(rc == pdPASS, ESP_ERR_INVALID_STATE, err, TAG, "create flash dispatcher task failed");

#if TRACK_BLOCKING_MMAP
    portENTER_CRITICAL(&s_mmap_init_lock);
    s_flash_dispatcher_ctx.dispatcher_initialized = true;
    portEXIT_CRITICAL(&s_mmap_init_lock);
#else
    s_flash_dispatcher_ctx.dispatcher_initialized = true;
#endif
    return ESP_OK;

err:
    if (s_flash_dispatcher_ctx.dispatch_mutex != NULL) {
        vSemaphoreDeleteWithCaps(s_flash_dispatcher_ctx.dispatch_mutex);
        s_flash_dispatcher_ctx.dispatch_mutex = NULL;
    }
    if (s_flash_dispatcher_ctx.request_sem != NULL) {
        vSemaphoreDeleteWithCaps(s_flash_dispatcher_ctx.request_sem);
        s_flash_dispatcher_ctx.request_sem = NULL;
    }
    if (s_flash_dispatcher_ctx.result_sem != NULL) {
        vSemaphoreDeleteWithCaps(s_flash_dispatcher_ctx.result_sem);
        s_flash_dispatcher_ctx.result_sem = NULL;
    }
#if TRACK_BLOCKING_MMAP
    if (s_flash_dispatcher_ctx.mmap_event != NULL) {
        vEventGroupDeleteWithCaps(s_flash_dispatcher_ctx.mmap_event);
        s_flash_dispatcher_ctx.mmap_event = NULL;
    }
#endif
    return ret;
}

static esp_err_t flash_dispatcher_execute(const flash_operation_request_t *request, const char *op_name)
{
    ESP_RETURN_ON_FALSE(s_flash_dispatcher_ctx.dispatcher_initialized, ESP_ERR_INVALID_STATE, TAG, "flash dispatcher is not initialized");

    xSemaphoreTake(s_flash_dispatcher_ctx.dispatch_mutex, portMAX_DELAY);
#if TRACK_BLOCKING_MMAP
    // Leave the slot available for munmap while waiting for the last mapping.
    while (flash_operation_writes(request->op) && s_flash_dispatcher_ctx.blocking_count) {
        xSemaphoreGive(s_flash_dispatcher_ctx.dispatch_mutex);
        xEventGroupWaitBits(s_flash_dispatcher_ctx.mmap_event, MMAP_IDLE_BIT, pdFALSE, pdTRUE, portMAX_DELAY);
        xSemaphoreTake(s_flash_dispatcher_ctx.dispatch_mutex, portMAX_DELAY);
    }
#endif

    // Publish the request into the shared slot and wake the worker.
    s_flash_dispatcher_ctx.request = *request;
    xSemaphoreGive(s_flash_dispatcher_ctx.request_sem);

    if (xSemaphoreTake(s_flash_dispatcher_ctx.result_sem, portMAX_DELAY) != pdTRUE) {
        xSemaphoreGive(s_flash_dispatcher_ctx.dispatch_mutex);
        ESP_EARLY_LOGE(TAG, "Failed to receive %s result from queue", op_name ? op_name : "flash");
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t operation_result = s_flash_dispatcher_ctx.result;

    xSemaphoreGive(s_flash_dispatcher_ctx.dispatch_mutex);
    return operation_result;
}

esp_err_t __wrap_esp_flash_read(esp_flash_t *chip, void *buffer, uint32_t address, uint32_t size)
{
    if (flash_dispatcher_should_bypass()) {
        return __real_esp_flash_read(chip, buffer, address, size);
    }
    flash_operation_request_t request = {
        .chip = chip,
        .op = FLASH_OP_READ,
        .args.read = {
            .buffer = buffer,
            .address = address,
            .size = size,
        },
    };
    return flash_dispatcher_execute(&request, "flash read");
}

esp_err_t __wrap_esp_flash_write(esp_flash_t *chip, const void *buffer, uint32_t address, uint32_t size)
{
    if (flash_dispatcher_should_bypass()) {
        return __real_esp_flash_write(chip, buffer, address, size);
    }
    flash_operation_request_t request = {
        .chip = chip,
        .op = FLASH_OP_WRITE,
        .args.write = {
            .buffer = buffer,
            .address = address,
            .size = size,
        },
    };
    return flash_dispatcher_execute(&request, "flash write");
}

esp_err_t __wrap_esp_flash_write_encrypted(esp_flash_t *chip, uint32_t address, const void *buffer, uint32_t size)
{
    if (flash_dispatcher_should_bypass()) {
        return __real_esp_flash_write_encrypted(chip, address, buffer, size);
    }
    flash_operation_request_t request = {
        .chip = chip,
        .op = FLASH_OP_WRITE_ENCRYPTED,
        .args.write_encrypted = {
            .address = address,
            .buffer = buffer,
            .size = size,
        },
    };
    return flash_dispatcher_execute(&request, "flash write_encrypted");
}

esp_err_t __wrap_esp_flash_erase_region(esp_flash_t *chip, uint32_t start_address, uint32_t size)
{
    if (flash_dispatcher_should_bypass()) {
        return __real_esp_flash_erase_region(chip, start_address, size);
    }
    flash_operation_request_t request = {
        .chip = chip,
        .op = FLASH_OP_ERASE_REGION,
        .args.erase_region = {
            .start_address = start_address,
            .size = size,
        },
    };
    return flash_dispatcher_execute(&request, "flash erase_region");
}

esp_err_t __wrap_esp_flash_erase_chip(esp_flash_t *chip)
{
    if (flash_dispatcher_should_bypass()) {
        return __real_esp_flash_erase_chip(chip);
    }
    flash_operation_request_t request = {
        .chip = chip,
        .op = FLASH_OP_ERASE_CHIP,
    };
    return flash_dispatcher_execute(&request, "flash erase_chip");
}

esp_err_t __wrap_spi_flash_mmap(size_t src_addr, size_t size, spi_flash_mmap_memory_t memory,
                                const void **out_ptr, spi_flash_mmap_handle_t *out_handle)
{
    bool bypass = flash_dispatcher_should_bypass();
    if (!TRACK_BLOCKING_MMAP && bypass) {
        return __real_spi_flash_mmap(src_addr, size, memory, out_ptr, out_handle);
    }
    flash_operation_request_t request = {
        .chip = NULL,
        .op = FLASH_OP_MMAP,
        .args.mmap = {
            .src_addr = src_addr,
            .size = size,
            .memory = memory,
            .out_ptr = out_ptr,
            .out_handle = out_handle,
        },
    };
    return bypass ? flash_dispatcher_mmap(&request) : flash_dispatcher_execute(&request, "spi_flash_mmap");
}

esp_err_t __wrap_spi_flash_mmap_pages(const int *pages, size_t page_count, spi_flash_mmap_memory_t memory,
                                      const void **out_ptr, spi_flash_mmap_handle_t *out_handle)
{
    bool bypass = flash_dispatcher_should_bypass();
    if (!TRACK_BLOCKING_MMAP && bypass) {
        return __real_spi_flash_mmap_pages(pages, page_count, memory, out_ptr, out_handle);
    }
    flash_operation_request_t request = {
        .chip = NULL,
        .op = FLASH_OP_MMAP_PAGES,
        .args.mmap = {
            .pages = pages,
            .size = page_count,
            .memory = memory,
            .out_ptr = out_ptr,
            .out_handle = out_handle,
        },
    };
    return bypass ? flash_dispatcher_mmap(&request) : flash_dispatcher_execute(&request, "spi_flash_mmap_pages");
}

void __wrap_spi_flash_munmap(spi_flash_mmap_handle_t handle)
{
    if (flash_dispatcher_should_bypass()) {
        flash_dispatcher_munmap(handle);
        return;
    }
    flash_operation_request_t request = {
        .chip = NULL,
        .op = FLASH_OP_MUNMAP,
        .args.munmap = {
            .handle = handle,
        },
    };
    (void)flash_dispatcher_execute(&request, "spi_flash_munmap");
}
