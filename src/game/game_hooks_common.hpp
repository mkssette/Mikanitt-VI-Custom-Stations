#pragma once

#include <cstddef>
#include <cstdint>

namespace mikavistation::game {

using LogFn = void (*)(const char* fmt, ...);

enum class HudVisibility : uint8_t {
    Unknown,
    Hidden,
    Shown
};

bool init_hook_runtime();
void shutdown_hook_runtime();

/** Accepts a host-provided base address if the 1.0.2.1 anchor signature matches at kAnchorRva. */
void set_game_base_hint(uintptr_t base, uint64_t size) noexcept;
/** Scans executable committed pages for the 1.0.2.1 anchor to locate game_scarlett_master.exe; rate-limited on miss. */
uintptr_t resolve_game_base(LogFn log);
uintptr_t current_game_base() noexcept;

/** SEH-guarded memory reads/writes; reject addresses below 0x10000 and return false on access violation. */
bool seh_read(uintptr_t addr, void* out, size_t len) noexcept;
bool seh_read_u8(uintptr_t addr, uint8_t& out) noexcept;
bool seh_read_u16(uintptr_t addr, uint16_t& out) noexcept;
bool seh_read_u32(uintptr_t addr, uint32_t& out) noexcept;
bool seh_read_u64(uintptr_t addr, uint64_t& out) noexcept;
bool seh_write(uintptr_t addr, const void* data, size_t len) noexcept;

bool verify_bytes(uintptr_t addr, const uint8_t* expected, size_t len) noexcept;

/** Verifies expected prologue bytes (when non-null), then creates and enables a MinHook detour. */
bool install_minhook_checked(
    uintptr_t target,
    const uint8_t* expected,
    size_t expected_len,
    void* detour,
    void** orig,
    const char* tag,
    LogFn log);

/** Allocates RWX memory within +-2 GiB of target for E9 rel32 hook stubs. */
void* alloc_near_page(uintptr_t target, size_t bytes) noexcept;
/**
 * Patches target with a 14-byte absolute jump (FF 25 00 00 00 00 <abs64>) and copies stolen bytes to trampoline_slot.
 * NOTE: steal_len must be >= 14 and contain no RIP-relative instructions.
 */
bool write_abs_jump_hook(
    uintptr_t target,
    size_t steal_len,
    const uint8_t* expected,
    size_t expected_len,
    void* detour,
    void** orig_trampoline,
    void* trampoline_slot,
    const char* tag,
    LogFn log);

/**
 * Atomically patches target's first 5 bytes with E9 rel32 to a nearby abs-jmp stub via 8-byte CAS.
 * NOTE: target must be 8-byte aligned and its first 5 bytes must be whole non-RIP-relative instructions.
 */
bool write_rel5_hook(
    uintptr_t target,
    const uint8_t* expected,
    size_t expected_len,
    void* detour,
    void** orig_trampoline,
    uint8_t* near_slot,
    const char* tag,
    LogFn log);

/** Reads live visibility of the shared quick-select wheel HUD (0x2C790E9C) directly from the HUD manager. */
HudVisibility query_quick_select_hud() noexcept;
/** Reads live visibility of the pause menu HUD (0x01C46AD2) directly from the HUD manager. */
HudVisibility query_pause_hud() noexcept;

}
