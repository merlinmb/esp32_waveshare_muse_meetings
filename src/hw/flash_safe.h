#pragma once
#include <functional>

// Tasks whose stacks live in PSRAM (to spare internal RAM) must not touch flash: every flash operation,
// NVS reads included, turns the cache off, and IDF asserts that the stack is then in internal RAM.
// flash_safe() runs fn directly on an internal stack, else on one shared internal stack.
// Wrap every Preferences / NVS use that such a task can reach.
void flash_safe_begin();  // before any task with a PSRAM stack starts
void flash_safe(const std::function<void()> &fn);
