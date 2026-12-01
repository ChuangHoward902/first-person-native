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
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

namespace {

namespace N = shvi::nativedb::all;

constexpr std::uint32_t KEY_TOGGLE = 0x75;  // F6
constexpr std::uint32_t KEY_DUMP   = 0x76;  // F7
constexpr std::uint32_t KEY_VEHICLES = 0x77;  // F8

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

// Written by the stub on the game's camera thread, read by our script.
volatile std::uintptr_t g_lastObject = 0;

// The stub lives in int3 padding between the game's own functions (always within
// rel32 reach of the call site). It only uses rax, which is free at a call.
constexpr std::size_t STUB_SIZE = 25;
constexpr std::size_t CAVE_MIN = 48;  // only use a padding run at least this long

// First-person-only FOV. The ultrawide mod's FOV patch (fov_scale in its
// uw-options.ini) multiplies the camera FOV by one float that the game reads
// every frame: `vmulss xmm7, xmm7, [rip+disp]` at this RVA, the float right after
// its jump back. We set that float per view: one value in first person, another
// otherwise. Without that patch in place the FOV is left alone.
constexpr std::uintptr_t RVA_UW_FOV_CODE  = 0x05F409D2;
constexpr std::uintptr_t RVA_UW_FOV_SCALE = 0x05F409E7;

class FovControl {
public:
    bool Init(std::uintptr_t base) {
        const auto* code = reinterpret_cast<const std::uint8_t*>(base + RVA_UW_FOV_CODE);
        static const std::uint8_t vmulss[] = {0xC5, 0xC2, 0x59, 0x3D};
        std::int32_t disp;
        std::memcpy(&disp, code + 4, 4);
        if (std::memcmp(code, vmulss, sizeof(vmulss)) != 0 ||
            reinterpret_cast<std::uintptr_t>(code) + 8 + disp != base + RVA_UW_FOV_SCALE) {
            return false;
        }
        scale_ = reinterpret_cast<float*>(base + RVA_UW_FOV_SCALE);
        current_ = *scale_;
        return true;
    }
    float Current() const { return current_; }
    void Set(float v) {
        if (!scale_ || v == current_) return;
        DWORD old;
        if (!VirtualProtect(scale_, sizeof(float), PAGE_EXECUTE_READWRITE, &old)) return;
        *reinterpret_cast<volatile float*>(scale_) = v;
        VirtualProtect(scale_, sizeof(float), old, &old);
        current_ = v;
    }

private:
    float* scale_ = nullptr;
    float current_ = 1.0f;
};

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

// A run of int3 padding in the game's .text, starting the search at the call site.
std::uint8_t* FindCave(std::uintptr_t base, std::uintptr_t from) {
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::memcmp(sec->Name, ".text", 5) != 0) continue;
        const std::uintptr_t lo = base + sec->VirtualAddress;
        const std::uintptr_t hi = lo + sec->Misc.VirtualSize;
        for (std::uintptr_t p = (from > lo && from < hi) ? from : lo; p + CAVE_MIN < hi; ++p) {
            const auto* b = reinterpret_cast<const std::uint8_t*>(p);
            if (b[0] != 0xCC) continue;
            std::size_t n = 0;
            while (p + n < hi && b[n] == 0xCC) ++n;
            // Leave the first 8 int3s alone (they may belong to the function before).
            if (n >= CAVE_MIN) return reinterpret_cast<std::uint8_t*>(p + 8 + ((16 - ((p + 8) & 15)) & 15));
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
    FovControl fovControl;
    const bool fovReady = fovControl.Init(base);
    if (fovReady) {
        Log("first_person_native: FOV ready (ultrawide mod's patch found): first person x%.2f, third person x%.2f "
            "(edit first_person_native.ini; read every few seconds)", fov.firstPerson, fov.thirdPerson);
    } else {
        Log("first_person_native: FOV left alone: the ultrawide mod's FOV patch is not in place "
            "(set fov_scale in uw-options.ini to something other than 1, and a non-Auto resolution)");
    }

    std::uintptr_t lastObj = 0;
    std::int32_t lastMode = -99, lastPrev = -99, lastReq = -99;
    std::int32_t savedRequest = 0;
    bool holding = false;
    bool lastOnFoot = true;
    unsigned frame = 0;

    for (;;) {
        if (fovReady && ++frame % 180 == 0) {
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
            if (fovReady) fovControl.Set(mode == MODE_FIRST_PERSON ? fov.firstPerson : fov.thirdPerson);
            const auto prev = Field<std::int32_t>(obj, OFF_PREV_MODE);
            const auto req = Field<std::int32_t>(obj, OFF_REQUESTED);
            if (mode != lastMode || prev != lastPrev || req != lastReq) {
                Log("first_person_native: mode %d prev %d requested %d%s", mode, prev, req, holding ? " (F6 holding)" : "");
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
