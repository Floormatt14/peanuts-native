// Where a module's read-only+execute text seal ends. One rule, in a header, because two places must agree exactly:
// loader.c maps the module with it and hle_svc.c answers svc QueryMemory from it. They disagreed once - the mapping
// stopped at data_off while the report sealed round16K(text_end) - and a code mod that recognises a module by three
// consecutive QueryMemory answers (Code/RX, then Code/R, then CodeData/RW) then dropped the module whose data page the
// report called read-only: rtld, whose rodata sits 4 KB above its text end. docs/reference/memory.md has the mechanism.
// The 16 KB unit is the NSO layout's own, not a host fact; the clamp at data_off uses the host's page, because that is
// all mprotect can express. A page holding the tail of text and the start of data therefore stays writable, and a
// caller that seals nothing says so (loader.c, once per module at map time - never here, which runs per query).
#ifndef DM_SEAL_END_H
#define DM_SEAL_END_H
#include <unistd.h>
#include "dm.h"
static inline uint64_t dm_seal_end(const module_t *m) {
    static uint64_t pg;   // cached: module_data_query runs once per svc QueryMemory, which is a hot path
    if (!pg) { pg = (uint64_t)getpagesize(); if (pg < 0x1000) pg = 0x1000; }
    uint64_t rx = (m->text_end + 0x3FFF) & ~0x3FFFull;
    if (m->data_off && m->data_off < rx) {
        uint64_t d = m->data_off & ~(pg - 1);
        if (d < rx) rx = d;
    }
    return rx;
}
#endif
