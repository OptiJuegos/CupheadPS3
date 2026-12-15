/* The process heap's large blocks by the code that asked for them: a diagnostic, live only in an ELF linked with
 * link_ps3_probe.ps1 -HeapCensus (malloc, calloc, realloc and free wrapped by the linker). */
#ifndef PS3_HEAP_CENSUS_H
#define PS3_HEAP_CENSUS_H

/* Prints the callers holding the most bytes in large blocks now (addresses for addr2line on the unstripped ELF);
 * nothing in an ELF linked without the census. */
void ps3_heap_census_print(long frame);

#endif
