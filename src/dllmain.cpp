#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincrypt.h>
#include <d3d9.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <fstream>
#include <string>

#pragma comment(lib, "advapi32.lib")

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float  kAspect16_9 = 16.0f / 9.0f;

struct Config {
    int ResDetect = 1;
    int FixAspectRatio = 1;
    int FMVWidescreenMode = 1;
    int WindowedMode = 0; // 0 = Fullscreen, 1 = Borderless, 2 = Border
};

struct BuildProfile {
    uint32_t  peTimeStamp;
    uintptr_t resWhitelistJmp;       // 33 C0 39 88 -> EB 1D
    uintptr_t g_DisplayMgr;
    uintptr_t g_DeviceWrapperPtr;
    uintptr_t g_WindowedFlag;
    uintptr_t g_DefaultAspect16_9;
    uintptr_t fnGetResolution;       // __thiscall ModeEntry*(void* mgr)
    uintptr_t fnGetWindowedCfg;      // __thiscall uint32_t(void* mgr, int key)
    uintptr_t fnWinInit;             // 83 EC 48 53 55 56
    uintptr_t callSetResolution;     // E8 ... inside WinInit
    uintptr_t fnFillPresentParams;   // 83 EC 1C 53 55 (called by CreateDevice & ResetDevice)
    uintptr_t iatCreateWindowExA;
    uintptr_t iatDirect3DCreate9;
    uintptr_t mouseWinOffset;        // 83 E1 18 -> 83 E1 00 for Borderless
    uintptr_t mouseWideMulPtr;       // 4-byte ptr inside fmul qword ptr [...]
    uintptr_t mouseWideSubPtr;       // 4-byte ptr inside fsub qword ptr [...]
    uintptr_t fnGetAspectRatio;      // __cdecl float()
    uintptr_t hudDivBasePtr;         // 4-byte ptr inside fdivr qword ptr [009A2BD8] (val=1.2266666889)
    uintptr_t setProjectionHook;     // 0F B7 CB 89 4C 24 28 (7 bytes)
    uintptr_t drawFmvTail;           // E8 ... (call IsWidescreen at end of DrawFMV)
};

constexpr BuildProfile kProfileRegular = {
    0x4727C078,
    0x006EE40E,
    0x00A64950,
    0x00A64964,
    0x00A6498C,
    0x00A64E48,
    0x006E4080,
    0x006DD050,
    0x006F1120,
    0x006F1253,
    0x006E34C0,
    0x00916400,
    0x00916520,
    0x006F1559,
    0x006F15C2,
    0x006F15C8,
    0x004BC440,
    0x004B3E88,
    0x006E2AA5,
    0x004B4B3F
};

constexpr BuildProfile kProfilePorsche = {
    0x47A35A50,
    0x006EE5CE,
    0x00A64A50,
    0x00A64A64,
    0x00A64A8C,
    0x00A64F48,
    0x006E4070,
    0x006DD010,
    0x006F1300,
    0x006F1433,
    0x006E34B0,
    0x00916400,
    0x00916520,
    0x006F1739,
    0x006F17A2,
    0x006F17A8,
    0x004BC380,
    0x004B3DD8,
    0x006E2A95,
    0x004B4A8F
};

struct ModeEntry {
    uint32_t width;
    uint32_t height;
    uint32_t refreshRate;
};

using GetResolutionFn     = ModeEntry* (__thiscall*)(void* mgr);
using GetWindowedCfgFn    = uint32_t(__thiscall*)(void* mgr, int key);
using SetResolutionFn     = void(__thiscall*)(void* mgr, uint32_t w, uint32_t h, uint32_t hz);
using FillPresentParamsFn = void(__thiscall*)(void* devWrap, uint8_t* cfg);
using DrawFmvQuadFn       = void(__thiscall*)(void* renderer, void* target, int flag);
using CreateWindowExAFn   = HWND(WINAPI*)(DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
using Direct3DCreate9Fn   = IDirect3D9*(WINAPI*)(UINT);
using CreateDeviceFn      = HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);

Config              g_Cfg{};
const BuildProfile* g_Prof = nullptr;
HWND                g_GameHwnd = nullptr;

uint32_t g_LastModeW    = 0;
uint32_t g_LastModeH    = 0;
uint32_t g_LastCfgW     = 0;
uint32_t g_LastCfgH     = 0;

double g_MouseWideSpanX = 480.0 * (16.0 / 9.0);
double g_MouseWideOffX  = 240.0 * (16.0 / 9.0) - 320.0;

uintptr_t           g_WinInitRetAddr      = 0;
uintptr_t           g_SetProjRetAddr      = 0;
SetResolutionFn     g_OrigSetResolution   = nullptr;
FillPresentParamsFn g_OrigFillPP          = nullptr;
CreateWindowExAFn   g_OrigCreateWindowExA = nullptr;
Direct3DCreate9Fn   g_OrigDirect3DCreate9 = nullptr;
CreateDeviceFn      g_OrigCreateDevice    = nullptr;

// ============================================================================
// INI parsing, MD5 detection, and memory patching utilities
// ============================================================================

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

void ParseConfigFile(const std::string& iniPath) {
    std::ifstream in(iniPath);
    if (!in.is_open()) return;

    std::string line;
    bool firstLine = true;
    while (std::getline(in, line)) {
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }

        size_t commentPos = line.find("//");
        size_t semiPos = line.find(';');
        size_t hashPos = line.find('#');
        if (semiPos != std::string::npos && (commentPos == std::string::npos || semiPos < commentPos)) {
            commentPos = semiPos;
        }
        if (hashPos != std::string::npos && (commentPos == std::string::npos || hashPos < commentPos)) {
            commentPos = hashPos;
        }
        if (commentPos != std::string::npos) {
            line.erase(commentPos);
        }

        line = Trim(line);
        if (line.empty() || line[0] == '[') continue;

        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));
        if (key.empty() || val.empty()) continue;

        int intVal = std::atoi(val.c_str());
        if (_stricmp(key.c_str(), "ResDetect") == 0) {
            g_Cfg.ResDetect = intVal;
        } else if (_stricmp(key.c_str(), "FixAspectRatio") == 0) {
            g_Cfg.FixAspectRatio = intVal;
        } else if (_stricmp(key.c_str(), "FMVWidescreenMode") == 0) {
            g_Cfg.FMVWidescreenMode = intVal;
        } else if (_stricmp(key.c_str(), "WindowedMode") == 0) {
            g_Cfg.WindowedMode = intVal;
        }
    }
}

bool ComputeFileMD5(const char* path, std::string& outHex) {
    HANDLE hFile = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    bool ok = false;

    if (CryptAcquireContextA(&hProv, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT) &&
        CryptCreateHash(hProv, CALG_MD5, 0, 0, &hHash)) {
        BYTE buf[16384];
        DWORD bytesRead = 0;
        ok = true;
        while (ReadFile(hFile, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
            if (!CryptHashData(hHash, buf, bytesRead, 0)) {
                ok = false;
                break;
            }
        }
        BYTE hash[16]{};
        DWORD hashLen = sizeof(hash);
        if (ok && CryptGetHashParam(hHash, HP_HASHVAL, hash, &hashLen, 0)) {
            char hex[33]{};
            for (int i = 0; i < 16; ++i) {
                std::snprintf(hex + i * 2, 3, "%02X", hash[i]);
            }
            outHex = hex;
        } else {
            ok = false;
        }
    }

    if (hHash) CryptDestroyHash(hHash);
    if (hProv) CryptReleaseContext(hProv, 0);
    CloseHandle(hFile);
    return ok;
}

bool CheckBytes(uintptr_t addr, const uint8_t* expected, size_t len) {
    return std::memcmp(reinterpret_cast<const void*>(addr), expected, len) == 0;
}

bool WriteMem(uintptr_t addr, const void* data, size_t len) {
    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), data, len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addr), len);
    VirtualProtect(reinterpret_cast<void*>(addr), len, oldProt, &oldProt);
    return true;
}

bool WriteU32(uintptr_t addr, uint32_t value) {
    return WriteMem(addr, &value, sizeof(value));
}

bool WriteJmp(uintptr_t from, uintptr_t to, size_t totalBytes) {
    if (totalBytes < 5) return false;
    uint8_t patch[32]{};
    if (totalBytes > sizeof(patch)) return false;
    patch[0] = 0xE9;
    int32_t rel = static_cast<int32_t>(to - (from + 5));
    std::memcpy(patch + 1, &rel, 4);
    for (size_t i = 5; i < totalBytes; ++i) patch[i] = 0x90;
    return WriteMem(from, patch, totalBytes);
}

uintptr_t DecodeRelCallTarget(uintptr_t callSite) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(callSite);
    if (p[0] != 0xE8) return 0;
    int32_t rel = 0;
    std::memcpy(&rel, p + 1, 4);
    return static_cast<uintptr_t>(callSite + 5 + rel);
}

uintptr_t HookRelCall(uintptr_t callSite, uintptr_t hookTarget) {
    uintptr_t origTarget = DecodeRelCallTarget(callSite);
    if (!origTarget) return 0;
    int32_t newRel = static_cast<int32_t>(hookTarget - (callSite + 5));
    if (!WriteMem(callSite + 1, &newRel, 4)) return 0;
    return origTarget;
}

void* InstallDetour5(uintptr_t target, uintptr_t hookFn, const uint8_t expected[5]) {
    if (!CheckBytes(target, expected, 5)) return nullptr;

    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;

    std::memcpy(tramp, reinterpret_cast<const void*>(target), 5);
    tramp[5] = 0xE9;
    int32_t backRel = static_cast<int32_t>((target + 5) - (reinterpret_cast<uintptr_t>(tramp) + 10));
    std::memcpy(tramp + 6, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, 10);

    if (!WriteJmp(target, hookFn, 5)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return nullptr;
    }
    return tramp;
}

// ============================================================================
// Engine helpers & window geometry
// ============================================================================

HWND GetGameHwnd() {
    if (g_Prof) {
        HWND mgrHwnd = *reinterpret_cast<HWND*>(g_Prof->g_DisplayMgr + 0x18);
        if (mgrHwnd && IsWindow(mgrHwnd)) {
            g_GameHwnd = mgrHwnd;
            return mgrHwnd;
        }
    }
    return (g_GameHwnd && IsWindow(g_GameHwnd)) ? g_GameHwnd : nullptr;
}

ModeEntry* GetModeEntry() {
    if (!g_Prof) return nullptr;
    void* mgr = reinterpret_cast<void*>(g_Prof->g_DisplayMgr);
    auto getRes = reinterpret_cast<GetResolutionFn>(g_Prof->fnGetResolution);
    return getRes(mgr);
}

void SyncWindowedConfig(uint32_t w, uint32_t h) {
    if (!g_Prof || w == 0 || h == 0) return;
    auto* mgr = reinterpret_cast<uint8_t*>(g_Prof->g_DisplayMgr);
    uint8_t* cfg = *reinterpret_cast<uint8_t**>(mgr + 0x54);
    if (!cfg) return;
    *reinterpret_cast<uint32_t*>(cfg + 0x6C) = w;
    *reinterpret_cast<uint32_t*>(cfg + 0x70) = h;
}

void ReadWindowedConfig(uint32_t& outW, uint32_t& outH) {
    outW = 0;
    outH = 0;
    if (!g_Prof) return;
    void* mgr = reinterpret_cast<void*>(g_Prof->g_DisplayMgr);
    auto getCfg = reinterpret_cast<GetWindowedCfgFn>(g_Prof->fnGetWindowedCfg);
    outW = getCfg(mgr, 0x14);
    outH = getCfg(mgr, 0x15);
}

void GetActiveResolution(uint32_t& outW, uint32_t& outH) {
    outW = 640;
    outH = 480;
    if (!g_Prof) return;

    const int windowed = *reinterpret_cast<const int*>(g_Prof->g_WindowedFlag);
    if (windowed != 0) {
        uint32_t w = 0, h = 0;
        ReadWindowedConfig(w, h);
        if (w > 0 && h > 0) {
            outW = w;
            outH = h;
            return;
        }
    }

    ModeEntry* m = GetModeEntry();
    if (m && m->width > 0 && m->height > 0) {
        outW = m->width;
        outH = m->height;
    }
}

IDirect3DDevice9* GetD3D9Device() {
    if (!g_Prof) return nullptr;
    auto* wrapPtr = *reinterpret_cast<uintptr_t**>(g_Prof->g_DeviceWrapperPtr);
    if (!wrapPtr) return nullptr;
    return reinterpret_cast<IDirect3DDevice9*>(*wrapPtr);
}

void ComputeWindowLayout(int clientW, int clientH, DWORD& outExStyle, DWORD& outStyle, int& outX, int& outY, int& outW, int& outH) {
    if (g_Cfg.WindowedMode == 1) {
        // Borderless Windowed
        outExStyle = 0;
        outStyle = WS_POPUP | WS_VISIBLE;
        int screenW = GetSystemMetrics(SM_CXSCREEN);
        int screenH = GetSystemMetrics(SM_CYSCREEN);
        outX = (screenW > clientW) ? (screenW - clientW) / 2 : 0;
        outY = (screenH > clientH) ? (screenH - clientH) / 2 : 0;
        outW = clientW;
        outH = clientH;
    } else {
        // Bordered Windowed (WindowedMode == 2)
        outExStyle = 0;
        outStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
        RECT rc{ 0, 0, clientW, clientH };
        AdjustWindowRectEx(&rc, outStyle, FALSE, outExStyle);
        outW = rc.right - rc.left;
        outH = rc.bottom - rc.top;

        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
        int workW = work.right - work.left;
        int workH = work.bottom - work.top;
        outX = work.left + ((workW > outW) ? (workW - outW) / 2 : 0);
        outY = work.top + ((workH > outH) ? (workH - outH) / 2 : 0);
    }
}

void ApplyWindowStyleAndSize(HWND hwnd, uint32_t clientW, uint32_t clientH) {
    if (!hwnd || !IsWindow(hwnd) || clientW == 0 || clientH == 0) return;
    if (g_Cfg.WindowedMode != 1 && g_Cfg.WindowedMode != 2) return;

    DWORD exStyle = 0, style = 0;
    int x = 0, y = 0, winW = 0, winH = 0;
    ComputeWindowLayout(static_cast<int>(clientW), static_cast<int>(clientH), exStyle, style, x, y, winW, winH);

    RECT curClient{};
    GetClientRect(hwnd, &curClient);
    const LONG curStyle = GetWindowLongA(hwnd, GWL_STYLE);
    const bool sizeMatches = ((curClient.right - curClient.left) == static_cast<LONG>(clientW)) &&
                             ((curClient.bottom - curClient.top) == static_cast<LONG>(clientH));
    const bool styleMatches = (static_cast<DWORD>(curStyle) == style);
    if (sizeMatches && styleMatches) return;

    SetWindowLongA(hwnd, GWL_EXSTYLE, static_cast<LONG>(exStyle));
    SetWindowLongA(hwnd, GWL_STYLE, static_cast<LONG>(style));

    UINT flags = SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_SHOWWINDOW;
    if (GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) {
        flags |= SWP_ASYNCWINDOWPOS;
    }
    SetWindowPos(hwnd, HWND_NOTOPMOST, x, y, winW, winH, flags);
}

float __cdecl Hook_GetAspectRatio();

// ============================================================================
// Hooks: WindowedMode + Dynamic In-Game Resolution Change
// ============================================================================

void __stdcall OnWinInitEntry() {
    if (g_Prof && (g_Cfg.WindowedMode == 1 || g_Cfg.WindowedMode == 2)) {
        *reinterpret_cast<int*>(g_Prof->g_WindowedFlag) = 1;
    }
}

__declspec(naked) void Hook_WinInit() {
    __asm {
        pushad
        pushfd
        call OnWinInitEntry
        popfd
        popad
        sub esp, 0x48
        push ebx
        push ebp
        push esi
        jmp g_WinInitRetAddr
    }
}

void __fastcall Hook_SetResolution(void* mgr, void* /*edx*/, uint32_t w, uint32_t h, uint32_t hz) {
    if (g_OrigSetResolution) {
        g_OrigSetResolution(mgr, w, h, hz);
    }
    if (g_Prof && (g_Cfg.WindowedMode == 1 || g_Cfg.WindowedMode == 2)) {
        uint32_t cfgW = 0, cfgH = 0;
        ReadWindowedConfig(cfgW, cfgH);
        ModeEntry* m = GetModeEntry();
        if (m && m->width > 0 && m->height > 0) {
            if (cfgW == 0 || cfgH == 0) {
                SyncWindowedConfig(m->width, m->height);
                cfgW = m->width;
                cfgH = m->height;
            }
            g_LastModeW = m->width;
            g_LastModeH = m->height;
            g_LastCfgW  = cfgW;
            g_LastCfgH  = cfgH;
        }
    }
}

// Direct detour on FillPresentParams (0x006E34C0 Regular / 0x006E34B0 Porsche):
// Intercepts BOTH initial CreateDevice AND every in-game ResetDevice (resolution switch / Alt-Tab)
void __fastcall Hook_FillPresentParams(void* devWrapPtr, void* /*edx*/, uint8_t* cfg) {
    auto* devWrap = static_cast<uint8_t*>(devWrapPtr);
    const bool isWindowed = (g_Cfg.WindowedMode == 1 || g_Cfg.WindowedMode == 2);

    uint32_t targetW = 0;
    uint32_t targetH = 0;
    HWND hwnd = GetGameHwnd();

    if (isWindowed && devWrap) {
        if (g_Prof) {
            *reinterpret_cast<int*>(g_Prof->g_WindowedFlag) = 1;
        }

        devWrap[0x19C] = 1;
        if (hwnd) {
            *reinterpret_cast<HWND*>(devWrap + 0x1A0) = hwnd;
        }

        uint32_t cfgW = cfg ? *reinterpret_cast<uint32_t*>(cfg + 0x6C) : 0;
        uint32_t cfgH = cfg ? *reinterpret_cast<uint32_t*>(cfg + 0x70) : 0;
        ModeEntry* mode = GetModeEntry();
        uint32_t modeW = (mode && mode->width > 0) ? mode->width : 0;
        uint32_t modeH = (mode && mode->height > 0) ? mode->height : 0;

        if (cfgW > 0 && cfgH > 0 && (cfgW != g_LastCfgW || cfgH != g_LastCfgH)) {
            targetW = cfgW;
            targetH = cfgH;
        } else if (modeW > 0 && modeH > 0 && (modeW != g_LastModeW || modeH != g_LastModeH)) {
            targetW = modeW;
            targetH = modeH;
        } else if (cfgW > 0 && cfgH > 0) {
            targetW = cfgW;
            targetH = cfgH;
        } else if (modeW > 0 && modeH > 0) {
            targetW = modeW;
            targetH = modeH;
        }

        if (targetW > 0 && targetH > 0) {
            if (cfg) {
                *reinterpret_cast<uint32_t*>(cfg + 0x6C) = targetW;
                *reinterpret_cast<uint32_t*>(cfg + 0x70) = targetH;
            }
            SyncWindowedConfig(targetW, targetH);
            g_LastCfgW = targetW;
            g_LastCfgH = targetH;
        }
        if (modeW > 0 && modeH > 0) {
            g_LastModeW = modeW;
            g_LastModeH = modeH;
        }
    }

    if (g_OrigFillPP) {
        g_OrigFillPP(devWrapPtr, cfg);
    }

    if (isWindowed && devWrap) {
        auto* pp = reinterpret_cast<D3DPRESENT_PARAMETERS*>(devWrap + 0x134);
        if (targetW == 0 || targetH == 0) {
            GetActiveResolution(targetW, targetH);
        }

        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
        if (targetW > 0 && targetH > 0) {
            pp->BackBufferWidth = targetW;
            pp->BackBufferHeight = targetH;
        }
        if (hwnd) {
            pp->hDeviceWindow = hwnd;
            ApplyWindowStyleAndSize(hwnd, pp->BackBufferWidth, pp->BackBufferHeight);
        }
    }

    if (g_Cfg.FixAspectRatio) {
        Hook_GetAspectRatio();
    }
}

HWND WINAPI Hook_CreateWindowExA(
    DWORD dwExStyle, LPCSTR lpClassName, LPCSTR lpWindowName, DWORD dwStyle,
    int X, int Y, int nWidth, int nHeight,
    HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, LPVOID lpParam)
{
    uint32_t w = 0, h = 0;
    GetActiveResolution(w, h);
    int clientW = (w > 0) ? static_cast<int>(w) : nWidth;
    int clientH = (h > 0) ? static_cast<int>(h) : nHeight;

    if (g_Cfg.WindowedMode == 1 || g_Cfg.WindowedMode == 2) {
        ComputeWindowLayout(clientW, clientH, dwExStyle, dwStyle, X, Y, nWidth, nHeight);
    }

    HWND hwnd = g_OrigCreateWindowExA(dwExStyle, lpClassName, lpWindowName, dwStyle,
                                      X, Y, nWidth, nHeight, hWndParent, hMenu, hInstance, lpParam);
    if (hwnd) {
        g_GameHwnd = hwnd;
    }
    return hwnd;
}

HRESULT STDMETHODCALLTYPE Hook_D3D9CreateDevice(
    IDirect3D9* pD3D, UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow,
    DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPP, IDirect3DDevice9** ppDevice)
{
    if (hFocusWindow) g_GameHwnd = hFocusWindow;
    else if (pPP && pPP->hDeviceWindow) g_GameHwnd = pPP->hDeviceWindow;

    const bool isWindowed = (g_Cfg.WindowedMode == 1 || g_Cfg.WindowedMode == 2);
    if (pPP && isWindowed) {
        uint32_t w = pPP->BackBufferWidth;
        uint32_t h = pPP->BackBufferHeight;
        if (w == 0 || h == 0) GetActiveResolution(w, h);

        pPP->Windowed = TRUE;
        pPP->FullScreen_RefreshRateInHz = 0;
        pPP->BackBufferWidth = w;
        pPP->BackBufferHeight = h;
        if (g_GameHwnd) pPP->hDeviceWindow = g_GameHwnd;
    }

    HRESULT hr = g_OrigCreateDevice(pD3D, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPP, ppDevice);
    if (hr == D3DERR_INVALIDCALL && pPP && isWindowed) {
        pPP->BackBufferFormat = D3DFMT_UNKNOWN;
        pPP->PresentationInterval = D3DPRESENT_INTERVAL_DEFAULT;
        hr = g_OrigCreateDevice(pD3D, Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPP, ppDevice);
    }
    return hr;
}

IDirect3D9* WINAPI Hook_Direct3DCreate9(UINT SDKVersion) {
    IDirect3D9* pD3D = g_OrigDirect3DCreate9 ? g_OrigDirect3DCreate9(SDKVersion) : nullptr;
    if (pD3D) {
        auto** vtbl = *reinterpret_cast<void***>(pD3D);
        if (vtbl && vtbl[16] != reinterpret_cast<void*>(&Hook_D3D9CreateDevice)) {
            if (!g_OrigCreateDevice) {
                g_OrigCreateDevice = reinterpret_cast<CreateDeviceFn>(vtbl[16]);
            }
            WriteU32(reinterpret_cast<uintptr_t>(&vtbl[16]),
                     static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&Hook_D3D9CreateDevice)));
        }
    }
    return pD3D;
}

// ============================================================================
// Hooks: FixAspectRatio (Native 16:9 HUD/Menu + No 4:3 Cropping + Ultrawide Hor+)
// ============================================================================

float __cdecl Hook_GetAspectRatio() {
    auto* devWrap = *reinterpret_cast<uint8_t**>(g_Prof->g_DeviceWrapperPtr);
    if (!devWrap) {
        return *reinterpret_cast<const float*>(g_Prof->g_DefaultAspect16_9);
    }

    uint32_t w = 0, h = 0;
    GetActiveResolution(w, h);
    float aspect = (h > 0) ? (static_cast<float>(w) / static_cast<float>(h)) : kAspect16_9;

    if (g_Cfg.FixAspectRatio) {
        // Keep HUD/mouse virtual span >= 16:9 so 4:3 resolutions never crop the 16:9 FEng menu/HUD
        double hudAspect = (aspect < kAspect16_9) ? static_cast<double>(kAspect16_9) : static_cast<double>(aspect);
        g_MouseWideSpanX = 480.0 * hudAspect;
        g_MouseWideOffX  = 240.0 * hudAspect - 320.0;
    }
    return aspect;
}

float __cdecl Hook_GetHudAspectRatio() {
    float aspect = Hook_GetAspectRatio();
    // Original HUD_Aspect_Func divides 1.2266666889 / aspect:
    //   - On 16:9: 1.2266666889 / 1.777778 = 0.69 (exact native 16:9 HUD & Menu placement!)
    //   - On 4:3 / 16:10: clamped to 16:9 (0.69) so elements never crop when switching 16:9 -> 4:3
    //   - On 21:9+: scales dynamically with aspect (e.g. 0.5175 on 21:9) with zero HUD stretch
    return (aspect < kAspect16_9) ? kAspect16_9 : aspect;
}

void __cdecl FixProjectionFov(int viewID, uint32_t fovAngle16, float* pFovMult, float* pInvAspect) {
    // ONLY adjust the 6 main 3D gameplay cameras!
    // Never touch FEng / Menu / reflection / shadow views (fixes the black border around the main menu).
    const bool isMainCam = (viewID == 1 || viewID == 2 || viewID == 5 ||
                            viewID == 6 || viewID == 0x19 || viewID == 0x28);
    if (!isMainCam || fovAngle16 == 0) return;

    float aspect = Hook_GetAspectRatio();
    if (aspect <= 1.35f) return; // Native 4:3 branch in SetProjection is already exact

    // Native 16:9 branch in SetProjection is already exact (~1.7778);
    // only convert non-16:9 widescreen (16:10, 21:9, 32:9) to Hor+ anchored to the game's native 16:9 vertical FOV.
    if (std::fabs(aspect - kAspect16_9) < 0.01f) return;

    const double ratio         = static_cast<double>(aspect) / static_cast<double>(kAspect16_9);
    const double halfAngleBase = static_cast<double>(fovAngle16) * 0.5 * (2.0 * kPi / 65536.0);
    const double h16_9         = halfAngleBase * static_cast<double>(*pFovMult);
    double hNew                = std::atan(std::tan(h16_9) * ratio);

    constexpr double kMaxHalfFov = 78.0 * (kPi / 180.0);
    if (hNew > kMaxHalfFov) hNew = kMaxHalfFov;

    *pInvAspect = static_cast<float>(static_cast<double>(*pInvAspect) * ratio);
    *pFovMult   = static_cast<float>(hNew / halfAngleBase);
}

__declspec(naked) void Hook_SetProjection() {
    __asm {
        pushad
        pushfd
        lea eax, [esp + 0x34]
        push eax
        lea eax, [esp + 0x54]
        push eax
        movzx eax, bx
        push eax
        mov eax, [ebp + 0x08]
        push eax
        call FixProjectionFov
        add esp, 16
        popfd
        popad
        movzx ecx, bx
        mov [esp + 0x28], ecx
        jmp g_SetProjRetAddr
    }
}

void __cdecl DrawFMV_Impl(void* pRenderer, void* pTarget) {
    if (!pRenderer) return;
    auto** vtbl = *reinterpret_cast<void***>(pRenderer);
    auto drawQuad = reinterpret_cast<DrawFmvQuadFn>(vtbl[2]);

    if (g_Cfg.FMVWidescreenMode) {
        drawQuad(pRenderer, pTarget, 1);
        return;
    }

    IDirect3DDevice9* dev = GetD3D9Device();
    uint32_t w = 0, h = 0;
    GetActiveResolution(w, h);
    if (!dev || w == 0 || h == 0) {
        drawQuad(pRenderer, pTarget, 1);
        return;
    }

    D3DVIEWPORT9 origVp{};
    if (FAILED(dev->GetViewport(&origVp))) {
        drawQuad(pRenderer, pTarget, 1);
        return;
    }

    D3DVIEWPORT9 fmvVp = origVp;
    const float screenAspect = static_cast<float>(w) / static_cast<float>(h);

    if (screenAspect > kAspect16_9 + 0.01f) {
        DWORD vpW = static_cast<DWORD>(static_cast<float>(h) * kAspect16_9 + 0.5f);
        fmvVp.X = (w > vpW) ? (w - vpW) / 2 : 0;
        fmvVp.Y = 0;
        fmvVp.Width = vpW;
        fmvVp.Height = h;
    } else if (screenAspect < kAspect16_9 - 0.01f) {
        DWORD vpH = static_cast<DWORD>(static_cast<float>(w) / kAspect16_9 + 0.5f);
        fmvVp.X = 0;
        fmvVp.Y = (h > vpH) ? (h - vpH) / 2 : 0;
        fmvVp.Width = w;
        fmvVp.Height = vpH;
    }

    dev->SetViewport(&fmvVp);
    drawQuad(pRenderer, pTarget, 1);
    dev->SetViewport(&origVp);
}

__declspec(naked) void Hook_DrawFMVTail() {
    __asm {
        push ebx
        push esi
        call DrawFMV_Impl
        add esp, 8
        pop esi
        pop ebx
        ret
    }
}

// ============================================================================
// Initialization, build detection, and config loading
// ============================================================================

const BuildProfile* DetectBuild(const char* exePath) {
    std::string md5;
    if (ComputeFileMD5(exePath, md5)) {
        if (md5 == "4F5448C4E000A73427257FC0A01A11FE") return &kProfileRegular;
        if (md5 == "CE98CC33471AAC99BD955E8B8103AA1C" ||
            md5 == "29AA14B18134487DD38AD09F8ECF8255") return &kProfilePorsche;
    }

    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE) {
            if (nt->FileHeader.TimeDateStamp == kProfileRegular.peTimeStamp) return &kProfileRegular;
            if (nt->FileHeader.TimeDateStamp == kProfilePorsche.peTimeStamp) return &kProfilePorsche;
        }
    }
    return nullptr;
}

void LoadConfig(HMODULE hMod) {
    char modPath[MAX_PATH]{};
    GetModuleFileNameA(hMod, modPath, MAX_PATH);
    std::string basePath(modPath);

    size_t dot = basePath.find_last_of('.');
    std::string iniPath = (dot != std::string::npos) ? (basePath.substr(0, dot) + ".ini") : (basePath + ".ini");

    if (GetFileAttributesA(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        size_t slash = basePath.find_last_of("\\/");
        std::string dir = (slash != std::string::npos) ? basePath.substr(0, slash + 1) : "";
        std::string fallback = dir + "NFSProStreet.GenericFix.ini";
        if (GetFileAttributesA(fallback.c_str()) != INVALID_FILE_ATTRIBUTES) {
            iniPath = fallback;
        }
    }

    ParseConfigFile(iniPath);
}

void ApplyPatches(HMODULE hMod) {
    LoadConfig(hMod);

    char exePath[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    g_Prof = DetectBuild(exePath);
    if (!g_Prof) return;

    const bool isWindowed = (g_Cfg.WindowedMode == 1 || g_Cfg.WindowedMode == 2);

    if (g_Cfg.ResDetect) {
        const uint8_t expected[4] = { 0x33, 0xC0, 0x39, 0x88 };
        const uint8_t patch[2]    = { 0xEB, 0x1D };
        if (CheckBytes(g_Prof->resWhitelistJmp, expected, sizeof(expected))) {
            WriteMem(g_Prof->resWhitelistJmp, patch, sizeof(patch));
        }
    }

    if (isWindowed) {
        const uint8_t expWinInit[6] = { 0x83, 0xEC, 0x48, 0x53, 0x55, 0x56 };
        if (CheckBytes(g_Prof->fnWinInit, expWinInit, sizeof(expWinInit))) {
            g_WinInitRetAddr = g_Prof->fnWinInit + 6;
            WriteJmp(g_Prof->fnWinInit, reinterpret_cast<uintptr_t>(&Hook_WinInit), 6);
        }

        g_OrigSetResolution = reinterpret_cast<SetResolutionFn>(
            HookRelCall(g_Prof->callSetResolution, reinterpret_cast<uintptr_t>(&Hook_SetResolution)));

        g_OrigCreateWindowExA = *reinterpret_cast<CreateWindowExAFn*>(g_Prof->iatCreateWindowExA);
        WriteU32(g_Prof->iatCreateWindowExA,
                 static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&Hook_CreateWindowExA)));

        g_OrigDirect3DCreate9 = *reinterpret_cast<Direct3DCreate9Fn*>(g_Prof->iatDirect3DCreate9);
        WriteU32(g_Prof->iatDirect3DCreate9,
                 static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&Hook_Direct3DCreate9)));

        if (g_Cfg.WindowedMode == 1) {
            const uint8_t expMouseY[3] = { 0x83, 0xE1, 0x18 };
            const uint8_t fixMouseY[3] = { 0x83, 0xE1, 0x00 };
            if (CheckBytes(g_Prof->mouseWinOffset, expMouseY, sizeof(expMouseY))) {
                WriteMem(g_Prof->mouseWinOffset, fixMouseY, sizeof(fixMouseY));
            }
        }
    }

    if (isWindowed || g_Cfg.FixAspectRatio) {
        const uint8_t expFillPP[5] = { 0x83, 0xEC, 0x1C, 0x53, 0x55 };
        g_OrigFillPP = reinterpret_cast<FillPresentParamsFn>(
            InstallDetour5(g_Prof->fnFillPresentParams,
                           reinterpret_cast<uintptr_t>(&Hook_FillPresentParams),
                           expFillPP));

        WriteJmp(g_Prof->fnGetAspectRatio, reinterpret_cast<uintptr_t>(&Hook_GetAspectRatio), 5);
    }

    if (g_Cfg.FixAspectRatio) {
        // 1. Decode IsWidescreen() BEFORE patching drawFmvTail, and force it to return 1
        //    so FEng keeps its unified widescreen layout across 16:9, 4:3, and ultrawide (no cropping on 16:9 -> 4:3).
        uintptr_t fnIsWidescreen = DecodeRelCallTarget(g_Prof->drawFmvTail);
        if (fnIsWidescreen && DecodeRelCallTarget(fnIsWidescreen) == g_Prof->fnGetAspectRatio) {
            const uint8_t retTrue[6] = { 0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3 }; // mov eax, 1; ret
            WriteMem(fnIsWidescreen, retTrue, sizeof(retTrue));
        }

        // 2. Keep original 1.2266666889 HUD divisor (exact native 16:9 HUD/menu placement!),
        //    and redirect the GetAspectRatio call inside HUD_Aspect_Func to Hook_GetHudAspectRatio()
        //    so 4:3 uses 0.69 (no cropping) while 21:9+ scales smoothly.
        uintptr_t hudCallAspect = g_Prof->hudDivBasePtr - 7;
        if (DecodeRelCallTarget(hudCallAspect) == g_Prof->fnGetAspectRatio) {
            HookRelCall(hudCallAspect, reinterpret_cast<uintptr_t>(&Hook_GetHudAspectRatio));
        }

        // 3. Synchronize mouse X coordinates with Hook_GetHudAspectRatio()
        WriteU32(g_Prof->mouseWideMulPtr, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_MouseWideSpanX)));
        WriteU32(g_Prof->mouseWideSubPtr, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_MouseWideOffX)));

        // 4. Hor+ FOV for main 3D gameplay cameras on non-16:9 widescreen (untouched on 16:9, 4:3, and FEng/Menu)
        const uint8_t expProj[7] = { 0x0F, 0xB7, 0xCB, 0x89, 0x4C, 0x24, 0x28 };
        if (CheckBytes(g_Prof->setProjectionHook, expProj, sizeof(expProj))) {
            g_SetProjRetAddr = g_Prof->setProjectionHook + 7;
            WriteJmp(g_Prof->setProjectionHook, reinterpret_cast<uintptr_t>(&Hook_SetProjection), 7);
        }

        // 5. FMVWidescreenMode (1 = fullscreen, 0 = centered 16:9 viewport)
        const uint8_t expFmvCall = 0xE8;
        if (CheckBytes(g_Prof->drawFmvTail, &expFmvCall, 1)) {
            WriteJmp(g_Prof->drawFmvTail, reinterpret_cast<uintptr_t>(&Hook_DrawFMVTail), 5);
        }
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        ApplyPatches(hModule);
    }
    return TRUE;
}
