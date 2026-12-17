#include "flash_safe.h"
#include <Arduino.h>
#include <esp_expression_with_stack.h>
#include <esp_memory_utils.h>
#include <esp_cpu.h>
#include <esp_heap_caps.h>

#define SHARED_STACK_BYTES 6144  // Preferences + NVS writes peak at about 3 KB

static SemaphoreHandle_t s_call_mx, s_stack_mx;
static uint8_t *s_stack;
static const std::function<void()> *s_fn;

static void trampoline() { (*s_fn)(); }

void flash_safe_begin() {
  s_call_mx = xSemaphoreCreateMutex();
  s_stack_mx = xSemaphoreCreateMutex();
  s_stack = (uint8_t *)heap_caps_malloc(SHARED_STACK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void flash_safe(const std::function<void()> &fn) {
  if (!esp_ptr_external_ram((const void *)esp_cpu_get_sp())) { fn(); return; }
  configASSERT(s_stack);  // a PSRAM-stack task started before flash_safe_begin(), or no RAM for the stack
  xSemaphoreTake(s_call_mx, portMAX_DELAY);
  s_fn = &fn;
  esp_execute_shared_stack_function(s_stack_mx, s_stack, SHARED_STACK_BYTES, trampoline);
  s_fn = nullptr;
  xSemaphoreGive(s_call_mx);
}
