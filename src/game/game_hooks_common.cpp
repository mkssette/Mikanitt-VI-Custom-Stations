#include "game/game_hooks_common.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "MinHook.h"

#include <atomic>
#include <cstring>

namespace mikavistation::game {

namespace {

// GTA VI 1.0.2.1 (game_scarlett_master.exe) RVAs
constexpr uintptr_t kAnchorRva = 0x496AAF; // unique code anchor used to locate image base
constexpr uint8_t kAnchorBytes[21] = {
    0x80, 0x3D, 0x00, 0x00, 0x00, 0x00, 0x01, 0x75, 0x27,
    0x48, 0x8D, 0x0D, 0x00, 0x00, 0x00, 0x00, 0xBA, 0x90, 0xBD, 0x91, 0x17
};
constexpr char kAnchorMask[22] = "xx????xxxxxx????xxxxx";

constexpr uintptr_t kHudMgrRva = 0x0999ABD8;        // HUD manager singleton ptr
constexpr uintptr_t kHudStateMethodRva = 0x04DF8430; // expected vtable[5] (+0x28) on HUD components
constexpr uint32_t kQuickSelectHudHash = 0x2C790E9Cu;
constexpr uint32_t kPauseHudHash = 0x01C46AD2u;

std::atomic<bool> g_mh_inited{false};
std::atomic<uintptr_t> g_game_base{0};
std::atomic<uint64_t> g_game_size{0};
std::atomic<uint64_t> g_last_scan_ms{0};
std::atomic<int> g_scan_misses{0};

bool match_anchor_at(const uint8_t* p) noexcept {
    for (size_t i = 0; i < sizeof(kAnchorBytes); ++i) {
        if (kAnchorMask[i] == '?') continue;
        if (i == 7) {
            if (p[i] != 0x75 && p[i] != 0xEB) return false; // allow jne->jmp patch from no-vignette mods
            continue;
        }
        if (p[i] != kAnchorBytes[i]) return false;
    }
    return true;
}

bool seh_copy_in(uintptr_t src, void* dst, size_t len) noexcept {
    __try {
        std::memcpy(dst, reinterpret_cast<const void*>(src), len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool seh_copy_out(uintptr_t dst, const void* src, size_t len) noexcept {
    __try {
        std::memcpy(reinterpret_cast<void*>(dst), src, len);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

uintptr_t scan_anchor_in_region(uintptr_t start, size_t size) noexcept {
    if (size < sizeof(kAnchorBytes)) return 0;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(start);
    size_t limit = size - sizeof(kAnchorBytes);
    __try {
        for (size_t i = 0; i <= limit; ++i) {
            if (base[i] == 0x80 && base[i + 1] == 0x3D && base[i + 6] == 0x01) {
                if (match_anchor_at(base + i)) {
                    return start + i;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 0;
}

HudVisibility query_hud_component(uint32_t target_hash) noexcept {
    uintptr_t base = g_game_base.load(std::memory_order_acquire);
    if (!base) return HudVisibility::Unknown;

    uint64_t mgr = 0;
    if (!seh_read_u64(base + kHudMgrRva, mgr) || mgr < 0x10000ull) {
        return HudVisibility::Unknown;
    }

    // mgr+0x20: sorted HudEntry* table, mgr+0x28: u16 entry count
    uint64_t entries_ptr = 0;
    uint16_t count = 0;
    if (!seh_read_u64(static_cast<uintptr_t>(mgr + 0x20), entries_ptr) ||
        !seh_read_u16(static_cast<uintptr_t>(mgr + 0x28), count)) {
        return HudVisibility::Unknown;
    }
    if (entries_ptr < 0x10000ull || count == 0 || count > 4096) {
        return HudVisibility::Unknown;
    }

    struct HudEntry {
        uint32_t name;
        uint32_t unused;
        uintptr_t object;
    };

    uint32_t lo = 0;
    uint32_t hi = count;
    uintptr_t found_obj = 0;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        HudEntry e{};
        if (!seh_read(static_cast<uintptr_t>(entries_ptr + static_cast<uint64_t>(mid) * sizeof(HudEntry)), &e, sizeof(e))) {
            return HudVisibility::Unknown;
        }
        if (e.name == target_hash) {
            found_obj = e.object;
            break;
        }
        if (e.name < target_hash) lo = mid + 1;
        else hi = mid;
    }
    if (found_obj < 0x10000u) return HudVisibility::Unknown;

    // verify component type via vtable+0x28 before reading DisplayState at +0x34
    uint64_t vtable = 0;
    uint64_t state_fn = 0;
    if (!seh_read_u64(found_obj, vtable) || vtable < 0x10000ull) return HudVisibility::Unknown;
    if (!seh_read_u64(static_cast<uintptr_t>(vtable + 0x28), state_fn)) return HudVisibility::Unknown;
    if (state_fn != static_cast<uint64_t>(base + kHudStateMethodRva)) return HudVisibility::Unknown;

    struct DisplayState {
        uint32_t flags;      // low 2 bits == 1 means hidden
        uint16_t suppressed;
        uint8_t state;       // 2 = active/shown
        uint8_t pad;
    } disp{};
    if (!seh_read(found_obj + 0x34, &disp, sizeof(disp))) return HudVisibility::Unknown;

    // re-check table ptr/count to discard torn reads if the HUD manager resized concurrently
    uint64_t check_entries = 0;
    uint16_t check_count = 0;
    if (!seh_read_u64(static_cast<uintptr_t>(mgr + 0x20), check_entries) ||
        !seh_read_u16(static_cast<uintptr_t>(mgr + 0x28), check_count) ||
        check_entries != entries_ptr || check_count != count) {
        return HudVisibility::Unknown;
    }

    bool hidden = (disp.flags & 3u) == 1u;
    if (disp.state == 2 && !disp.suppressed && !hidden) {
        return HudVisibility::Shown;
    }
    return HudVisibility::Hidden;
}

}

bool init_hook_runtime() {
    if (g_mh_inited.load(std::memory_order_acquire)) return true;
    MH_STATUS st = MH_Initialize();
    if (st == MH_OK || st == MH_ERROR_ALREADY_INITIALIZED) {
        g_mh_inited.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

void shutdown_hook_runtime() {
    if (!g_mh_inited.exchange(false, std::memory_order_acq_rel)) return;
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
}

void set_game_base_hint(uintptr_t base, uint64_t size) noexcept {
    if (!base) return;
    uint8_t probe[sizeof(kAnchorBytes)]{};
    if (seh_read(base + kAnchorRva, probe, sizeof(probe)) && match_anchor_at(probe)) {
        g_game_base.store(base, std::memory_order_release);
        g_game_size.store(size, std::memory_order_release);
    }
}

uintptr_t current_game_base() noexcept {
    return g_game_base.load(std::memory_order_acquire);
}

uintptr_t resolve_game_base(LogFn log) {
    uintptr_t cached = g_game_base.load(std::memory_order_acquire);
    if (cached) return cached;

    uint64_t now = GetTickCount64();
    uint64_t last = g_last_scan_ms.load(std::memory_order_acquire);
    int misses = g_scan_misses.load(std::memory_order_acquire);
    uint64_t wait_ms = misses < 3 ? 5000ull : 60000ull;
    if (last != 0 && now - last < wait_ms) return 0;
    g_last_scan_ms.store(now, std::memory_order_release);

    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&resolve_game_base),
        &self);
    uintptr_t self_lo = reinterpret_cast<uintptr_t>(self);
    uintptr_t self_hi = self_lo + 0x2000000u;

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uintptr_t addr = reinterpret_cast<uintptr_t>(si.lpMinimumApplicationAddress);
    uintptr_t max_addr = reinterpret_cast<uintptr_t>(si.lpMaximumApplicationAddress);

    while (addr < max_addr) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi))) break;
        uintptr_t reg_base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        size_t reg_size = mbi.RegionSize;
        if (reg_size == 0) break;

        DWORD prot = mbi.Protect & 0xFFu;
        bool exec = (prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
        bool ok_region = (mbi.State == MEM_COMMIT) && exec && ((mbi.Protect & PAGE_GUARD) == 0);
        if (ok_region && !(reg_base >= self_lo && reg_base < self_hi)) {
            uintptr_t hit = scan_anchor_in_region(reg_base, reg_size);
            if (hit >= kAnchorRva) {
                uintptr_t found = hit - kAnchorRva;
                g_game_base.store(found, std::memory_order_release);
                if (log) log("GTA VI 1.0.2.1 base found at 0x%llX", static_cast<unsigned long long>(found));
                return found;
            }
        }
        addr = reg_base + reg_size;
    }

    g_scan_misses.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

bool seh_read(uintptr_t addr, void* out, size_t len) noexcept {
    if (addr < 0x10000u || !out || len == 0) return false;
    return seh_copy_in(addr, out, len);
}

bool seh_read_u8(uintptr_t addr, uint8_t& out) noexcept { return seh_read(addr, &out, sizeof(out)); }
bool seh_read_u16(uintptr_t addr, uint16_t& out) noexcept { return seh_read(addr, &out, sizeof(out)); }
bool seh_read_u32(uintptr_t addr, uint32_t& out) noexcept { return seh_read(addr, &out, sizeof(out)); }
bool seh_read_u64(uintptr_t addr, uint64_t& out) noexcept { return seh_read(addr, &out, sizeof(out)); }

bool seh_write(uintptr_t addr, const void* data, size_t len) noexcept {
    if (addr < 0x10000u || !data || len == 0) return false;
    return seh_copy_out(addr, data, len);
}

bool verify_bytes(uintptr_t addr, const uint8_t* expected, size_t len) noexcept {
    if (!expected || len == 0 || len > 64) return false;
    uint8_t actual[64]{};
    if (!seh_read(addr, actual, len)) return false;
    return std::memcmp(actual, expected, len) == 0;
}

bool install_minhook_checked(
    uintptr_t target,
    const uint8_t* expected,
    size_t expected_len,
    void* detour,
    void** orig,
    const char* tag,
    LogFn log) {
    if (expected && expected_len > 0 && !verify_bytes(target, expected, expected_len)) {
        if (log) log("hook %s skipped: prologue mismatch at 0x%llX", tag, static_cast<unsigned long long>(target));
        return false;
    }
    MH_STATUS st = MH_CreateHook(reinterpret_cast<LPVOID>(target), detour, orig);
    if (st != MH_OK) {
        if (log) log("hook %s MH_CreateHook failed (%d)", tag, static_cast<int>(st));
        return false;
    }
    st = MH_EnableHook(reinterpret_cast<LPVOID>(target));
    if (st != MH_OK) {
        if (log) log("hook %s MH_EnableHook failed (%d)", tag, static_cast<int>(st));
        return false;
    }
    return true;
}

void* alloc_near_page(uintptr_t target, size_t bytes) noexcept {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000u;
    uintptr_t aligned = target & ~(gran - 1u);

    for (uintptr_t step = 1; step < 0x6FFFu; ++step) {
        uintptr_t delta = step * gran;
        if (aligned > delta) {
            uintptr_t cand = aligned - delta;
            if (target - cand <= 0x7FFF0000ull) {
                void* p = VirtualAlloc(reinterpret_cast<LPVOID>(cand), bytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (p) return p;
            }
        }
        uintptr_t cand_hi = aligned + delta;
        if (cand_hi - target <= 0x7FFF0000ull) {
            void* p = VirtualAlloc(reinterpret_cast<LPVOID>(cand_hi), bytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
    }
    return nullptr;
}

bool write_abs_jump_hook(
    uintptr_t target,
    size_t steal_len,
    const uint8_t* expected,
    size_t expected_len,
    void* detour,
    void** orig_trampoline,
    void* trampoline_slot,
    const char* tag,
    LogFn log) {
    if (steal_len < 14 || !trampoline_slot) return false;
    if (expected && expected_len > 0 && !verify_bytes(target, expected, expected_len)) {
        if (log) log("hook %s skipped: prologue mismatch", tag);
        return false;
    }

    // trampoline: stolen bytes + FF 25 [rip+0] <target+steal_len>
    uint8_t* tramp = static_cast<uint8_t*>(trampoline_slot);
    if (!seh_read(target, tramp, steal_len)) return false;
    tramp[steal_len + 0] = 0xFF;
    tramp[steal_len + 1] = 0x25;
    std::memset(tramp + steal_len + 2, 0, 4);
    uint64_t back = static_cast<uint64_t>(target + steal_len);
    std::memcpy(tramp + steal_len + 6, &back, 8);
    if (orig_trampoline) *orig_trampoline = tramp;

    uint8_t patch[32];
    std::memset(patch, 0x90, steal_len);
    patch[0] = 0xFF;
    patch[1] = 0x25;
    std::memset(patch + 2, 0, 4);
    uint64_t dst = reinterpret_cast<uint64_t>(detour);
    std::memcpy(patch + 6, &dst, 8);

    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(target), steal_len, PAGE_EXECUTE_READWRITE, &old_prot)) {
        if (log) log("hook %s VirtualProtect failed", tag);
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(target), patch, steal_len);
    VirtualProtect(reinterpret_cast<LPVOID>(target), steal_len, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), steal_len);
    return true;
}

bool write_rel5_hook(
    uintptr_t target,
    const uint8_t* expected,
    size_t expected_len,
    void* detour,
    void** orig_trampoline,
    uint8_t* near_slot,
    const char* tag,
    LogFn log) {
    if (!near_slot) return false;
    if (expected && expected_len > 0 && !verify_bytes(target, expected, expected_len)) {
        if (log) log("hook %s skipped: prologue mismatch", tag);
        return false;
    }

    // near_slot layout: [0..18] trampoline (5B stolen + 14B abs jmp back), [32..45] stub (14B abs jmp to detour)
    uint8_t* tramp = near_slot;
    uint8_t* stub = near_slot + 32;

    if (!seh_read(target, tramp, 5)) return false;
    tramp[5] = 0xFF;
    tramp[6] = 0x25;
    std::memset(tramp + 7, 0, 4);
    uint64_t back = static_cast<uint64_t>(target + 5);
    std::memcpy(tramp + 11, &back, 8);

    stub[0] = 0xFF;
    stub[1] = 0x25;
    std::memset(stub + 2, 0, 4);
    uint64_t dst = reinterpret_cast<uint64_t>(detour);
    std::memcpy(stub + 6, &dst, 8);

    intptr_t rel = reinterpret_cast<intptr_t>(stub) - static_cast<intptr_t>(target + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        if (log) log("hook %s out of rel32 range", tag);
        return false;
    }

    if (orig_trampoline) *orig_trampoline = tramp;

    uint64_t orig8 = 0;
    if (!seh_read_u64(target, orig8)) return false;
    uint64_t patched8 = orig8;
    uint8_t* p = reinterpret_cast<uint8_t*>(&patched8);
    p[0] = 0xE9;
    int32_t rel32 = static_cast<int32_t>(rel);
    std::memcpy(p + 1, &rel32, 4);

    DWORD old_prot = 0;
    if (!VirtualProtect(reinterpret_cast<LPVOID>(target), 8, PAGE_EXECUTE_READWRITE, &old_prot)) {
        if (log) log("hook %s VirtualProtect failed", tag);
        return false;
    }
    InterlockedCompareExchange64(
        reinterpret_cast<volatile LONG64*>(target),
        static_cast<LONG64>(patched8),
        static_cast<LONG64>(orig8));
    VirtualProtect(reinterpret_cast<LPVOID>(target), 8, old_prot, &old_prot);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<LPCVOID>(target), 8);
    return true;
}

HudVisibility query_quick_select_hud() noexcept {
    return query_hud_component(kQuickSelectHudHash);
}

HudVisibility query_pause_hud() noexcept {
    return query_hud_component(kPauseHudHash);
}

}
