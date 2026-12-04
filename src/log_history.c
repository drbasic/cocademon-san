#include "log_history.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE history_lock = portMUX_INITIALIZER_UNLOCKED;
static char history[LOG_HISTORY_BYTES];
static size_t next;
static size_t used;

static int record_log(const char *format, va_list args)
{
    char line[256];
    va_list copy;
    va_copy(copy, args);
    const int formatted = vsnprintf(line, sizeof(line), format, copy);
    va_end(copy);

    if (formatted > 0) {
        const size_t length = (size_t)formatted < sizeof(line) ? (size_t)formatted : sizeof(line) - 1;
        portENTER_CRITICAL(&history_lock);
        const size_t first = length < sizeof(history) - next ? length : sizeof(history) - next;
        memcpy(history + next, line, first);
        memcpy(history, line + first, length - first);
        next = (next + length) % sizeof(history);
        used += length;
        if (used > sizeof(history)) {
            used = sizeof(history);
        }
        portEXIT_CRITICAL(&history_lock);
    }

    return vprintf(format, args);
}

void log_history_start(void)
{
    esp_log_set_vprintf(record_log);
}

size_t log_history_read(char data[LOG_HISTORY_BYTES])
{
    portENTER_CRITICAL(&history_lock);
    const size_t length = used;
    const size_t start = (next + sizeof(history) - length) % sizeof(history);
    const size_t first = length < sizeof(history) - start ? length : sizeof(history) - start;
    memcpy(data, history + start, first);
    memcpy(data + first, history, length - first);
    portEXIT_CRITICAL(&history_lock);
    return length;
}
