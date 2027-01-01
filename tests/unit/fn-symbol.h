/* fn-symbol.h - resolve a symbol with dlsym() without casting void * to a function pointer.
 *
 * POSIX specifies dlsym() as returning void *, and ISO C forbids converting an object pointer to a
 * function pointer (-Wpedantic). The cast used to be everywhere in the test harnesses; copying the
 * bits is what the cast means on every ABI we build for, and it is the portability idiom the
 * standard actually permits.
 *
 * SPDX-License-Identifier: 0BSD
 */
#ifndef DINIT_TEST_FN_SYMBOL_H
#define DINIT_TEST_FN_SYMBOL_H

#include <dlfcn.h>
#include <string.h>

/* Copy the address of `name` into `*dest`. dest_size must be sizeof(*dest). Returns false when the
 * symbol is missing (the caller decides whether that is a skip or a failure). */
static inline bool fn_symbol_resolve(void *dest, size_t dest_size, void *dc23_handle, const char *name)
{
    void *sym = dlsym(dc23_handle, name);
    if (sym == NULL) {
        memset(dest, 0, dest_size);
        return false;
    }
    memcpy(dest, &sym, dest_size);
    return true;
}

#endif
