#pragma once

#include <stddef.h>

typedef void (*history_emit_fn)(const char* data, size_t len, void* ctx);

void init_history(void);
void add_history(const char* data, size_t len);
size_t history_replay(history_emit_fn emit, void* ctx);
