#ifndef GOW_HOST_PAGES_H
#define GOW_HOST_PAGES_H

/* Host virtual memory under guest memory: reserve address space without RAM, then commit pieces of it.
 * Xbox 360: NtAllocateVirtualMemory / NtFreeVirtualMemory (xsdk). Elsewhere (host-side tests): mmap/mprotect. */

#include <stdbool.h>
#include <stdint.h>

#define GOW_HOST_COMMIT_GRANULE 0x10000u

/* Reserved, inaccessible address space; 0 on failure. */
void *gow_host_reserve(uint32_t size);
/* Makes [address, address + size) read/write, zero-filled. address/size multiples of GOW_HOST_COMMIT_GRANULE. */
bool gow_host_commit(void *address, uint32_t size);
void gow_host_release(void *address, uint32_t size);

#endif
