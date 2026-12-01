// first_person_native - SHVI plugin (EXPERIMENTAL)
//
// Turns on the game's own, hidden first-person view on the supported Xbox Series
// build (PE timestamp 1794606036) running under a VIctory runtime. Based on
// ZiZc3's console patch research (github.com/ZiZc3): the game's camera object
// keeps its view mode at +0x98 (2 = first person) and moves it toward the
// requested mode at +0xA8 in its update function (RVA 0xAA00F0).
//
// How it works:
//   1. At load, it finds the game image and checks the exact bytes it relies on.
//      If anything differs (another game build), it logs that and does nothing.
//   2. It redirects the one call to the camera update (RVA 0x4224457) through a
//      tiny stub that records the camera object, then runs the original function.
//   3. F6 asks the game for view mode 2 every frame (in vehicles too unless F8
//      turned that off); F6 again gives back the mode it had before.
//
//   F6  first person on/off   F8  also in vehicles (default ON)   F7  log camera fields
//
// Everything it sees and does goes to shvi\shvi.log ("first_person_native:").

#include <shvi/natives_full.hpp>
#include <shvi/shvi.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace {

namespace N = shvi::nativedb::all;

void Log(const char* fmt, ...);

constexpr std::uint32_t KEY_TOGGLE = 0x75;  // F6
constexpr std::uint32_t KEY_DUMP   = 0x76;  // F7
constexpr std::uint32_t KEY_VEHICLES = 0x77;  // F8
constexpr std::uint32_t KEY_FIND_FOV_WRITER = 0x78;  // F9 (diagnostic)

// The final rendered camera FOV: GET_FINAL_RENDERED_CAM_FOV's helper at this RVA is
// `vmovss xmm0, [rip+disp]; ret`, reading one global float.
constexpr std::uintptr_t RVA_FINAL_FOV_GETTER = 0x053D3CD0;

constexpr std::uint32_t TITLE_TIMESTAMP = 1794606036;
constexpr std::uint32_t TITLE_SIZE      = 0x0B06D000;
constexpr std::uintptr_t RVA_CALL_SITE  = 0x04224457;  // call camera_update
constexpr std::uintptr_t RVA_CAM_UPDATE = 0x00AA00F0;  // camera_update(this)

// Camera object fields (from the update function).
constexpr std::size_t OFF_MODE      = 0x98;  // current view mode (2 = first person)
constexpr std::size_t OFF_PREV_MODE = 0x9C;  // mode before the last change
constexpr std::size_t OFF_OVERRIDE  = 0xA4;  // one-frame request (-1 = none)
constexpr std::size_t OFF_REQUESTED = 0xA8;  // requested mode
constexpr int MODE_FIRST_PERSON = 2;

std::atomic<bool> g_wantFirstPerson{false};
std::atomic<bool> g_inVehicles{true};   // experimental: keep first person in vehicles too
std::atomic<bool> g_dumpNow{false};
std::atomic<bool> g_toggled{false};
std::atomic<bool> g_vehicleToggled{false};
std::atomic<bool> g_findWriters{false};

// Written by the stub on the game's camera thread, read by our script.
volatile std::uintptr_t g_lastObject = 0;

// The stub lives in int3 padding between the game's own functions (always within
// rel32 reach of the call site). It only uses rax, which is free at a call.
constexpr std::size_t STUB_SIZE = 25;
constexpr std::size_t CAVE_MIN = 48;  // only use a padding run at least this long

// Field of view. Every camera frame is copied by one function, which stores the
// frame's FOV (degrees, vertical) with `vmovss [rcx+0x50], xmm0` at this RVA. The
// final rendered frame is one of those copies (its FOV is the float the final-FOV
// getter reads). We hook that store: for the final frame only, the FOV is widened
// by the scale for the current view (first person or not) before it is stored, so
// everything that renders from the final frame sees it.
constexpr std::uintptr_t RVA_FRAME_FOV_STORE = 0x053AFAC5;
constexpr std::uintptr_t FRAME_FOV_OFFSET = 0x50;

std::atomic<const void*> g_finalFrame{nullptr};
std::atomic<float> g_fovScale{1.0f};

float WidenFov(float degrees, float scale);

// Called from the hook on whatever thread copies a frame: fov in xmm0, the
// destination frame in rdx; returns the FOV to store.
float FovFilter(float fov, const void* dst) {
    if (dst != g_finalFrame.load(std::memory_order_relaxed)) return fov;
    const float s = g_fovScale.load(std::memory_order_relaxed);
    if (s == 1.0f || !(fov > 1.0f && fov < 170.0f)) return fov;
    return WidenFov(fov, s);
}

// Address of the final rendered FOV (degrees), checked against the getter's bytes.
float* FindFinalFov(std::uintptr_t base) {
    const auto* g = reinterpret_cast<const std::uint8_t*>(base + RVA_FINAL_FOV_GETTER);
    static const std::uint8_t vmovss[] = {0xC5, 0xFA, 0x10, 0x05};
    if (std::memcmp(g, vmovss, sizeof(vmovss)) != 0 || g[8] != 0xC3) return nullptr;
    std::int32_t disp;
    std::memcpy(&disp, g + 4, 4);
    return reinterpret_cast<float*>(reinterpret_cast<std::uintptr_t>(g) + 8 + disp);
}

// Diagnostic (F9): a hardware write breakpoint on the final FOV for a moment, on every
// thread but ours, recording which instructions write it. Only our own single-step
// exceptions (DR6 bit 0) are handled; everything else goes on to other handlers.
constexpr int MAX_WRITERS = 16;
std::atomic<std::uintptr_t> g_writers[MAX_WRITERS];
std::atomic<int> g_writerHits{0};

LONG CALLBACK FovWriteHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const std::uintptr_t rip = ep->ContextRecord->Rip;  // the instruction after the write
    g_writerHits.fetch_add(1);
    for (auto& w : g_writers) {
        std::uintptr_t cur = w.load();
        if (cur == rip) break;
        if (cur == 0 && w.compare_exchange_strong(cur, rip)) break;
    }
    ep->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

int SetWriteWatch(const void* addr) {
    int threads = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        if (SuspendThread(t) != static_cast<DWORD>(-1)) {
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                c.Dr0 = reinterpret_cast<DWORD64>(addr);
                // DR7: L0 on; RW0 = 01 (write); LEN0 = 11 (4 bytes). addr == nullptr clears it.
                c.Dr7 = addr ? ((c.Dr7 & ~0xF0003ull) | 0x1ull | (0x1ull << 16) | (0x3ull << 18)) : (c.Dr7 & ~0xF0003ull);
                if (SetThreadContext(t, &c)) ++threads;
            }
            ResumeThread(t);
        }
        CloseHandle(t);
    }
    CloseHandle(snap);
    return threads;
}

void FindFovWriters(std::uintptr_t base, float* finalFov) {
    for (auto& w : g_writers) w = 0;
    g_writerHits = 0;
    PVOID h = AddVectoredExceptionHandler(1, &FovWriteHandler);
    const int n = SetWriteWatch(finalFov);
    Log("first_person_native: F9 watching writes to the final FOV on %d threads for 2 s", n);
    shvi::wait(2000);
    SetWriteWatch(nullptr);
    shvi::wait(50);
    RemoveVectoredExceptionHandler(h);
    Log("first_person_native: F9 %d writes", g_writerHits.load());
    for (auto& w : g_writers) {
        const std::uintptr_t rip = w.load();
        if (!rip) break;
        Log("first_person_native: F9 writer: next instruction at RVA 0x%llX",
            static_cast<unsigned long long>(rip - base));
    }
}

// Widens a vertical FOV the way a lens does: tan(fov/2) * scale.
float WidenFov(float degrees, float scale) {
    const double half = degrees * 3.14159265358979 / 360.0;
    return static_cast<float>(std::atan(std::tan(half) * scale) * 360.0 / 3.14159265358979);
}

// first_person_native.ini next to the plugin: [fov] first_person / third_person.
struct FovSettings {
    float firstPerson = 1.4f;
    float thirdPerson = 1.0f;
};

std::wstring IniPath() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&IniPath), &self);
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p(path);
    const auto slash = p.find_last_of(L"\\/");
    return (slash == std::wstring::npos ? std::wstring() : p.substr(0, slash + 1)) + L"first_person_native.ini";
}

float ReadScale(const std::wstring& ini, const wchar_t* key, float fallback) {
    wchar_t buf[32] = {};
    GetPrivateProfileStringW(L"fov", key, L"", buf, 32, ini.c_str());
    wchar_t* end = nullptr;
    const float v = std::wcstof(buf, &end);
    return (end != buf && v >= 0.5f && v <= 2.0f) ? v : fallback;
}

FovSettings LoadFov(const std::wstring& ini) {
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        WritePrivateProfileStringW(L"fov", L"first_person", L"1.4", ini.c_str());
        WritePrivateProfileStringW(L"fov", L"third_person", L"1.0", ini.c_str());
    }
    FovSettings s;
    s.firstPerson = ReadScale(ini, L"first_person", s.firstPerson);
    s.thirdPerson = ReadScale(ini, L"third_person", s.thirdPerson);
    return s;
}

void Log(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    shvi::api()->log(buf);
}

void OnKey(std::uint32_t vk, int isDown, void*) {
    static bool held[256] = {};
    if (vk >= 256) return;
    if (!isDown) { held[vk] = false; return; }
    if (held[vk]) return;
    held[vk] = true;
    if (vk == KEY_TOGGLE) { g_wantFirstPerson = !g_wantFirstPerson; g_toggled = true; }
    else if (vk == KEY_VEHICLES) { g_inVehicles = !g_inVehicles; g_vehicleToggled = true; }
    else if (vk == KEY_DUMP) g_dumpNow = true;
    else if (vk == KEY_FIND_FOV_WRITER) g_findWriters = true;
}

// The game image: VIctory maps it as a DLL from its cache, under another name.
std::uintptr_t FindTitleBase() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    std::uintptr_t found = 0;
    for (BOOL ok = Module32FirstW(snap, &me); ok && !found; ok = Module32NextW(snap, &me)) {
        auto base = reinterpret_cast<std::uintptr_t>(me.modBaseAddr);
        if (me.modBaseSize != TITLE_SIZE) continue;
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) continue;
        auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.TimeDateStamp == TITLE_TIMESTAMP) found = base;
    }
    CloseHandle(snap);
    return found;
}

// A run of int3 padding in the game's .text with room for `need` bytes, searching
// forward from `from` (so it stays within rel32 reach of it).
std::uint8_t* FindCave(std::uintptr_t base, std::uintptr_t from, std::size_t need = 0) {
    const std::size_t minRun = need ? need + 8 + 15 : CAVE_MIN;
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::memcmp(sec->Name, ".text", 5) != 0) continue;
        const std::uintptr_t lo = base + sec->VirtualAddress;
        const std::uintptr_t hi = lo + sec->Misc.VirtualSize;
        for (std::uintptr_t p = (from > lo && from < hi) ? from : lo; p + minRun < hi; ++p) {
            const auto* b = reinterpret_cast<const std::uint8_t*>(p);
            if (b[0] != 0xCC) continue;
            std::size_t n = 0;
            while (p + n < hi && b[n] == 0xCC) ++n;
            // Leave the first 8 int3s alone (they may belong to the function before).
            if (n >= minRun) return reinterpret_cast<std::uint8_t*>(p + 8 + ((16 - ((p + 8) & 15)) & 15));
            p += n;
        }
    }
    return nullptr;
}

bool InstallCapture(std::uintptr_t base) {
    auto* site = reinterpret_cast<std::uint8_t*>(base + RVA_CALL_SITE);
    const std::uintptr_t target = base + RVA_CAM_UPDATE;
    std::int32_t rel;
    std::memcpy(&rel, site + 1, 4);
    if (site[0] != 0xE8 || reinterpret_cast<std::uintptr_t>(site) + 5 + rel != target) {
        Log("first_person_native: call site does not match (%02X, target %p); nothing changed", site[0],
            reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(site) + 5 + rel));
        return false;
    }
    static const std::uint8_t prologue[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE};
    if (std::memcmp(reinterpret_cast<void*>(target), prologue, sizeof(prologue)) != 0) {
        Log("first_person_native: camera update does not match this build; nothing changed");
        return false;
    }

    std::uint8_t* c = FindCave(base, reinterpret_cast<std::uintptr_t>(site));
    if (!c) { Log("first_person_native: no int3 padding found for the stub; nothing changed"); return false; }
    for (std::size_t i = 0; i < STUB_SIZE; ++i) {
        if (c[i] != 0xCC) { Log("first_person_native: padding at %p is not free; nothing changed", c); return false; }
    }
    // mov rax, &g_lastObject ; mov [rax], rcx ; mov rax, target ; jmp rax
    std::uint8_t code[STUB_SIZE];
    const std::uintptr_t slot = reinterpret_cast<std::uintptr_t>(&g_lastObject);
    code[0] = 0x48; code[1] = 0xB8; std::memcpy(code + 2, &slot, 8);
    code[10] = 0x48; code[11] = 0x89; code[12] = 0x08;
    code[13] = 0x48; code[14] = 0xB8; std::memcpy(code + 15, &target, 8);
    code[23] = 0xFF; code[24] = 0xE0;
    DWORD oldCave;
    if (!VirtualProtect(c, STUB_SIZE, PAGE_EXECUTE_READWRITE, &oldCave)) {
        Log("first_person_native: VirtualProtect on the padding failed; nothing changed");
        return false;
    }
    std::memcpy(c, code, STUB_SIZE);
    VirtualProtect(c, STUB_SIZE, oldCave, &oldCave);
    FlushInstructionCache(GetCurrentProcess(), c, STUB_SIZE);

    const std::int64_t newRel64 = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(c)) -
                                  static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(site) + 5);
    if (newRel64 < INT32_MIN || newRel64 > INT32_MAX) { Log("first_person_native: stub %p out of reach of %p", c, site); return false; }
    const std::int32_t newRel = static_cast<std::int32_t>(newRel64);

    // The rel32 starts on an 8-byte boundary: swap it in with one atomic 8-byte write,
    // so the game thread never sees half of it.
    auto* q = reinterpret_cast<volatile LONG64*>(site + 1);
    if ((reinterpret_cast<std::uintptr_t>(q) & 7) != 0) { Log("first_person_native: call site not aligned"); return false; }
    DWORD old;
    if (!VirtualProtect(site, 16, PAGE_EXECUTE_READWRITE, &old)) { Log("first_person_native: VirtualProtect failed"); return false; }
    for (;;) {
        const LONG64 cur = *q;
        const LONG64 next = (cur & ~static_cast<LONG64>(0xFFFFFFFF)) | static_cast<std::uint32_t>(newRel);
        if (InterlockedCompareExchange64(q, next, cur) == cur) break;
    }
    VirtualProtect(site, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 16);
    Log("first_person_native: camera capture installed (title %p, stub %p)", reinterpret_cast<void*>(base), c);
    return true;
}

// Hooks the frame copy's FOV store so FovFilter sees (fov, destination frame) first.
bool InstallFovHook(std::uintptr_t base, float* finalFov) {
    auto* site = reinterpret_cast<std::uint8_t*>(base + RVA_FRAME_FOV_STORE);
    static const std::uint8_t store[] = {0xC5, 0xFA, 0x11, 0x41, 0x50};  // vmovss [rcx+0x50], xmm0
    if (std::memcmp(site, store, sizeof(store)) != 0) {
        Log("first_person_native: frame FOV store does not match; FOV left alone");
        return false;
    }
    // The 5 bytes must sit inside one aligned 16-byte block, swapped in one go.
    const std::uintptr_t block = reinterpret_cast<std::uintptr_t>(site) & ~static_cast<std::uintptr_t>(15);
    if (reinterpret_cast<std::uintptr_t>(site) + sizeof(store) > block + 16) {
        Log("first_person_native: frame FOV store crosses a 16-byte block; FOV left alone");
        return false;
    }

    // pushfq; save rax rcx rdx r8-r11; align the stack; save xmm1-5;
    // FovFilter(xmm0 = fov, rdx = rcx = destination frame) -> xmm0; restore;
    // the original store; jump back.
    std::uint8_t code[160];
    std::size_t n = 0;
    auto put = [&](std::initializer_list<std::uint8_t> bytes) { for (auto b : bytes) code[n++] = b; };
    put({0x9C, 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53});
    put({0x55, 0x48, 0x89, 0xE5, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x83, 0xEC, 0x70});
    put({0xC5, 0xF8, 0x11, 0x4C, 0x24, 0x20, 0xC5, 0xF8, 0x11, 0x54, 0x24, 0x30, 0xC5, 0xF8, 0x11, 0x5C, 0x24, 0x40,
         0xC5, 0xF8, 0x11, 0x64, 0x24, 0x50, 0xC5, 0xF8, 0x11, 0x6C, 0x24, 0x60});
    put({0x48, 0x89, 0xCA, 0x48, 0xB8});
    const std::uintptr_t fn = reinterpret_cast<std::uintptr_t>(&FovFilter);
    std::memcpy(code + n, &fn, 8); n += 8;
    put({0xFF, 0xD0});
    put({0xC5, 0xF8, 0x10, 0x4C, 0x24, 0x20, 0xC5, 0xF8, 0x10, 0x54, 0x24, 0x30, 0xC5, 0xF8, 0x10, 0x5C, 0x24, 0x40,
         0xC5, 0xF8, 0x10, 0x64, 0x24, 0x50, 0xC5, 0xF8, 0x10, 0x6C, 0x24, 0x60});
    put({0x48, 0x89, 0xEC, 0x5D, 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58, 0x9D});
    put({0xC5, 0xFA, 0x11, 0x41, 0x50});  // the original store
    put({0xFF, 0x25, 0, 0, 0, 0});         // jmp [rip+0] -> back to the game
    const std::uintptr_t ret = reinterpret_cast<std::uintptr_t>(site) + sizeof(store);
    std::memcpy(code + n, &ret, 8); n += 8;

    // The hook body lives in its own page (absolute jumps both ways). The game's
    // int3 padding only holds a 14-byte jump to it, within rel32 reach of the site.
    auto* body = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!body) { Log("first_person_native: no memory for the FOV hook; FOV left alone"); return false; }
    std::memcpy(body, code, n);
    DWORD old;
    VirtualProtect(body, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), body, n);

    std::uint8_t tramp[14] = {0xFF, 0x25, 0, 0, 0, 0};  // jmp [rip+0] -> body
    const std::uintptr_t bodyAddr = reinterpret_cast<std::uintptr_t>(body);
    std::memcpy(tramp + 6, &bodyAddr, 8);

    std::uint8_t* cave = FindCave(base, reinterpret_cast<std::uintptr_t>(site), sizeof(tramp));
    if (!cave) { Log("first_person_native: no int3 padding for the FOV hook; FOV left alone"); return false; }
    for (std::size_t i = 0; i < sizeof(tramp); ++i) {
        if (cave[i] != 0xCC) { Log("first_person_native: FOV padding not free; FOV left alone"); return false; }
    }
    const std::int64_t into = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(cave)) -
                              static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(site) + 5);
    if (into < INT32_MIN || into > INT32_MAX) {
        Log("first_person_native: FOV hook out of reach; FOV left alone");
        return false;
    }
    const std::int32_t into32 = static_cast<std::int32_t>(into);

    g_finalFrame = reinterpret_cast<const std::uint8_t*>(finalFov) - FRAME_FOV_OFFSET;

    if (!VirtualProtect(cave, sizeof(tramp), PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(cave, tramp, sizeof(tramp));
    VirtualProtect(cave, sizeof(tramp), old, &old);
    FlushInstructionCache(GetCurrentProcess(), cave, sizeof(tramp));

    // Swap `vmovss` for `jmp cave` with one 16-byte compare-exchange.
    if (!VirtualProtect(reinterpret_cast<void*>(block), 16, PAGE_EXECUTE_READWRITE, &old)) return false;
    auto* q = reinterpret_cast<LONG64*>(block);
    const std::size_t at = reinterpret_cast<std::uintptr_t>(site) - block;
    for (;;) {
        alignas(16) LONG64 cur[2] = {q[0], q[1]};
        alignas(16) std::uint8_t next[16];
        std::memcpy(next, cur, 16);
        next[at] = 0xE9;
        std::memcpy(next + at + 1, &into32, 4);
        LONG64 hi, lo;
        std::memcpy(&lo, next, 8);
        std::memcpy(&hi, next + 8, 8);
        if (InterlockedCompareExchange128(q, hi, lo, cur)) break;
    }
    VirtualProtect(reinterpret_cast<void*>(block), 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 16);
    Log("first_person_native: FOV hook installed (final frame %p, jump %p, hook %p)",
        g_finalFrame.load(), cave, body);
    return true;
}

// ---- No dark edges -------------------------------------------------------------------
// The post-processing setup copies two screen-gradient parameter blocks from globals
// (RVA 0xAB4982C.., 0xAB49884..) into the frame constants every frame. Same idea as the
// console "No Dark Edges" patch: the loads are pointed at our own table, which mirrors
// the globals every frame except for the gradient strengths, which are zeroed.
constexpr std::uintptr_t RVA_EDGE_GLOBALS = 0x0AB49820;
constexpr std::size_t EDGE_GLOBALS_SIZE = 0xA0;
struct EdgeSite { std::uintptr_t rva; std::uint8_t dispAt, len; std::uintptr_t target; };
constexpr EdgeSite EDGE_SITES[] = {
    {0x0162FA9A, 4, 8, 0x0AB49830},   // vmovaps   xmm0, [block 1 + 4]
    {0x0162FAA2, 4, 8, 0x0AB4982C},   // vunpcklpd xmm1, xmm0, [block 1]
    {0x0162FAAF, 5, 10, 0x0AB49844},  // vinsertps xmm0, xmm0, [block 1 + 0x18]
    {0x0162FAC9, 4, 8, 0x0AB49848},   // vmovss    xmm0, [block 1 strength]
    {0x0162FADB, 4, 9, 0x0AB4984C},   // vshufps   xmm0, xmm0, [block 1 strength + 4]
    {0x0162FBB8, 4, 8, 0x0AB498A0},   // vmovss    xmm0, [block 2 strength]
    {0x0162FBC6, 4, 9, 0x0AB498A4},   // vshufps   xmm0, xmm0, [block 2 strength + 4]
};
// Table offsets (relative to RVA_EDGE_GLOBALS) that are overridden.
constexpr struct { std::size_t off; float value; } EDGE_OVERRIDES[] = {
    {0x0C, 1.1f},                               // block 1 edge level = its centre level
    {0x28, 0.0f}, {0x2C, 0.0f}, {0x30, 0.0f},   // block 1 strengths
    {0x80, 0.0f}, {0x84, 0.0f}, {0x88, 0.0f},   // block 2 strengths
};

struct EdgePatch {
    std::uintptr_t base = 0;
    std::uint8_t* table = nullptr;   // 16-byte aligned like the globals (table + 0x10 <-> 0xAB49830)
    std::int32_t orig[std::size(EDGE_SITES)] = {};
    std::int32_t moved[std::size(EDGE_SITES)] = {};
    bool on = false;
};
EdgePatch g_edges;

// Writes 4-byte code displacements with every other thread of the game paused, so
// none of them can run an instruction while its bytes are half written.
void WriteCodeDisps(std::uintptr_t base, const std::int32_t* values) {
    HANDLE threads[512];
    int count = 0;
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{sizeof(te)};
        for (BOOL ok = Thread32First(snap, &te); ok && count < 512; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            if (HANDLE t = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID)) {
                if (SuspendThread(t) != static_cast<DWORD>(-1)) threads[count++] = t;
                else CloseHandle(t);
            }
        }
        CloseHandle(snap);
    }
    for (std::size_t i = 0; i < std::size(EDGE_SITES); ++i) {
        auto* at = reinterpret_cast<std::uint8_t*>(base + EDGE_SITES[i].rva + EDGE_SITES[i].dispAt);
        DWORD old;
        if (VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(at, &values[i], 4);
            VirtualProtect(at, 4, old, &old);
        }
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    for (int i = 0; i < count; ++i) { ResumeThread(threads[i]); CloseHandle(threads[i]); }
}

void RefreshEdgeTable() {
    if (!g_edges.on) return;
    std::memcpy(g_edges.table, reinterpret_cast<const void*>(g_edges.base + RVA_EDGE_GLOBALS), EDGE_GLOBALS_SIZE);
    for (const auto& o : EDGE_OVERRIDES) std::memcpy(g_edges.table + o.off, &o.value, 4);
}

bool PrepareEdges(std::uintptr_t base) {
    for (std::size_t i = 0; i < std::size(EDGE_SITES); ++i) {
        const auto& s = EDGE_SITES[i];
        auto* ins = reinterpret_cast<std::uint8_t*>(base + s.rva);
        std::memcpy(&g_edges.orig[i], ins + s.dispAt, 4);
        if (reinterpret_cast<std::uintptr_t>(ins) + s.len + g_edges.orig[i] != base + s.target) {
            Log("first_person_native: dark-edge code does not match at RVA 0x%llX; edges left alone",
                static_cast<unsigned long long>(s.rva));
            return false;
        }
    }
    // The table must be within rel32 reach: look for free space just past the image.
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    for (std::uintptr_t p = base + TITLE_SIZE; p < base + 0x7F000000; p += si.dwAllocationGranularity) {
        if (void* m = VirtualAlloc(reinterpret_cast<void*>(p), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
            g_edges.table = static_cast<std::uint8_t*>(m) + 0x20;   // + 0x20: keeps 0xAB49830 <-> 16-byte aligned
            break;
        }
    }
    if (!g_edges.table) { Log("first_person_native: no memory near the game for the edge table"); return false; }
    for (std::size_t i = 0; i < std::size(EDGE_SITES); ++i) {
        const auto& s = EDGE_SITES[i];
        const std::uintptr_t next = base + s.rva + s.len;
        const std::uintptr_t to = reinterpret_cast<std::uintptr_t>(g_edges.table) + (s.target - RVA_EDGE_GLOBALS);
        const std::int64_t d = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(next);
        if (d < INT32_MIN || d > INT32_MAX) { Log("first_person_native: edge table out of reach"); return false; }
        g_edges.moved[i] = static_cast<std::int32_t>(d);
    }
    g_edges.base = base;
    return true;
}

void SetEdges(bool on) {
    if (!g_edges.base || on == g_edges.on) return;
    if (on) { g_edges.on = true; RefreshEdgeTable(); }
    WriteCodeDisps(g_edges.base, on ? g_edges.moved : g_edges.orig);
    g_edges.on = on;
    Log("first_person_native: dark screen edges %s", on ? "removed" : "back to the game's");
}

bool ReadNoDarkEdges(const std::wstring& ini) {
    return GetPrivateProfileIntW(L"screen", L"no_dark_edges", 1, ini.c_str()) != 0;
}

template <class T> T Field(std::uintptr_t obj, std::size_t off) {
    return *reinterpret_cast<volatile T*>(obj + off);
}
template <class T> void SetField(std::uintptr_t obj, std::size_t off, T v) {
    *reinterpret_cast<volatile T*>(obj + off) = v;
}

void Dump(std::uintptr_t obj, const char* why) {
    char hex[3 * 0x60 + 1] = {};
    for (int i = 0; i < 0x60; ++i) std::snprintf(hex + i * 3, 4, "%02X ", Field<std::uint8_t>(obj, 0x90 + i));
    Log("first_person_native: %s obj %p mode %d prev %d override %d requested %d | +0x90: %s", why,
        reinterpret_cast<void*>(obj), Field<std::int32_t>(obj, OFF_MODE), Field<std::int32_t>(obj, OFF_PREV_MODE),
        Field<std::int32_t>(obj, OFF_OVERRIDE), Field<std::int32_t>(obj, OFF_REQUESTED), hex);
}

void ScriptMain(void*) {
    const std::uintptr_t base = FindTitleBase();
    if (!base) { Log("first_person_native: game image not found; nothing changed"); return; }
    if (!InstallCapture(base)) return;
    Log("first_person_native: ready. F6 first person on/off, F8 also in vehicles (now %s), F7 log camera fields",
        g_inVehicles ? "ON" : "OFF");

    const std::wstring ini = IniPath();
    FovSettings fov = LoadFov(ini);
    float* const finalFov = FindFinalFov(base);
    if (!finalFov) {
        Log("first_person_native: final FOV getter does not match; FOV left alone");
    } else if (InstallFovHook(base, finalFov)) {
        Log("first_person_native: FOV first person x%.2f, third person x%.2f (%.1f deg now; edit "
            "first_person_native.ini, read every few seconds; F9 logs what writes the FOV)",
            fov.firstPerson, fov.thirdPerson, *finalFov);
    }

    if (GetPrivateProfileIntW(L"screen", L"no_dark_edges", -1, ini.c_str()) == -1)
        WritePrivateProfileStringW(L"screen", L"no_dark_edges", L"1", ini.c_str());
    if (PrepareEdges(base)) SetEdges(ReadNoDarkEdges(ini));

    std::uintptr_t lastObj = 0;
    std::int32_t lastMode = -99, lastPrev = -99, lastReq = -99;
    std::int32_t savedRequest = 0;
    bool holding = false;
    bool lastOnFoot = true;
    unsigned frame = 0;

    for (;;) {
        if (finalFov && g_findWriters.exchange(false)) FindFovWriters(base, finalFov);
        RefreshEdgeTable();
        if (++frame % 180 == 0) {
            SetEdges(ReadNoDarkEdges(ini));
            const FovSettings next = LoadFov(ini);
            if (next.firstPerson != fov.firstPerson || next.thirdPerson != fov.thirdPerson) {
                fov = next;
                Log("first_person_native: FOV now first person x%.2f, third person x%.2f", fov.firstPerson,
                    fov.thirdPerson);
            }
        }
        const std::uintptr_t obj = g_lastObject;
        if (obj) {
            if (obj != lastObj) { Dump(obj, "camera object"); lastObj = obj; }
            const auto mode = Field<std::int32_t>(obj, OFF_MODE);
            g_fovScale = mode == MODE_FIRST_PERSON ? fov.firstPerson : fov.thirdPerson;
            if (finalFov && frame % 180 == 0 && mode == MODE_FIRST_PERSON) {
                Log("first_person_native: final FOV %.1f deg (first person)", *finalFov);
            }

            const auto prev = Field<std::int32_t>(obj, OFF_PREV_MODE);
            const auto req = Field<std::int32_t>(obj, OFF_REQUESTED);
            if (mode != lastMode || prev != lastPrev || req != lastReq) {
                Log("first_person_native: mode %d prev %d requested %d%s | final FOV %.1f deg", mode, prev, req,
                    holding ? " (F6 holding)" : "", finalFov ? *finalFov : 0.0f);
                lastMode = mode; lastPrev = prev; lastReq = req;
            }
            if (g_dumpNow.exchange(false)) Dump(obj, "F7");

            const shvi_entity_ref ped = N::PLAYER_PED_ID();
            const bool onFoot = !N::IS_PED_IN_ANY_VEHICLE(ped, false, false, false);
            if (onFoot != lastOnFoot) {
                Dump(obj, onFoot ? "left vehicle" : "entered vehicle");
                lastOnFoot = onFoot;
            }
            const bool want = g_wantFirstPerson && (onFoot || g_inVehicles);
            if (g_toggled.exchange(false)) {
                Log("first_person_native: F6 -> %s%s", g_wantFirstPerson ? "first person" : "back",
                    g_wantFirstPerson && !onFoot && !g_inVehicles ? " (waits until you are on foot)" : "");
            }
            if (g_vehicleToggled.exchange(false)) {
                Log("first_person_native: F8 -> first person in vehicles %s", g_inVehicles ? "ON" : "OFF");
            }
            if (want) {
                if (!holding) { savedRequest = req; holding = true; Dump(obj, "before first person"); }
                if (req != MODE_FIRST_PERSON) SetField<std::int32_t>(obj, OFF_REQUESTED, MODE_FIRST_PERSON);
            } else if (holding) {
                SetField<std::int32_t>(obj, OFF_REQUESTED, savedRequest == MODE_FIRST_PERSON ? 0 : savedRequest);
                holding = false;
                Log("first_person_native: request given back (%d)", savedRequest);
            }
        }
        shvi::wait(0);
    }
}

}  // namespace

extern "C" SHVI_PLUGIN_EXPORT int shvi_plugin_load(const shvi_api* api) {
    if (!api || api->abi_major != SHVI_ABI_MAJOR || !SHVI_API_HAS(api, keyboard_register)) {
        return SHVI_E_ABI_MISMATCH;
    }
    shvi::api() = api;
    api->keyboard_register(&OnKey, nullptr);
    return api->script_register(SHVI_THIS_MODULE, &ScriptMain, nullptr);
}
