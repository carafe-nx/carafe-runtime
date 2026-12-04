#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "logging.h"
#include "runtime.h"

enum {
    COMBINED_BUDGET = 512 * 1024 * 1024,
    TERMINAL_RESERVE = 64 * 1024,
    URGENT_RESERVE = 256 * 1024,
    URGENT_LIMIT = COMBINED_BUDGET / 2 - TERMINAL_RESERVE,
    NORMAL_LIMIT = URGENT_LIMIT - URGENT_RESERVE,
    MAX_RECORD_BYTES = 1023
};

static const char marker[] = "[LOG] the log reached its 256 MiB budget; only terminal lines follow\n";

static void check_status(RuntimeStatus actual, RuntimeStatus expected, const char *expression, unsigned int line)
{
    if (actual != expected) {
        fprintf(stderr, "line %u: %s returned %d, expected %d\n", line, expression, actual, expected);
        exit(EXIT_FAILURE);
    }
}

#define EXPECT(expression, expected) check_status((expression), (expected), #expression, __LINE__)
#define OK(expression) EXPECT((expression), RUNTIME_STATUS_OK)

static void fill_log(RuntimeContext *runtime, size_t remaining, const char *prefix)
{
    char record[MAX_RECORD_BYTES];
    size_t minimum = strlen(prefix) + 1;
    memset(record, 'x', sizeof(record));
    memcpy(record, prefix, minimum - 1);
    while (remaining > sizeof(record)) {
        size_t size = remaining < sizeof(record) + minimum ? remaining - minimum : sizeof(record);
        record[size - 1] = '\0';
        OK(logging_write(runtime, record));
        record[size - 1] = 'x';
        remaining -= size;
    }
    if (remaining != 0) {
        record[remaining - 1] = '\0';
        OK(logging_write(runtime, record));
    }
}

int main(void)
{
    RuntimeContext *runtime;
    OK(runtime_create(&runtime));
    OK(runtime_register_module(runtime, &logging_module));
    OK(runtime_initialize(runtime));
    EXPECT(logging_open(runtime, "autorun_runtime.log", COMBINED_BUDGET + 1u),
           RUNTIME_STATUS_INVALID_ARGUMENT);
    OK(logging_open(runtime, "autorun_runtime.log", 0));
    EXPECT(logging_open_mirror(runtime, "./AUTORUN_RUNTIME.LOG"), RUNTIME_STATUS_INVALID_ARGUMENT);
    OK(logging_open_mirror(runtime, "game.log"));

    fill_log(runtime, NORMAL_LIMIT, "");
    EXPECT(logging_write(runtime, "normal overflow"), RUNTIME_STATUS_LIMIT_REACHED);
    EXPECT(logging_write(runtime, "duplicate normal overflow"), RUNTIME_STATUS_LIMIT_REACHED);
    fill_log(runtime, URGENT_RESERVE - (sizeof(marker) - 1), "[EXC]");
    EXPECT(logging_write(runtime, "[FAIL] urgent overflow"), RUNTIME_STATUS_LIMIT_REACHED);
    OK(logging_write(runtime, "[EXIT] final exit"));
    EXPECT(logging_write(runtime, "[EXIT] duplicate exit"), RUNTIME_STATUS_LIMIT_REACHED);
    OK(logging_write(runtime, "[LIFECYCLE] final status"));
    OK(logging_write(runtime, "[LIFECYCLE] verdict ok"));
    OK(runtime_destroy(runtime));
    return 0;
}
