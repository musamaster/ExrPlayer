/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright Contributors to the OpenEXR Project.
 *
 * Default allocation hooks from OpenEXRCore memory.c for the private Huffman
 * fallback, without a second definition of its public allocator setter.
 */

#include "internal_memory.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <stdlib.h>
#endif

void* internal_exr_alloc(size_t bytes)
{
#ifdef _WIN32
    return HeapAlloc(GetProcessHeap(), 0, bytes);
#else
    return malloc(bytes);
#endif
}

void internal_exr_free(void* ptr)
{
    if (!ptr)
        return;

#ifdef _WIN32
    HeapFree(GetProcessHeap(), 0, ptr);
#else
    free(ptr);
#endif
}
