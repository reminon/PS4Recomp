// SPDX-License-Identifier: GPL-2.0-or-later
//
// Bridge to 3rdparty/shadgpu, shadPS4's video core, GnmDriver and VideoOut built as a library
// (docs/shadgpu-port.md). With PS4_GPU=shadgpu in the environment, every sceGnm* and sceVideoOut*
// shim that shadgpu implements calls it instead of the runtime's own renderer.
#ifndef PS4_SHADGPU_H
#define PS4_SHADGPU_H

#include "recomp_context.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Whether shadgpu replaces the runtime's GPU stack in this process: the library is linked, the
// environment asks for it and the guest address space has the identity view it needs.
int ps4_shadgpu_active(void);

// Calls the shadgpu function registered under nid with the guest's argument registers (rdi, rsi,
// rdx, rcx, r8, r9, then the stack, and xmm0-7). Returns 1 when it ran (rax holds the result
// and the guest return address is still to be popped), 0 when the shim must run its own code.
int ps4_shadgpu_forward(GuestContext *ctx, const char *nid);

// A guest access to a page shadgpu tracks faulted at host address fault_addr: 1 when handled.
int ps4_shadgpu_fault(void *ucontext, void *fault_addr);

// The runtime is about to write size bytes at host_ptr inside guest memory from the kernel side (a
// file read into a guest buffer). Page tracking cannot see such writes and they fail on protected
// pages, so call this first. Does nothing when shadgpu is not active.
void ps4_shadgpu_guest_write(const void *host_ptr, size_t size);

#ifdef __cplusplus
}
#endif

// First statement of a shim that shadgpu implements.
#define SHADGPU_FORWARD(nid)                                                                       \
    do {                                                                                           \
        if (ps4_shadgpu_forward(ctx, nid)) {                                                       \
            SHIM_RETURN();                                                                         \
        }                                                                                          \
    } while (0)

#endif
