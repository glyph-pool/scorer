#pragma once

#include <cstdlib>

#ifdef NDEBUG
#define ASSERT(expression) ((void)0)
#else
#define ASSERT(expression) \
    do {                   \
        if (!(expression)) std::abort(); \
    } while (0)
#endif
