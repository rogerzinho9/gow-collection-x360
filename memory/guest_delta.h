#ifndef GOW_GUEST_DELTA_H
#define GOW_GUEST_DELTA_H

/* host = guest + this, for every guest address (guest_memory.h); a constant, so a guest access is one instruction or two */
#if defined(__PPC__) || defined(__powerpc__)
#define GOW_GUEST_DELTA 0x90000000u /* the window, 0x80F00000.., at 0x10F00000..: 32 bits wrap */
#else
#define GOW_GUEST_DELTA 0x200000000000ull /* host-side tests, 64-bit */
#endif

#endif
