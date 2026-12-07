#ifndef CARAFE_WINE_FRONTEND_RUNTIME_LOG_H
#define CARAFE_WINE_FRONTEND_RUNTIME_LOG_H

#include <stddef.h>

#include "status.h"

RuntimeStatus wine_frontend_locate_runtime_log(void);
const char *wine_frontend_runtime_log_path(void);
RuntimeStatus wine_frontend_locate_recovery(char *path, size_t capacity);

#endif
