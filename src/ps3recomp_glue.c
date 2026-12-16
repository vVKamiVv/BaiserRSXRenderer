/* SPDX-License-Identifier: MPL-2.0 */
/*
 * The renderer as a ps3recomp backend: the entry points that ps3recomp's project template (templates/project/main.cpp)
 * and host harness (runtime/host/host_posix.c) call once this repository's patches/ps3recomp are applied.
 *
 * Built only together with ps3recomp (the baiser_rsx_ps3recomp target). It reaches ps3recomp through the four
 * symbols declared below, so it needs none of ps3recomp's headers.
 *
 * BRR_HEADLESS=1 runs without a window: flips then only fill the frame brr_backend_readback_center reads.
 */
#include "brr/brr.h"

#include <stdio.h>
#include <stdlib.h>

extern uint8_t* vm_base;      /* guest address space: guest address ea is vm_base + ea */
extern uint32_t ppu_vm_size;  /* bytes backed from vm_base; 0 means the whole 4 GB */
extern uint32_t cellGcmResolveLocated(int local, uint32_t offset);
extern uint32_t cellGcmResolveIO(uint32_t offset); /* 0 when the 1 MB IO page is not mapped */
/* ps3recomp's page-write watch (runtime/memory/vm_watch.h), active only with PS3RECOMP_VM_WRITE_WATCH=1. */
extern int vm_watch_enable(void);
extern uint64_t vm_watch(uint32_t ea, uint32_t len);
extern int vm_clean_since(uint32_t ea, uint32_t len, uint64_t epoch);

/* The RSX's framebuffer memory is the first 252 MB of its 256 MB: the last 4 MB hold its own state (instance memory,
 * hash table, FIFO context, DMA and graphics objects), which no surface or texture can use. */
#define RSX_LOCAL_USABLE 0x0FC00000u
/* The RSX reaches at most 512 MB of main memory through its IO map. */
#define RSX_IO_MAX 0x20000000u

static brr* s_brr;

/* The guest address of RSX memory at (location, offset), mapped in one piece for `size` bytes, or -1. */
static int64_t guest_ea(uint32_t location, uint32_t offset, uint32_t size)
{
    if (!vm_base || !size) return -1;
    uint64_t ea;
    if (location == RSX_RAW_LOCATION_LOCAL) {
        const uint32_t base = cellGcmResolveLocated(1, 0); /* 0 until ps3recomp has set up local memory */
        if (!base || (uint64_t)offset + size > RSX_LOCAL_USABLE) return -1;
        ea = (uint64_t)base + offset;
    } else if (location == RSX_RAW_LOCATION_MAIN) {
        if ((uint64_t)offset + size > RSX_IO_MAX) return -1;
        ea = cellGcmResolveIO(offset);
        if (!ea) return -1;
        /* The IO map goes by 1 MB pages, and two pages next to each other in IO need not be next to each other in
         * guest memory: the whole range has to map in one piece. */
        for (uint64_t p = ((uint64_t)offset & ~0xFFFFFull) + 0x100000u; p < (uint64_t)offset + size; p += 0x100000u)
            if ((uint64_t)cellGcmResolveIO((uint32_t)p) != ea + (p - offset)) return -1;
    } else {
        return -1;
    }
    const uint64_t end = ea + size;
    if (end > 0x100000000ull || (ppu_vm_size && end > ppu_vm_size)) return -1;
    return (int64_t)ea;
}

static uint8_t* guest(void* user, uint32_t location, uint32_t offset, uint32_t size)
{
    (void)user;
    const int64_t ea = guest_ea(location, offset, size);
    return ea < 0 ? NULL : vm_base + ea;
}

static uint64_t watch(void* user, uint32_t location, uint32_t offset, uint32_t size)
{
    (void)user;
    const int64_t ea = guest_ea(location, offset, size);
    return ea < 0 ? 0 : vm_watch((uint32_t)ea, size);
}

static int clean_since(void* user, uint32_t location, uint32_t offset, uint32_t size, uint64_t epoch)
{
    (void)user;
    const int64_t ea = guest_ea(location, offset, size);
    return ea >= 0 && vm_clean_since((uint32_t)ea, size, epoch);
}

int brr_backend_init(uint32_t w, uint32_t h, const char* title)
{
    const char* hl = getenv("BRR_HEADLESS");
    brr_desc d = {0};
    d.title = title;
    d.width = w;
    d.height = h;
    d.headless = hl && *hl && *hl != '0';
    d.guest = guest;
    if (vm_watch_enable()) {
        d.watch = watch;
        d.clean_since = clean_since;
    }
    s_brr = brr_create(&d);
    if (!s_brr) return -1;
    if (rsx_raw_hooks_set(brr_hooks(s_brr)) != 0) {
        brr_destroy(s_brr);
        s_brr = NULL;
        return -1;
    }
    return 0;
}

/* Only once no guest thread can call a hook: one that was already running when the table was removed would use the
 * renderer after it was destroyed (rsx_raw_hooks_set). The project template never shuts the backend down; the host
 * harness does, after its guest-less scenes. */
void brr_backend_shutdown(void)
{
    rsx_raw_hooks_set(NULL);
    brr_destroy(s_brr);
    s_brr = NULL;
}

/* -1 once the window was closed: the host harness tests < 0, the template any nonzero value. */
int brr_backend_pump_messages(void) { return s_brr && brr_pump(s_brr) < 0 ? -1 : 0; }

void brr_backend_present(void)
{
    if (s_brr) brr_present(s_brr);
}

/* The host harness's checks. */
uint32_t brr_backend_debug_color(void) { return s_brr ? brr_last_clear_color(s_brr) : 0; }

uint32_t brr_backend_readback_center(void)
{
    uint32_t w = 0, h = 0, argb = 0;
    uint8_t* rgba = NULL;
    if (s_brr && brr_read_frame(s_brr, &w, &h, &rgba) == 0) {
        const uint8_t* p = rgba + ((size_t)(h / 2) * w + w / 2) * 4;
        argb = 0xFF000000u | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        brr_free(rgba);
    }
    return argb;
}

uint32_t brr_backend_guest_draws(void) { return 0; } /* no guest programs before step 3 */
