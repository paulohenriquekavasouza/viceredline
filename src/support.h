// The support banner shared by paulohenriquekavasouza's ViceHook mods. Every mod that carries this file registers its
// name in one named memory block of the game process; about 25 seconds after loading, the first of them to take the
// "shown" flag draws a single banner naming all of the registered mods, once per game session. The block's name and layout
// are fixed (v1) so mods built at different times agree; the mapping handle is never closed, so a plugin reload does not
// show the banner again.
#pragma once
#include <windows.h>
#include <cstring>
#include "main.h"

namespace support {

const ULONGLONG kAfter = 25000, kFor = 7000, kFade = 400;  // ms
const int kMax = 16;
const char kLine2[] = "Support me on https://ko-fi.com/phkisnice";

struct Entry { char name[24]; char version[16]; };
struct Shared {
    volatile LONG shown;
    volatile LONG count;
    Entry mods[kMax];
    LONG reserved[32];
};

inline Shared* g_shared = nullptr;
inline ULONGLONG g_joinedAt = 0, g_shownAt = 0;
inline char g_line1[512] = "";
inline float g_width = 0.2f;

inline void join(const char* name, const char* version) {
    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared), "Local\\phk-mods-v1");
    if (!map) return;
    g_shared = static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!g_shared) return;
    g_joinedAt = GetTickCount64();
    const LONG known = g_shared->count < kMax ? g_shared->count : kMax;
    for (LONG i = 0; i < known; ++i)
        if (strcmp(g_shared->mods[i].name, name) == 0) {  // loaded again by a plugin reload: the same place
            strncpy_s(g_shared->mods[i].version, version, _TRUNCATE);
            return;
        }
    const LONG slot = InterlockedIncrement(&g_shared->count) - 1;
    if (slot >= kMax) return;
    strncpy_s(g_shared->mods[slot].version, version, _TRUNCATE);
    strncpy_s(g_shared->mods[slot].name, name, _TRUNCATE);  // the name last: an empty name is skipped
}

inline void begin() {
    const LONG n = g_shared->count < kMax ? g_shared->count : kMax;
    size_t at = 0;
    for (LONG i = 0; i < n; ++i) {
        const Entry& e = g_shared->mods[i];
        if (!e.name[0]) continue;
        const int w = _snprintf_s(g_line1 + at, sizeof g_line1 - at, _TRUNCATE, "%s%s %s", at ? ", " : "", e.name, e.version);
        if (w > 0) at += size_t(w);
    }
    _snprintf_s(g_line1 + at, sizeof g_line1 - at, _TRUNCATE, " loaded");
    float aspect = 16.f / 9;
    RECT r;
    const HWND overlay = FindWindowW(L"ViceHookOverlay", nullptr);
    if (overlay && GetClientRect(overlay, &r) && r.bottom > 0) aspect = float(r.right) / float(r.bottom);
    const float one = 0.55f * 0.018f * float(strlen(g_line1)), two = 0.55f * 0.0135f * float(strlen(kLine2));
    g_width = 0.03f + ((one > two ? one : two) / aspect);
    if (g_width > 0.95f) g_width = 0.95f;
}

inline void draw(ULONGLONG t) {
    const ULONGLONG edge = t < kFade ? t : kFor - t < kFade ? kFor - t : kFade;
    const float k = float(edge) / float(kFade);
    const auto tint = [k](uint32_t rgb, uint32_t alpha) { return rgb << 8 | uint32_t(alpha * k); };
    const float h = 0.058f, x = 0.5f - g_width / 2, y = 0.03f + 0.012f * k;  // slides down as it appears
    drawRect(x, y, g_width, h, tint(0x12101C, 232));
    drawRect(x, y, g_width, 0.003f, tint(0xFF4FA3, 255));
    drawText(g_line1, 0.5f, y + 0.012f, 0.018f, tint(0xFFFFFF, 255), 1);
    drawText(kLine2, 0.5f, y + 0.035f, 0.0135f, tint(0x8FE3FF, 255), 1);
}

// Every frame, from the script loop; true while the banner is on screen.
inline bool tick() {
    if (!g_shared) return false;
    const ULONGLONG now = GetTickCount64();
    if (!g_shownAt) {
        if (now - g_joinedAt < kAfter) return false;
        if (InterlockedCompareExchange(&g_shared->shown, 1, 0) != 0) { g_shared = nullptr; return false; }  // another mod shows it
        begin();
        g_shownAt = now;
    }
    const ULONGLONG t = now - g_shownAt;
    if (t >= kFor) { g_shared = nullptr; return false; }
    draw(t);
    return true;
}

}  // namespace support
