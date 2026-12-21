//  SPDX-License-Identifier: GPL-2.0-only
//
//  bmf_iokit.hpp
//  YogaSMC
//
//  Kernel-only adapter bridging freestanding bmfparser 2.0 (BmfDocument)
//  to IOKit OSObject trees published in IORegistry.

#ifndef bmf_iokit_hpp
#define bmf_iokit_hpp

#ifdef KERNEL

#include "bmfparser/bmf_core.hpp"
#include <IOKit/acpi/IOACPIPlatformDevice.h>

// Returns a BmfAllocator backed by IOMalloc / IOFree.
BmfAllocator bmf_iokit_allocator();

// Convert a parsed BmfDocument into the compact 1B IORegistry OSDictionary
// layout (mirrors bmf_emit_json()). Caller must release the returned object.
// Returns nullptr on allocation failure.
OSDictionary *bmf_to_osdictionary(const BmfDocument &doc);

#endif  // KERNEL

#endif  // bmf_iokit_hpp
