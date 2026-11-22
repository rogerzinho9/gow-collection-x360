# Guest memory

This module must provide the Vita address space and allocation behavior expected by statically recompiled game
modules, using Xbox title memory underneath. The current Xenon call seam only dispatches an entry function; it does
not allocate or map guest memory yet. Keep guest-address mapping explicit: translated code and Vita HLE calls
exchange guest addresses, not host pointers.
