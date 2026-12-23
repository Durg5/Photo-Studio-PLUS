#pragma once
#include <cstdio>

inline int g_failed = 0;
#define CHECK(x)                                               \
    do {                                                       \
        if (!(x)) {                                            \
            ++g_failed;                                        \
            std::printf("line %d failed: %s\n", __LINE__, #x); \
        }                                                      \
    } while (0)
