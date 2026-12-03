#pragma once

#include <stdbool.h>
#include <stddef.h>

#define DEVICE_NAME_LEN 23U

/* An empty stored name selects the default controller name. */
bool device_name_valid_n(const char *name, size_t capacity);
