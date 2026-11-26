/* Sim-QVFR's own extensions of the mod ABI (mod_api.h): services and entries only Sim-QVFR's first-party game mods
 * use, looked up by name (SqvfrHost::extension) rather than frozen into the public tables. Not part of the SDK: an
 * extension is no promise to community mods, and one can go away (the lookup then answers null) without breaking ABI 1.
 *
 * Each extension is a table that starts with its own size, read and grown like the ABI's tables, under a name and a
 * version: a change that can't be an append is the same name at the next version. The host answers a name only at the
 * version it has.
 */
#ifndef SIM_QVFR_MOD_EXT_H
#define SIM_QVFR_MOD_EXT_H

#include "mod_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- core -> mod (SqvfrHost::extension) ---- */

/* Patching and hooking the game's own code (engine/code_patch.h): first-party mods only. A community mod asking for it
 * gets null, and the log says so (AGENTS.md section 2: a mod works at the API layer, never on the game's code). */
#define SQVFR_EXT_GAME_CODE "sqvfr.game_code"
#define SQVFR_EXT_GAME_CODE_VERSION 1u
typedef struct SqvfrExtGameCode {
    uint32_t size;
    /* Function hooks, shared with the core's (one hook library per process): `detour` replaces `target`, and
     * `*original` receives the trampoline that calls the target as it was. 1 on success (also when the target was
     * already hooked by this caller). */
    int32_t (*hook)(void* target, void* detour, void** original);
    /* Turns a hook from `hook` off again (the detour stays allocated: a thread may still be inside it). */
    int32_t (*unhook)(void* target);
    /* The core's MinHook in its own steps, for hooks made first and turned on together (engine/code_patch.h
     * hook_create ... hook_apply_queued). Each answers MinHook's status, 0 when done. */
    int32_t (*hook_create)(void* target, void* detour, void** original);
    int32_t (*hook_enable)(void* target);
    int32_t (*hook_disable)(void* target);
    int32_t (*hook_remove)(void* target);
    int32_t (*hook_queue_enable)(void* target);
    int32_t (*hook_apply_queued)(void);
    const char* (*hook_status_name)(int32_t status);
    /* Code patches on the game's exe, by RVA from its base. */
    uintptr_t (*module_base)(void);
    int32_t (*code_matches)(uintptr_t rva, const uint8_t* anchor, size_t size);
    int32_t (*code_write)(uintptr_t rva, const void* bytes, size_t size);
    int32_t (*code_redirect)(uintptr_t rva, const uint8_t* anchor, size_t size, const uint8_t* stub, size_t stubSize);
    uintptr_t (*vtable_slot)(uintptr_t slotRva);
    int32_t (*vtable_slot_replace)(uintptr_t slotRva, uintptr_t expectedRva, const void* replacement);
    /* `size` bytes at `address` are committed and readable. */
    int32_t (*readable)(const void* address, size_t size);
} SqvfrExtGameCode;

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SIM_QVFR_MOD_EXT_H */
