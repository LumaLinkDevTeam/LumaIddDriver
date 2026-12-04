// SPDX-License-Identifier: MS-PL
#pragma once

#include <cstdio>
#include <cstdlib>

// Stays active in Release. Use only inside functions returning int: on failure
// it prints the location and returns EXIT_FAILURE.
#define LUMAIDD_TEST_ASSERT(expr)                                                                  \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::fprintf(stderr, "%s:%d: assertion failed: %s\n", __FILE__, __LINE__, #expr);      \
            return EXIT_FAILURE;                                                                   \
        }                                                                                          \
    } while (false)
