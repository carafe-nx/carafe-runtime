#ifndef TEST_FILE_SYSTEM_RESULT_H
#define TEST_FILE_SYSTEM_RESULT_H

#include <stdint.h>

typedef int32_t Result;
#define R_FAILED(result) ((result) != 0)
#define R_SUCCEEDED(result) ((result) == 0)

#endif
