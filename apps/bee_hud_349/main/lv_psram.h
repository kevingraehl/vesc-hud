#pragma once
/* LVGL 8 allocator -> PSRAM. Pulled in by managed_components/lvgl__lvgl/src/misc/lv_mem.c through
 * CONFIG_LV_MEM_CUSTOM_INCLUDE (relative path from that file). Without this, LVGL's many small
 * objects landed in internal RAM and FreeRTOS tasks failed to start (2026-11-16). */
#include <stddef.h>
#include "esp_heap_caps.h"
static inline void *lv_psram_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static inline void *lv_psram_realloc(void *p, size_t n) { return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static inline void lv_psram_free(void *p) { heap_caps_free(p); }
#undef LV_MEM_CUSTOM_ALLOC
#undef LV_MEM_CUSTOM_REALLOC
#undef LV_MEM_CUSTOM_FREE
#define LV_MEM_CUSTOM_ALLOC   lv_psram_malloc
#define LV_MEM_CUSTOM_REALLOC lv_psram_realloc
#define LV_MEM_CUSTOM_FREE    lv_psram_free
