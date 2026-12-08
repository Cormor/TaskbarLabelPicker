#include "minhook_x64.h"

#include <tlhelp32.h>

#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace MiniHook {
namespace {

struct HookEntry {
    void* target = nullptr;
    void* detour = nullptr;
    void* trampoline = nullptr;
    BYTE backup[16]{};
    size_t patchSize = 0;
    bool enabled = false;
};

std::mutex g_lock;
std::vector<HookEntry> g_hooks;
bool g_initialized = false;

// Minimal x64 instruction length decoder + RIP-relative/rel32 detector.
struct DecodedInsn {
    size_t len = 0;
    bool isRipRel = false;
    size_t dispOffset = 0;
    bool isRel32Branch = false;  // E8 call / E9 jmp / 0F 8x jcc
    size_t rel32Offset = 0;
    bool isRel8Branch = false;
    bool unsupported = false;
};

size_t DecodeModRM(const BYTE* p, size_t maxLen, size_t pos, bool& isRipRel, size_t& dispOffset) {
    if (pos >= maxLen) return 0;
    BYTE modrm = p[pos++];
    BYTE mod = (modrm >> 6) & 3;
    BYTE rm = modrm & 7;
    if (mod != 3 && rm == 4) {
        if (pos >= maxLen) return 0;
        BYTE sib = p[pos++];
        BYTE base = sib & 7;
        if (mod == 0 && base == 5) {
            dispOffset = pos;
            pos += 4;
        }
    }
    if (mod == 0 && rm == 5) {
        isRipRel = true;
        dispOffset = pos;
        pos += 4;
    } else if (mod == 1) {
        pos += 1;
    } else if (mod == 2) {
        pos += 4;
    }
    return pos;
}

DecodedInsn DecodeX64(const BYTE* p, size_t maxLen) {
    DecodedInsn r{};
    size_t pos = 0;
    bool opSize66 = false;
    bool rexW = false;

    // Legacy prefixes
    while (pos < maxLen) {
        BYTE b = p[pos];
        if (b == 0x66) {
            opSize66 = true;
            pos++;
        } else if (b == 0x67 || b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                   b == 0x2E || b == 0x36 || b == 0x3E || b == 0x26 ||
                   b == 0x64 || b == 0x65) {
            pos++;
        } else {
            break;
        }
    }
    // VEX 2-byte (C5) / 3-byte (C4) prefixes (AVX/BMI in modern Windows binaries)
    if (pos < maxLen && (p[pos] == 0xC5 || p[pos] == 0xC4)) {
        BYTE vex = p[pos++];
        size_t mapSelect = 1;
        if (vex == 0xC4) {
            if (pos + 2 >= maxLen) { r.unsupported = true; return r; }
            mapSelect = p[pos] & 0x1F;
            pos += 2;
        } else {
            if (pos + 1 >= maxLen) { r.unsupported = true; return r; }
            pos += 1;
        }
        BYTE vop = p[pos++];
        (void)vop;
        pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
        if (pos == 0) { r.unsupported = true; return r; }
        if (mapSelect == 3) pos += 1;  // 0F 3A map has imm8
        r.len = pos;
        return r;
    }

    // REX prefix
    if (pos < maxLen && (p[pos] & 0xF0) == 0x40) {
        rexW = (p[pos] & 0x08) != 0;
        pos++;
    }
    if (pos >= maxLen) {
        r.unsupported = true;
        return r;
    }

    BYTE op = p[pos++];
    if (op == 0x0F) {
        if (pos >= maxLen) { r.unsupported = true; return r; }
        BYTE op2 = p[pos++];
        if (op2 >= 0x80 && op2 <= 0x8F) {
            // Jcc rel32
            r.isRel32Branch = true;
            r.rel32Offset = pos;
            pos += 4;
            r.len = pos;
            return r;
        }
        if (op2 == 0x1F || op2 == 0x18 || op2 == 0x10 || op2 == 0x11 ||
            op2 == 0x28 || op2 == 0x29 || op2 == 0x2E || op2 == 0x2F ||
            (op2 >= 0x40 && op2 <= 0x4F) || op2 == 0xAF || op2 == 0xB6 ||
            op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF || op2 == 0xA3 ||
            op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB || op2 == 0xBC ||
            op2 == 0xBD || op2 == 0x90 || (op2 >= 0x90 && op2 <= 0x9F) ||
            op2 == 0x57 || op2 == 0x58 || op2 == 0x59 || op2 == 0x5C ||
            op2 == 0x5E || op2 == 0x6E || op2 == 0x7E || op2 == 0x6F ||
            op2 == 0x7F || op2 == 0xD6 || op2 == 0xEF || op2 == 0xB1) {
            pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
            r.len = pos;
            return r;
        }
        if (op2 == 0xBA || op2 == 0x70 || op2 == 0xC6) {
            pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
            pos += 1;
            r.len = pos;
            return r;
        }
        if (op2 == 0x38 || op2 == 0x3A) {
            if (pos >= maxLen) { r.unsupported = true; return r; }
            pos++;
            pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
            if (op2 == 0x3A) pos += 1;
            r.len = pos;
            return r;
        }
        r.unsupported = true;
        return r;
    }

    // 1-byte opcodes
    if (op == 0x90 || op == 0xC3 || op == 0xCC || op == 0xC9 ||
        (op >= 0x50 && op <= 0x5F)) {
        r.len = pos;
        return r;
    }
    if (op == 0xE8 || op == 0xE9) {
        r.isRel32Branch = true;
        r.rel32Offset = pos;
        pos += 4;
        r.len = pos;
        return r;
    }
    if (op == 0xEB || (op >= 0x70 && op <= 0x7F)) {
        r.isRel8Branch = true;
        pos += 1;
        r.len = pos;
        return r;
    }
    if (op >= 0xB0 && op <= 0xB7) {
        pos += 1;
        r.len = pos;
        return r;
    }
    if (op >= 0xB8 && op <= 0xBF) {
        pos += rexW ? 8 : (opSize66 ? 2 : 4);
        r.len = pos;
        return r;
    }
    if (op == 0x6A || op == 0x04 || op == 0x0C || op == 0x14 || op == 0x1C ||
        op == 0x24 || op == 0x2C || op == 0x34 || op == 0x3C || op == 0xA8) {
        pos += 1;
        r.len = pos;
        return r;
    }
    if (op == 0x68 || op == 0x05 || op == 0x0D || op == 0x15 || op == 0x1D ||
        op == 0x25 || op == 0x2D || op == 0x35 || op == 0x3D || op == 0xA9) {
        pos += opSize66 ? 2 : 4;
        r.len = pos;
        return r;
    }
    if (op >= 0xA0 && op <= 0xA3) {
        // MOV AL/AX/EAX/RAX, moffs64 (64-bit address-size default)
        pos += 8;
        r.len = pos;
        return r;
    }
    if (op == 0xC2) {
        pos += 2;
        r.len = pos;
        return r;
    }
    // ModRM-only opcodes
    if ((op <= 0x3B && (op & 7) <= 3) || op == 0x63 ||
        (op >= 0x84 && op <= 0x8F) || op == 0xD1 || op == 0xD3 ||
        op == 0xFE || op == 0xFF) {
        pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
        r.len = pos;
        return r;
    }
    // ModRM + imm8
    if (op == 0x6B || op == 0x80 || op == 0x82 || op == 0x83 ||
        op == 0xC0 || op == 0xC1 || op == 0xC6) {
        pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
        pos += 1;
        r.len = pos;
        return r;
    }
    // ModRM + imm32/16
    if (op == 0x69 || op == 0x81 || op == 0xC7) {
        pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
        pos += opSize66 ? 2 : 4;
        r.len = pos;
        return r;
    }
    // F6 / F7 (TEST has imm, others don't)
    if (op == 0xF6 || op == 0xF7) {
        BYTE reg = (pos < maxLen) ? ((p[pos] >> 3) & 7) : 0;
        pos = DecodeModRM(p, maxLen, pos, r.isRipRel, r.dispOffset);
        if (reg == 0 || reg == 1) {
            pos += (op == 0xF6) ? 1 : (opSize66 ? 2 : 4);
        }
        r.len = pos;
        return r;
    }

    r.unsupported = true;
    return r;
}

void* AllocNear(void* target, size_t size) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t base = reinterpret_cast<uintptr_t>(target);
    const uintptr_t maxDelta = 0x7FFF0000ULL;

    uintptr_t lo = (base > maxDelta) ? (base - maxDelta) : gran;
    uintptr_t hi = base + maxDelta;

    for (uintptr_t addr = (base & ~(gran - 1)); addr < hi; ) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi))) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= size) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(addr), size,
                                   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
        uintptr_t next = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        next = (next + gran - 1) & ~(gran - 1);
        if (next <= addr) break;
        addr = next;
    }
    for (uintptr_t addr = (base & ~(gran - 1)); addr > lo; ) {
        if (addr < gran) break;
        addr -= gran;
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi))) break;
        if (mbi.State == MEM_FREE && mbi.RegionSize >= size) {
            void* p = VirtualAlloc(reinterpret_cast<void*>(addr), size,
                                   MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
            if (p) return p;
        }
        addr = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    }
    return nullptr;
}

void WriteAbsJmp(BYTE* dst, void* target) {
    // FF 25 00 00 00 00 [8-byte addr]
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    uint64_t addr = reinterpret_cast<uint64_t>(target);
    memcpy(dst + 6, &addr, 8);
}

bool WriteMemory(void* dst, const void* src, size_t len) {
    DWORD oldProtect = 0;
    if (!VirtualProtect(dst, len, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        return false;
    }
    memcpy(dst, src, len);
    FlushInstructionCache(GetCurrentProcess(), dst, len);
    VirtualProtect(dst, len, oldProtect, &oldProtect);
    return true;
}

std::vector<HANDLE> FreezeOtherThreads() {
    std::vector<HANDLE> suspended;
    DWORD selfPid = GetCurrentProcessId();
    DWORD selfTid = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return suspended;
    THREADENTRY32 te{sizeof(te)};
    if (Thread32First(snap, &te)) {
        do {
            if (te.dwSize >= FIELD_OFFSET(THREADENTRY32, th32OwnerProcessID) + sizeof(te.th32OwnerProcessID) &&
                te.th32OwnerProcessID == selfPid && te.th32ThreadID != selfTid) {
                HANDLE hThread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, te.th32ThreadID);
                if (hThread) {
                    if (SuspendThread(hThread) != static_cast<DWORD>(-1)) {
                        suspended.push_back(hThread);
                    } else {
                        CloseHandle(hThread);
                    }
                }
            }
            te.dwSize = sizeof(te);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return suspended;
}

void RelocateSuspendedThreadIps(const std::vector<HANDLE>& threads, const HookEntry& h, bool enabling) {
    uintptr_t srcStart = enabling ? reinterpret_cast<uintptr_t>(h.target) : reinterpret_cast<uintptr_t>(h.trampoline);
    uintptr_t dstStart = enabling ? reinterpret_cast<uintptr_t>(h.trampoline) : reinterpret_cast<uintptr_t>(h.target);
    for (HANDLE hThread : threads) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(hThread, &ctx)) {
            if (ctx.Rip >= srcStart && ctx.Rip < srcStart + h.patchSize) {
                ctx.Rip = dstStart + (ctx.Rip - srcStart);
                SetThreadContext(hThread, &ctx);
            }
        }
    }
}

void UnfreezeThreads(std::vector<HANDLE>& threads) {
    for (HANDLE hThread : threads) {
        ResumeThread(hThread);
        CloseHandle(hThread);
    }
    threads.clear();
}

}  // namespace

bool Initialize() {
    std::lock_guard<std::mutex> lock(g_lock);
    g_initialized = true;
    return true;
}

void Uninitialize() {
    DisableAllHooks();
    // Wait briefly so any thread already inside a trampoline finishes returning before we free executable pages.
    Sleep(250);
    std::lock_guard<std::mutex> lock(g_lock);
    for (auto& h : g_hooks) {
        if (h.trampoline) {
            VirtualFree(h.trampoline, 0, MEM_RELEASE);
            h.trampoline = nullptr;
        }
    }
    g_hooks.clear();
    g_initialized = false;
}

bool CreateHook(void* target, void* detour, void** original) {
    if (!target || !detour) return false;
    std::lock_guard<std::mutex> lock(g_lock);

    // Allocate trampoline near target so we can use a 5-byte relative JMP (E9).
    BYTE* tramp = static_cast<BYTE*>(AllocNear(target, 128));
    if (!tramp) return false;

    const BYTE* src = static_cast<const BYTE*>(target);
    size_t copied = 0;
    size_t outPos = 0;

    while (copied < 5) {
        DecodedInsn d = DecodeX64(src + copied, 32);
        if (d.unsupported || d.len == 0 || d.isRel8Branch) {
            VirtualFree(tramp, 0, MEM_RELEASE);
            return false;
        }
        memcpy(tramp + outPos, src + copied, d.len);
        if (d.isRipRel) {
            int32_t oldDisp = 0;
            memcpy(&oldDisp, src + copied + d.dispOffset, 4);
            intptr_t absTarget = reinterpret_cast<intptr_t>(src + copied + d.len) + oldDisp;
            intptr_t newDisp = absTarget - reinterpret_cast<intptr_t>(tramp + outPos + d.len);
            if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                VirtualFree(tramp, 0, MEM_RELEASE);
                return false;
            }
            int32_t newDisp32 = static_cast<int32_t>(newDisp);
            memcpy(tramp + outPos + d.dispOffset, &newDisp32, 4);
        } else if (d.isRel32Branch) {
            int32_t oldRel = 0;
            memcpy(&oldRel, src + copied + d.rel32Offset, 4);
            intptr_t absTarget = reinterpret_cast<intptr_t>(src + copied + d.len) + oldRel;
            intptr_t newRel = absTarget - reinterpret_cast<intptr_t>(tramp + outPos + d.len);
            if (newRel < INT32_MIN || newRel > INT32_MAX) {
                VirtualFree(tramp, 0, MEM_RELEASE);
                return false;
            }
            int32_t newRel32 = static_cast<int32_t>(newRel);
            memcpy(tramp + outPos + d.rel32Offset, &newRel32, 4);
        }
        copied += d.len;
        outPos += d.len;
    }

    // Trampoline tail: absolute jump back to target + copied
    WriteAbsJmp(tramp + outPos, const_cast<BYTE*>(src + copied));

    // Relay at tramp + 96: absolute jump to detour
    BYTE* relay = tramp + 96;
    WriteAbsJmp(relay, detour);

    FlushInstructionCache(GetCurrentProcess(), tramp, 128);

    HookEntry entry{};
    entry.target = target;
    entry.detour = relay;
    entry.trampoline = tramp;
    entry.patchSize = copied;
    memcpy(entry.backup, src, copied);
    entry.enabled = false;

    if (original) *original = tramp;
    g_hooks.push_back(entry);
    return true;
}

bool EnableAllHooks() {
    std::lock_guard<std::mutex> lock(g_lock);
    auto frozen = FreezeOtherThreads();
    bool ok = true;
    for (auto& h : g_hooks) {
        if (h.enabled) continue;
        intptr_t rel = reinterpret_cast<intptr_t>(h.detour) -
                       (reinterpret_cast<intptr_t>(h.target) + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) { ok = false; break; }
        BYTE patch[16];
        memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        int32_t rel32 = static_cast<int32_t>(rel);
        memcpy(patch + 1, &rel32, 4);
        if (!WriteMemory(h.target, patch, h.patchSize)) { ok = false; break; }
        RelocateSuspendedThreadIps(frozen, h, true);
        h.enabled = true;
    }
    UnfreezeThreads(frozen);
    return ok;
}

bool DisableAllHooks() {
    std::lock_guard<std::mutex> lock(g_lock);
    auto frozen = FreezeOtherThreads();
    for (auto& h : g_hooks) {
        if (!h.enabled) continue;
        WriteMemory(h.target, h.backup, h.patchSize);
        RelocateSuspendedThreadIps(frozen, h, false);
        h.enabled = false;
    }
    UnfreezeThreads(frozen);
    return true;
}

}  // namespace MiniHook
