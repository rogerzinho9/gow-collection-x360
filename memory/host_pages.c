#include "host_pages.h"

#if defined(__PPC__) || defined(__powerpc__)

#include "xsdk/kernel.h"

void *gow_host_reserve(uint32_t size)
{
	void *base = 0;
	uint32_t bytes = size;
	if (!NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_RESERVE, PAGE_READWRITE, 0)))
		return 0;
	return base;
}

bool gow_host_commit(void *address, uint32_t size)
{
	void *base = address;
	uint32_t bytes = size;
	/* Committed pages come back zero-filled. */
	return NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0)) && base == address;
}

void gow_host_release(void *address, uint32_t size)
{
	(void)size;
	void *base = address;
	uint32_t bytes = 0;
	NtFreeVirtualMemory(&base, &bytes, MEM_RELEASE, 0);
}

#else

#include <sys/mman.h>

void *gow_host_reserve(uint32_t size)
{
	void *p = mmap(0, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	return p == MAP_FAILED ? 0 : p;
}

bool gow_host_commit(void *address, uint32_t size)
{
	return mprotect(address, size, PROT_READ | PROT_WRITE) == 0;
}

void gow_host_release(void *address, uint32_t size)
{
	munmap(address, size);
}

#endif
