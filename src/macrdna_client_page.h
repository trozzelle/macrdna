/*
 * macrdna: macrdna_client_page.h
 *
 * The page size of every mapping a macrdna client makes: the 16 KiB page of the Apple Silicon
 * host, which is also the granule of the DART slab pool and of the driver's address space.
 *
 * An arm64 process runs on that page size. An x86_64 process does not: Rosetta 2 gives it 4 KiB
 * pages, so getpagesize() answers 4096, mmap() returns addresses that are only 4 KiB aligned and
 * a length rounded to 4 KiB is not a whole number of the pages the daemon maps. Client code that
 * builds mappings for macrdnad rounds lengths and aligns addresses to MACRDNA_CLIENT_PAGE_SIZE
 * instead, on every architecture.
 *
 * Including this header also makes getpagesize() answer MACRDNA_CLIENT_PAGE_SIZE in the
 * including translation unit. libmlg_drm (third_party/mac_linuxgpu, never modified) rounds its
 * mmap() lengths with getpagesize(), so the Makefile force-includes this header when it
 * compiles that file (-include src/macrdna_client_page.h). <unistd.h> comes first so that its
 * declaration of getpagesize() is not rewritten by the macro.
 */
#ifndef MACRDNA_CLIENT_PAGE_H
#define MACRDNA_CLIENT_PAGE_H

#include <unistd.h>

#define MACRDNA_CLIENT_PAGE_SIZE 16384u

#undef getpagesize
#define getpagesize() ((int)MACRDNA_CLIENT_PAGE_SIZE)

#endif /* MACRDNA_CLIENT_PAGE_H */
