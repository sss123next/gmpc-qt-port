/**
 * @file mem.cpp
 * @brief Реализация releaseFreePages().
 */

#include "tools/mem.h"

#if defined(__linux__)
#  include <features.h>   // __GLIBC__; на других libc макрос остаётся неопределённым
#endif

#if defined(__GLIBC__)
#  include <malloc.h>
#endif

void releaseFreePages()
{
#if defined(__GLIBC__)
    // Арены других ниток trim не задевает — см. правила вызова в mem.h.
    malloc_trim(0);
#endif
}
