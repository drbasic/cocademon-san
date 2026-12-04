#pragma once

#include <stddef.h>

enum { LOG_HISTORY_BYTES = 480 };

void log_history_start(void);
size_t log_history_read(char data[LOG_HISTORY_BYTES]);
