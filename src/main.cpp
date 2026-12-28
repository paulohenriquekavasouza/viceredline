// ViceRedline - automatic lock-on for armed vehicles in GTA VI: the vehicle nearest the middle of the screen is handed to
// the game as its lock-on target, so its own reticle locks it and its own weapons home in on it.
// First prototype, with diagnostics on: what the game's vehicle weapons fire isn't known yet. Natives only.
#include <windows.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <algorithm>
#include <string>
#include <vector>
#include "main.h"
#include "support.h"
#include "natives.h"

namespace {

#define VERSION "1.0.4-alpha"
const float kRange = 1000.f;      // m
const float kEnter = 0.55f;       // a vehicle is picked only inside this share of the screen around the middle (0 middle .. 1 edge)
const float kLeave = 0.70f;       // and the lock is let go at once past this one (the gap keeps the border from flickering)
// Which vehicle wins: the nearest to where you look, measured in how big the vehicle looks (one that covers the crosshair
// beats a far one beside it), plus kNearWeight x distance / kRange so the nearer one wins a tie.
const float kBodyRadius = 2.5f;   // m: how big a vehicle looks
const float kMinSize = 0.04f;     // half-screen-heights: no vehicle looks smaller than this
const float kNearWeight = 5.f;     // score per kRange of distance: a near vehicle beats a far one a bit more centred (was 0.25)
const float kAspect = 16.f / 9.f; // ponytail: assumed; read the window's size if ultrawide matters
const ULONGLONG kScanEvery = 200;  // ms
// Driving the Police APC (3E44C05A19E2EBBD) or the Ridgway: ground vehicles and boats are picked only this near (aircraft
// up to kAirRange), and a lock is let go past kApcLeave, so it does not flicker at the edge.
const uint64_t kApcModel = 0x3E44C05A19E2EBBDull;
const uint64_t kRidgwayModel = 0x4F0A932DE35A0E73ull;  // same short range as the APC
const uint64_t kLazerModel = 0x6C0088BE0B1440A1ull;
const float kApcRange = 250.f;    // m
const float kApcLeave = 300.f;    // m
const float kAirRange = 8000.f;  // m: both against aircraft, as anti-air vehicles (a missile was seen flying 10 km)
// The only vehicles the mod locks from. The game shows its reticle for any vehicle weapon once it has a target, so without
// this the Pumper's (firetruk2) water cannon locked too.
// The APC has other weapons too: there everything is for its missile turret alone.
const uint32_t kApcMissiles = 0x153CA05Fu;
bool locksFrom(uint64_t model, uint32_t weapon) {
    return model == kApcModel ? weapon == kApcMissiles : model == kLazerModel || model == kRidgwayModel;
}
// Smarter turret vehicles (APC, Ridgway): a vehicle driving at you is a threat and ranks up to kApproachBonus better (full
// bonus at kApproachFull m/s of closing speed), and a lock within kHoldNear m stays until it is past kLeaveNear of the screen (the
// turret swings fast up close, so the normal kLeave dropped near locks that were still in front of you).
const float kApproachBonus = 0.3f, kApproachFull = 20.f;
const float kHoldNear = 60.f, kLeaveNear = 0.85f;

void log(const char* f, ...) {
    char line[320] = "[ViceRedline] ";
    va_list args;
    va_start(args, f);
    const size_t n = std::strlen(line);
    std::vsnprintf(line + n, sizeof line - n, f, args);
    va_end(args);
    logLine(line);
}

// Development mode: diagnostics in the log, the test keys and hot reload. On when a file named phk.dev is in this plugin's
// folder; read once, at load.
HMODULE g_self = nullptr;
bool g_dev = false;
bool devFileHere() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash || slash + 1 - path + 8 > MAX_PATH) return false;
    wcscpy_s(slash + 1, path + MAX_PATH - slash - 1, L"phk.dev");
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}
#define dlog(...) do { if (g_dev) log(__VA_ARGS__); } while (0)

bool gameHasFocus() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

uint64_t modelOf(const Entity& e) { return vh::invoke<uint64_t>(0x6DEF2C9A2589560Cull, e); }  // GET_ENTITY_MODEL, 64-bit

float dist(const Vector3& a, const Vector3& b) {
    const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return std::sqrt(x * x + y * y + z * z);
}

// The game's own "what is around this ped" list is a managed array: count at +16, entities from +40, 16 bytes each.
bool readable(uint64_t p, size_t n) {
    MEMORY_BASIC_INFORMATION mi;
    if (p < 0x10000 || p + n < p) return false;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof mi) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & 0xEE))
            return false;
    return true;
}

template <class Fill> std::vector<Entity> managedList(Fill fill) {
    alignas(16) uint64_t buf[8] = {};
    fill(reinterpret_cast<Any>(buf));
    std::vector<Entity> out;
    if (!readable(buf[0], 0x30)) return out;
    const uint64_t* q = reinterpret_cast<const uint64_t*>(buf[0]);
    const uint64_t count = q[2];
    if (count == 0 || count > 512 || !readable(buf[0] + 0x28, size_t(count) * 16)) return out;
    for (uint64_t i = 0; i < count; ++i) {
        Entity e;
        e.a = q[5 + i * 2];
        e.b = q[6 + i * 2];
        if (ENTITY::DOES_ENTITY_EXIST(e)) out.push_back(e);
    }
    return out;
}

bool has(const std::vector<Entity>& list, const Entity& e) {
    for (const Entity& o : list)
        if (o.a == e.a && o.b == e.b) return true;
    return false;
}

// Your list is short, so the lists of the people around are added to it.
std::vector<Entity> vehiclesAround(const Ped& me, const Vehicle& mine) {
    std::vector<Entity> out;
    const auto addFrom = [&](const Entity& ped) {
        for (const Entity& v : managedList([&](Any b) { PED::GET_PED_NEARBY_VEHICLES(ped, b); }))
            if (!(v.a == mine.a && v.b == mine.b) && !has(out, v) && ENTITY::IS_ENTITY_A_VEHICLE(v)) out.push_back(v);
    };
    addFrom(me);
    for (const Entity& p : managedList([&](Any b) { PED::GET_PED_NEARBY_PEDS(me, b, -1); })) addFrom(p);
    return out;
}

// What is in front of the camera, by line probes around its aim (the middle and two rings, about 1.5 and 3.5 degrees
// out): the nearby lists come back empty in the air, these see aircraft too. A ped hit counts as its vehicle.
std::vector<Entity> vehiclesAhead(const Vehicle& mine) {
    std::vector<Entity> out;
    const Vector3 from = CAM::GET_GAMEPLAY_CAM_COORD(), rot = CAM::GET_GAMEPLAY_CAM_ROT(2);
    const float d2r = 0.0174533f;
    for (int i = 0; i < 17; ++i) {
        const float ring = i == 0 ? 0.f : (i <= 8 ? 1.5f : 3.5f), a = float(i % 8) * 0.785398f;
        const float pitch = (rot.x + ring * std::sin(a)) * d2r, yaw = (rot.z + ring * std::cos(a)) * d2r;
        const Vector3 dir = {-std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), std::sin(pitch)};
        const Vector3 to = {from.x + dir.x * kRange, from.y + dir.y * kRange, from.z + dir.z * kRange};
        const int h = SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(from, to, -1, mine, 7);
        alignas(16) uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, ent[2] = {};
        const uint32_t st = vh::invoke<uint32_t>(0xAEF704E212175383ull, h, hit, end, normal, ent, FALSE);  // GET_SHAPE_TEST_RESULT
        if (st != 2 || !(hit[0] & 0xFF)) continue;
        Entity e;
        e.a = ent[0]; e.b = ent[1];
        if (!ENTITY::DOES_ENTITY_EXIST(e)) continue;
        if (ENTITY::IS_ENTITY_A_PED(e)) e = PED::GET_VEHICLE_PED_IS_USING(e, FALSE);
        if (ENTITY::DOES_ENTITY_EXIST(e) && ENTITY::IS_ENTITY_A_VEHICLE(e) && !(e.a == mine.a && e.b == mine.b) && !has(out, e))
            out.push_back(e);
    }
    return out;
}

bool project(const Vector3& at, float& sx, float& sy) {
    alignas(16) float x[4] = {}, y[4] = {};
    if (!GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(at, reinterpret_cast<Any>(x), reinterpret_cast<Any>(y))) return false;
    sx = x[0]; sy = y[0];
    return sx >= 0.f && sx <= 1.f && sy >= 0.f && sy <= 1.f;
}

// Where a point is on the screen: cheb 0 middle .. 1 the screen's edge (the larger of its two axes), off its distance from
// the middle in half-screen-heights. false: beyond range, behind you or off screen.
struct Spot { float cheb, off; };
bool spotOf(const Vector3& at, const Vector3& me, Spot& s, float range) {
    float sx, sy;
    if (dist(at, me) > range || !project(at, sx, sy)) return false;
    const float dx = (sx - 0.5f) * 2.f, dy = (sy - 0.5f) * 2.f;
    s.cheb = (std::max)(std::fabs(dx), std::fabs(dy));
    s.off = std::sqrt(dx * dx * kAspect * kAspect + dy * dy);
    return true;
}

// What the mod locks: numpad + goes through the three, in a vehicle that locks. Ground takes boats too.
enum Mode { kHybrid, kAir, kGround, kModes };
int g_mode = kHybrid;
volatile bool g_modeKey = false;
void onKey(DWORD key, WORD, BYTE, BOOL, BOOL, BOOL wasDown, BOOL up) {
    if (key == VK_ADD && !up && !wasDown) g_modeKey = true;
}
bool modeTakes(bool isAircraft) { return g_mode == kHybrid || (g_mode == kAir) == isAircraft; }

// The pause stops this script at once and ViceHook keeps the last frame it drew, text and all. The game script ViceHook runs this
// in has a mark that says whether the pause stops it (the one SET_THIS_SCRIPT_CAN_BE_PAUSED writes). It is off while text is up:
// one more frame then runs in the pause, draws nothing and puts the mark back. Read in the executable, build 1794606036 only.
namespace pause {
bool text = false;     // text was drawn in the last frame
uintptr_t held = 0;    // the game script whose mark is off, 0: none
uintptr_t base() {
    static const uintptr_t b = getGameVersion() == 1794606036u ? reinterpret_cast<uintptr_t>(getGameBase()) : 0;
    return b;
}
// The game's own question, with its three reasons to be paused.
bool on() {
    const uintptr_t b = base();
    return b && (*reinterpret_cast<volatile uint8_t*>(b + 0xABBE2E0) || *reinterpret_cast<volatile uint8_t*>(b + 0x7446278) ||
                 *reinterpret_cast<volatile uint8_t*>(b + 0xABBE2E1));
}
void release() {
    if (!held) return;
    __try {  // it may have ended since: only if the game still lists it
        const auto list = *reinterpret_cast<uintptr_t**>(base() + 0x9DF7858);
        for (int i = 0, n = *reinterpret_cast<uint16_t*>(base() + 0x9DF7860); list && i < n; ++i)
            if (list[i] == held) { *reinterpret_cast<uint8_t*>(held + 0x39E) = 1; break; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    held = 0;
}
void hold() {
    if (!base()) return;
    __try {
        const uintptr_t running = *reinterpret_cast<uintptr_t*>(*reinterpret_cast<uintptr_t*>(__readgsqword(0x58)) + 0x1478);
        const uintptr_t script = running ? *reinterpret_cast<uintptr_t*>(running + 8) : 0;
        if (script == held) return;
        release();
        // the game's own check that it is a script of its usual kind
        if (!script || *reinterpret_cast<uintptr_t*>(*reinterpret_cast<uintptr_t*>(script) + 0x58) != base() + 0x4870) return;
        uint8_t& stops = *reinterpret_cast<uint8_t*>(script + 0x39E);
        if (stops != 1) return;  // the pause doesn't stop it anyway
        stops = 0;
        held = script;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
}  // namespace pause

// Whether text may be drawn. Asked once a frame.
bool drawAllowed(ULONGLONG now) {
    static ULONGLONG lastFrame = 0, resume = 0, lastAdvance = 0;
    static int clock = 0;
    static bool paused = false;
    if (lastFrame && now - lastFrame > 700) {
        dlog("pause: back after %.1f s without a frame, text %s", (now - lastFrame) / 1000.0, pause::text ? "LEFT ON SCREEN" : "not on screen");
        resume = now + 65;
    }
    const int gameTime = MISC::GET_GAME_TIMER();
    if ((pause::on() && gameTime == clock) != paused) {
        paused = !paused;
        dlog("pause: %s, text was %s, %llu ms since the last frame", paused ? "on" : "off", pause::text ? "up, now cleared" : "not up", now - lastFrame);
    }
    if (paused) resume = now + 65;
    if (gameTime != clock) lastAdvance = now;
    clock = gameTime;
    lastFrame = now;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    const Hash kPause = 0xD82E0BD2, kPauseAlternate = 0x4A903C11, kMap = 0xE31C6A41;  // INPUT_FRONTEND_PAUSE(_ALTERNATE), INPUT_MAP
    if (pid != GetCurrentProcessId() || (GetAsyncKeyState(VK_ESCAPE) & 0x8000) || PAD::IS_CONTROL_PRESSED(0, kPause) ||
        PAD::IS_CONTROL_PRESSED(0, kPauseAlternate) || PAD::IS_CONTROL_PRESSED(0, kMap))
        resume = now + 500;
    const bool may = now >= resume && now - lastAdvance < 120 && !CAM::IS_SCREEN_FADED_OUT();
    if (!may || !pause::text) pause::release();
    pause::text = false;
    return may;
}

// Under the reticle, for a locked aircraft: how far it is, how fast it goes, from its position every quarter of a second, and the
// seconds until your missile gets there (hit < 0: none on its way). now leaves out the time spent paused.
void readout(uintptr_t target, const Vector3& pos, float d, float hit, bool draw, ULONGLONG now) {
    static uintptr_t was = 0;
    static Vector3 from{};
    static ULONGLONG since = 0;
    static float kmh = -1.f;
    if (target != was) { was = target; from = pos; since = now; kmh = -1.f; }
    else if (now - since >= 250) {
        const float v = dist(pos, from) * 3600.f / float(now - since);
        kmh = kmh < 0.f ? v : kmh + (v - kmh) * 0.5f;
        from = pos; since = now;
    }
    float x, y;
    if (!draw || !project(pos, x, y)) return;
    char text[64];
    int n = snprintf(text, sizeof text, "%.0f m", d);
    if (kmh >= 0.f) n += snprintf(text + n, sizeof text - n, "  |  %.0f km/h", kmh);
    if (hit >= 0.f) snprintf(text + n, sizeof text - n, "  |  %.0f s", std::ceil(hit));
    y += 0.021f;  // just clear of the reticle
    drawText(text, x + 0.0008f, y + 0.0014f, 0.015f, 0x000000C0, 1);
    drawText(text, x, y, 0.015f, 0xFFFFFFF0, 1);
    pause::text = true;
    pause::hold();
}

// The weapon of the vehicle you're in, 0 when the game says you hold none.
uint32_t vehicleWeapon(const Ped& me) {
    alignas(16) uint64_t out[4] = {};
    if (!WEAPON::GET_CURRENT_PED_VEHICLE_WEAPON(me, reinterpret_cast<Any>(out))) return 0;
    return uint32_t(out[0]);
}

// The game's own lock-on, as read in the executable (build 1794606036 only; nothing is touched on another build).
// The player's targeting object keeps the candidate in a reference at +0xF68 (pointer at +0xF70); when that holds a
// valid vehicle, the game locks it (+0xF80) and its reticle goes to it. The candidate is set here through the game's
// own reference assignment, never by writing the pointer.
namespace game {
uintptr_t base = 0;
using PedOfPlayer = uintptr_t (*)(int);
using PlayerInfo = uintptr_t (*)(uint32_t);
using EntityOf = uintptr_t (*)(const Entity*);
using AssignRef = void (*)(uintptr_t slot, uintptr_t entity);

bool ready() {
    if (!base && getGameVersion() == 1794606036u) base = reinterpret_cast<uintptr_t>(getGameBase());
    return base != 0;
}
template <class T> T at(uintptr_t rva) { return reinterpret_cast<T>(base + rva); }
template <class T> T read(uintptr_t p) { return readable(p, sizeof(T)) ? *reinterpret_cast<const T*>(p) : T{}; }

// The player info record: +0x10B0 targeting object, +0x10D0 targeting settings.
uintptr_t info() {
    const uintptr_t ped = at<PedOfPlayer>(0x4B0330)(0);
    if (!readable(ped + 0x9C, 4)) return 0;
    const uintptr_t p = at<PlayerInfo>(0x4DA6540)(read<uint32_t>(ped + 0x9C));
    return readable(p + 0x10B0, 0x28) ? p : 0;
}
uintptr_t targeting() {
    const uintptr_t p = info();
    const uintptr_t t = p ? read<uintptr_t>(p + 0x10B0) : 0;
    return readable(t + 0xF68, 0x748) ? t : 0;
}
// The aim input state (+0xCB2): in a vehicle (targeting mode 6) the game only searches and locks while bit 6 or 7 is
// set, which its input update sets from the aim control. Rebuilt from input every frame.
uintptr_t aimInput() {
    const uintptr_t p = info();
    const uintptr_t a = p ? read<uintptr_t>(p + 0x10A8) : 0;
    return readable(a + 0xCB0, 4) ? a : 0;
}
uintptr_t pointerOf(const Entity& e) { return ENTITY::DOES_ENTITY_EXIST(e) ? at<EntityOf>(0x350170)(&e) : 0; }

struct Patch { uintptr_t rva; uint8_t off[8], on[8]; };

void store(const Patch& p, bool on) {
    uint8_t* at_ = at<uint8_t*>(p.rva);
    DWORD old;
    if (!VirtualProtect(at_, 8, PAGE_EXECUTE_READWRITE, &old)) return;
    LONG64 v;
    memcpy(&v, on ? p.on : p.off, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(at_), v);
    VirtualProtect(at_, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at_, 8);
}

// The camera turning to the lock: 0x142C2FA90 (look-at update, called by 0x14048B700) looks at the locked entity
// whenever the handle at [[info+0x10C8]+0xFC0] is valid; else at your aim target or straight ahead. Its "handle
// valid?" test (je at 0x142C2FB5B) becomes an unconditional jmp while the mod has a target, so it never looks at the
// lock. One atomic 8-byte store (aligned), checked byte for byte first.
const Patch kCamera = {0x2C2FB58, {0x02, 0x84, 0xC0, 0x74, 0x3E, 0x44, 0x89, 0xF0},
                                  {0x02, 0x84, 0xC0, 0xEB, 0x3E, 0x44, 0x89, 0xF0}};
bool cameraHeld = false, cameraBroken = false;

void holdCamera(bool on) {
    if (on == cameraHeld || cameraBroken || !ready()) return;
    if (memcmp(at<uint8_t*>(kCamera.rva), cameraHeld ? kCamera.on : kCamera.off, 8)) {
        cameraBroken = true;
        log("camera: code not as expected, left alone");
        return;
    }
    store(kCamera, on);
    cameraHeld = on;
}

// The game letting go of our lock (APC turrets): each frame 0x1407C7BB0 asks 0x1407C7DD0 whether the lock still suits
// the targeting mode (5 / 7), and when it says no (mov byte [r9], 1 at 0x1407C7E3D) 0x14012AA80 clears the target
// (0x1407C89B0), so the reticle sat at state 3. That store becomes a nop while the mod holds a handle.
const Patch kKeep = {0x7C7E38, {0xE9, 0xB3, 0x3D, 0xD6, 0x02, 0xC6, 0x06, 0x01},
                                {0xE9, 0xB3, 0x3D, 0xD6, 0x02, 0x0F, 0x1F, 0x00}};

// The game's own clear of the target (0x1407C89B0, 25 callers) zeroes the handle and the aim state at 0x1407C8A28 (mov rcx, rbx /
// call 0x144FDB460), so the reticle was rebuilt every tick and sat at state 3. While the mod holds a handle that spot jumps to the
// function's own epilogue (0x1407C8B9A) and the handle stays.
const Patch kClear = {0x7C8A28, {0x48, 0x89, 0xD9, 0xE8, 0x30, 0x2A, 0x81, 0x04},
                                {0xE9, 0x6D, 0x01, 0x00, 0x00, 0x0F, 0x1F, 0x00}};

// The lock's timer ([[info+0x10B8]+0xE1C], white / yellow / red) is zeroed in two places even with a good handle, and the reticle
// stayed white in long locks (27 and 28/12/2026). 0x140D77734: whenever bit 0x20 of [obj+0x16BC] is set, which the game's own target
// search does. 0x140955524: when the weapon wants you aiming and you are not. Both jumps go while the mod holds a handle, and the mod
// zeroes the timer itself when its target changes.
const Patch kTimerSearch = {0xD77708, {0x00, 0x00, 0xA8, 0x20, 0x75, 0x26, 0xA8, 0x10},
                                      {0x00, 0x00, 0xA8, 0x20, 0x66, 0x90, 0xA8, 0x10}};
const Patch kTimerAim = {0x9556B8, {0x0F, 0x85, 0x51, 0xFE, 0xFF, 0xFF, 0xC5, 0xFA},
                                   {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00, 0xC5, 0xFA}};

void holdKeep(bool on) {
    static struct { const Patch& p; bool held, broken; } all[] = {{kKeep}, {kClear}, {kTimerSearch}, {kTimerAim}};
    if (!ready()) return;
    for (auto& h : all) {
        if (on == h.held || h.broken) continue;
        if (memcmp(at<uint8_t*>(h.p.rva), h.held ? h.p.on : h.p.off, 8)) {
            h.broken = true;
            log("keep lock: code at %llX not as expected, left alone", static_cast<unsigned long long>(h.p.rva));
            continue;
        }
        store(h.p, on);
        h.held = on;
    }
}

// The game's vehicle pool (static analysis): the entity pool table at 0x14ABBE7C0 holds pools by kind, vehicles at 2
// (bits 17-21 of every vehicle handle seen). A pool: +0 storage, +8 slot size, +0xC capacity (700 seen), +0x10 in use,
// +0x28 per-slot flags (dwords), +0x30 "alive" mask; a slot is alive when (flags & mask) == mask. Slots are 0x100
// bytes, so the position is not inline at a known place: it is looked for once in your own car's slot, either right
// there or one pointer away (posPtr), as three floats within 1 m of its coordinates. Calibrated once; retried every
// 2 s while it fails. The walk itself reads raw memory under SEH, no page queries.
struct Pool { uintptr_t store = 0, flags = 0; uint32_t size = 0, mask = 0, cap = 0; };
Pool vehicles;
bool poolOk = false;
int posPtr = -1, posOff = -1;  // posPtr < 0: the position is in the slot at posOff

bool alive(uintptr_t ptr) {
    const Pool& v = vehicles;
    if (!poolOk || ptr < v.store || (ptr - v.store) % v.size) return false;
    const uintptr_t i = (ptr - v.store) / v.size;
    return i < v.cap && (*reinterpret_cast<const uint32_t*>(v.flags + i * 4) & v.mask) == v.mask;
}
// The vehicle's position; false if its memory can't be read.
bool posOf(uintptr_t ptr, Vector3& r) {
    __try {
        const uintptr_t p = posPtr < 0 ? ptr : *reinterpret_cast<const uintptr_t*>(ptr + posPtr);
        if (p < 0x10000) return false;
        const float* f = reinterpret_cast<const float*>(p + posOff);
        r.x = f[0]; r.y = f[1]; r.z = f[2];
        return std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.z);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
bool nearTo(uintptr_t p, const Vector3& at, float within) {
    const float* f = reinterpret_cast<const float*>(p);
    Vector3 v{};
    v.x = f[0]; v.y = f[1]; v.z = f[2];
    return dist(v, at) < within;
}

struct Known { uintptr_t ptr; Vector3 at; };

// The first place (in the slot, or one pointer away) holding your car's position that also holds the position of the
// other vehicles given, so your ped's position (you sit in the car) is not taken for it.
void checkPool(uintptr_t own, const Vector3& ownAt, const std::vector<Known>& others) {
    static ULONGLONG tried = 0;
    if (poolOk || GetTickCount64() - tried < 2000) return;
    tried = GetTickCount64();
    const uintptr_t hdr = read<uintptr_t>(base + 0xABBE7C0 + 2 * 8);
    if (!readable(hdr, 0x40)) { log("vehicle pool: no header"); return; }
    Pool v;
    v.store = read<uintptr_t>(hdr);
    v.size = read<uint32_t>(hdr + 8);
    v.cap = read<uint32_t>(hdr + 0xC);
    v.flags = read<uintptr_t>(hdr + 0x28);
    v.mask = read<uint32_t>(hdr + 0x30);
    // Only the flags must all be readable; slots not in use may not be committed, so slots are read under SEH.
    if (v.cap < 16 || v.cap > 0x20000 || v.size < 0x40 || v.size > 0x10000 || !readable(v.flags, v.cap * 4ull)) {
        log("vehicle pool: header not as expected (storage %llX, slot size %X, capacity %u, flags %s)",
            static_cast<unsigned long long>(v.store), v.size, v.cap, readable(v.flags, v.cap * 4ull) ? "ok" : "unreadable");
        return;
    }
    vehicles = v;
    poolOk = true;  // for alive()
    const bool ownAlive = alive(own);
    int othersIn = 0;
    for (const Known& k : others) othersIn += alive(k.ptr) && readable(k.ptr, v.size);
    poolOk = false;
    if (!ownAlive || !readable(own, v.size)) { log("vehicle pool: your car is not in it (capacity %u, slot size %X)", v.cap, v.size); return; }
    const auto fits = [&](int pp, int o) {
        posPtr = pp; posOff = o;
        for (const Known& k : others) {
            Vector3 at{};
            if (!alive(k.ptr) || !posOf(k.ptr, at) || dist(at, k.at) > 2.f) return false;
        }
        return true;
    };
    poolOk = true;  // for alive() in fits
    bool found = false;
    for (int o = 0; o + 12 <= int(v.size) && !found; o += 4)
        found = nearTo(own + o, ownAt, 1.f) && fits(-1, o);
    for (int pp = 0; pp + 8 <= int(v.size) && !found; pp += 8) {
        const uintptr_t q = *reinterpret_cast<const uintptr_t*>(own + pp);
        if (q < 0x10000 || (q & 7) || !readable(q, 0x400)) continue;
        for (int o = 0; o + 12 <= 0x400 && !found; o += 4)
            found = nearTo(q + o, ownAt, 1.f) && fits(pp, o);
    }
    poolOk = found;
    if (!found) { log("vehicle pool: your car's position not found in its slot (%d other vehicles in the pool)", othersIn); return; }
    log("vehicle pool in use: capacity %u, slot size %X, position at %s+%X, checked against %d other vehicles", v.cap,
        v.size, posPtr < 0 ? "slot" : "pointer", posPtr < 0 ? posOff : (posPtr << 16 | posOff), int(others.size()));
}

// Who is in a vehicle, read from the vehicle itself instead of the game's seat count (which answers 0 for distant
// vehicles). Calibrated once while you sit in a car: every place in its slot, or one pointer away, holding your ped's
// pointer. Diagnostic for now: each place is compared against moving vehicles (surely occupied) and against the game's
// count, and the numbers are logged.
struct DrvSpot { int pp, o; bool wide; };  // pp < 0: in the slot itself
DrvSpot drvSpots[8];
int drvCount = 0;
int drvTried = 0;
struct DrvStat { int yy = 0, yn = 0, ny = 0, nn = 0, movedMiss = 0, movedHit = 0, farYes = 0, farNo = 0; };
DrvStat drvStat[8];

bool pedAt(uintptr_t p, uintptr_t ped) {  // ped: a pointer (8 bytes) or, when it fits in 32 bits, the game handle (4 bytes)
    __try { return ped > 0xFFFFFFFFull ? *reinterpret_cast<const uintptr_t*>(p) == ped : *reinterpret_cast<const uint32_t*>(p) == uint32_t(ped); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
void calibDriver(uintptr_t own, uintptr_t ped) {
    if (drvTried >= 2 || !poolOk || !ped) return;
    ++drvTried;
    for (int o = 0; o + 4 <= int(vehicles.size) && drvCount < 8; o += 4)
        if (pedAt(own + o, ped)) drvSpots[drvCount++] = {-1, o, ped > 0xFFFFFFFFull};
    for (int pp = 0; pp + 8 <= int(vehicles.size) && drvCount < 8; pp += 8) {
        const uintptr_t q = *reinterpret_cast<const uintptr_t*>(own + pp);
        if (q < 0x10000 || (q & 7) || !readable(q, 0x800)) continue;
        for (int o = 0; o + 4 <= 0x800 && drvCount < 8; o += 4)
            if (pedAt(q + o, ped)) drvSpots[drvCount++] = {pp, o, ped > 0xFFFFFFFFull};
    }
    log("driver: %d places hold your ped in your car's slot", drvCount);
    for (int i = 0; i < drvCount; ++i) log("driver: place %d at %s+%X", i, drvSpots[i].pp < 0 ? "slot" : "pointer", drvSpots[i].pp < 0 ? drvSpots[i].o : (drvSpots[i].pp << 16 | drvSpots[i].o));
}
uintptr_t drvValue(uintptr_t ptr, const DrvSpot& s) {
    __try {
        const uintptr_t b = s.pp < 0 ? ptr : *reinterpret_cast<const uintptr_t*>(ptr + s.pp);
        if (b < 0x10000) return 0;
        return s.wide ? *reinterpret_cast<const uintptr_t*>(b + s.o) : *reinterpret_cast<const uint32_t*>(b + s.o);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// moving: surely occupied; gameSays: the game's seat count; far: beyond 150 m.
void sampleDriver(uintptr_t ptr, bool moving, bool gameSays, bool distant) {
    for (int i = 0; i < drvCount; ++i) {
        const uintptr_t v = drvValue(ptr, drvSpots[i]);
        const bool f = drvSpots[i].wide ? v > 0x10000 : (v != 0 && (v & 0x1FFFF) != 0x1FFFF);
        DrvStat& t = drvStat[i];
        if (moving) ++(f ? t.movedHit : t.movedMiss);
        else ++(f ? (gameSays ? t.yy : t.yn) : (gameSays ? t.ny : t.nn));
        if (!moving && !gameSays && distant) ++(f ? t.farYes : t.farNo);  // the game says empty, distant away: the case to fix
    }
}
}  // namespace game

// Offers the mod's pick to the game as its lock-on candidate, and takes it back when there is none.
// The reticle's lock-on (static analysis, 2026-12-17): the HUD's sfLockOn comes from 0x1407C7F20, which shows a lock
// only while the handle at [[playerInfo+0x10C8]+0xFC0] (kind byte at +0x1010) is valid, and picks 0 / 1 / 2 (white,
// yellow, red) from how long it has been valid ([[playerInfo+0x10B8]+0xE1C], counted by 0x140955430) against the
// weapon's lock time. That handle is what the jets' chases fill; the player's targeting object (+0x10B0) is not used
// for it. The mod's vehicle goes there as a handle, made by the game's own 0x140A51600 (pointer -> handle).
uint32_t handleOf(uintptr_t entity) {
    alignas(16) uint8_t desc[0x120] = {};
    *reinterpret_cast<uint32_t*>(desc + 0x60) = 0x1FFFF;  // "none", as the game's descriptors start
    game::at<void (*)(void*, uintptr_t)>(0xA51600)(desc, entity);
    return *reinterpret_cast<uint32_t*>(desc + 0x60);
}

// Whether someone is in the vehicle (a seat, the driver's included): the game's own count behind
// GET_VEHICLE_NUMBER_OF_PASSENGERS, 0x1411F9EB0(seats, include driver, include dead, mode, out), on the seats of the
// vehicle's id (0x144EB3780([vehicle+0x9C]) + 0x40). Comes back 0 for distant vehicles, so moving ones count too.
int seatsNone[2], seatsSome[2], seatsCounted[2];  // [near, distant]: no seat object / seat object / counted someone
bool occFar = false;
float occDist = 1e9f;
bool occupied(uintptr_t vehicle) {
    using Seats = uintptr_t (*)(uint32_t);
    using Count = int (*)(uintptr_t, uint8_t, uint8_t, uint8_t, void*);
    uint32_t id;
    __try { id = *reinterpret_cast<const uint32_t*>(vehicle + 0x9C); } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    const uintptr_t seats = game::at<Seats>(0x4EB3780)(id);
    ++(seats ? seatsSome : seatsNone)[occFar];
    if (!seats) return false;
    // mode 0 walks the seat list, mode 1 asks seat by seat (0x1410EABC0); a Humvee with only its gunner failed mode 0
    const bool any = game::at<Count>(0x11F9EB0)(seats + 0x40, 1, 1, 0, nullptr) > 0 || game::at<Count>(0x11F9EB0)(seats + 0x40, 1, 1, 1, nullptr) > 0;
    if (any) ++seatsCounted[occFar];
    else if (g_dev && occDist < 120.f) {  // diagnostic: a near vehicle called empty; what do its 16 seat handles (seats+0x44) hold?
        static uintptr_t lastV[8] = {};
        static ULONGLONG lastAt[8] = {};
        const ULONGLONG now = GetTickCount64();
        int slot = -1;
        for (int i = 0; i < 8; ++i) if (lastV[i] == vehicle) slot = i;
        if (slot < 0) { slot = 0; for (int i = 1; i < 8; ++i) if (lastAt[i] < lastAt[slot]) slot = i; lastV[slot] = vehicle; lastAt[slot] = 0; }
        if (now - lastAt[slot] > 4000) {
            lastAt[slot] = now;
            char b[200]; int n = 0;
            for (int i = 0; i < 16 && n < 180; ++i) {
                uint32_t h = 0;
                __try { h = *reinterpret_cast<const uint32_t*>(seats + 0x44 + i * 4); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                if (h != 0 && h != 0x1FFFF) n += snprintf(b + n, sizeof b - n, " [%d]=%08X", i, h);
            }
            b[n] = 0;
            log("empty at %.0f m: vehicle %llX, seats %llX, seat handles%s", occDist, static_cast<unsigned long long>(vehicle), static_cast<unsigned long long>(seats), n ? b : " none");
        }
    }
    return any;
}

// The vehicle's type, the byte at +0xFA: 1 plane (what TASK_PLANE_MISSION and TASK_PLANE_TAXI ask for), 5 helicopter
// (TASK_HELI_MISSION), 6 taken along with 5 by IS_HELI_PART_BROKEN. -1: unreadable.
int typeOf(uintptr_t vehicle) {
    __try { return *reinterpret_cast<const uint8_t*>(vehicle + 0xFA); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}
bool aircraft(uintptr_t vehicle) { const int t = typeOf(vehicle); return t == 1 || t == 5 || t == 6; }

// The entity's health as GET_ENTITY_HEALTH reads it: its handler (0x143C09F50 -> 0x145DAB190) resolves the reference
// to the same entity pointer the pool holds, then calls 0x1402BA4E0(entity, float* health, float* max). -1: unreadable.
float healthOf(uintptr_t entity) {
    using Get = void (*)(uintptr_t, float*, float*);
    float h = 0.f, m = 0.f;
    __try { game::at<Get>(0x2BA4E0)(entity, &h, &m); } __except (EXCEPTION_EXECUTE_HANDLER) { return -1.f; }
    return h;
}
const float kMinHealth = 10.f;  // below this a vehicle counts as wrecked (exploded) and is never locked

// The reticle's state: 0 / 1 / 2 locking (white, yellow, red), 3 no lock; -1 unknown.
int reticleState() {
    const uintptr_t inf = game::ready() ? game::info() : 0;
    const uintptr_t obj = inf ? game::read<uintptr_t>(inf + 0x10C8) : 0;
    return obj && readable(obj + 0x12C0, 4) ? game::read<int>(obj + 0x12C0) : -1;
}

// The game's own lock sounds. When the reticle's state changes, its state function (0x1407C7F20) calls, with your
// weapon: 0x14246F1E0 on 1 (locking tone 0xD3D4CC5C), 0x14246F420 on 2 (stops the locking tone 0x7585D45D, plays the
// locked tone 0x471C330D), 0x142427E50 otherwise (stop). The weapon, when you drive: 0x140B1C590([c+0x1420], [c+0x14C0])
// with c = 0x144F3A1D0([ped+0x9C]); on foot 0x144F3E6E0(ped). 0x14246F420 plays only if 0x1450E1330([w+0x28], 7) and the
// entity from [w+0x348]'s vfunc +0x58 is the local player (0x144DA28F0(id)); logged here to see which one stops it.
void lockedSound(uintptr_t ped) {
    using Comp = uintptr_t (*)(uint32_t);
    using Weapon = uintptr_t (*)(uintptr_t, uint32_t);
    using OnFoot = uintptr_t (*)(uintptr_t);
    using Flag = bool (*)(uintptr_t, int);
    using Local = bool (*)(uint32_t);
    using Play = void (*)(uintptr_t);
    using Source = uintptr_t (*)(uintptr_t);
    uintptr_t w = 0, owner = 0, src = 0, ent = 0;
    int flag = -1, local = -1;
    __try {
        const uintptr_t c = game::at<Comp>(0x4F3A1D0)(*reinterpret_cast<const uint32_t*>(ped + 0x9C));
        if (c) w = game::at<Weapon>(0xB1C590)(*reinterpret_cast<const uintptr_t*>(c + 0x1420), *reinterpret_cast<const uint32_t*>(c + 0x14C0));
        if (!w) w = game::at<OnFoot>(0x4F3E6E0)(ped);
        if (w) {
            owner = *reinterpret_cast<const uintptr_t*>(w + 0x28);
            flag = owner ? game::at<Flag>(0x50E1330)(owner, 7) : -1;
            src = *reinterpret_cast<const uintptr_t*>(w + 0x348);
            if (src) {
                const Source get = *reinterpret_cast<const Source*>(*reinterpret_cast<const uintptr_t*>(src) + 0x58);
                ent = get(src);
            }
            if (ent) local = game::at<Local>(0x4DA28F0)(*reinterpret_cast<const uint32_t*>(ent + 0x9C));
            game::at<Play>(0x246F420)(w);
            // Whether the weapon's sound set holds the tones at all: 0x14246F320(out, weapon, &hash), out -1 = not there.
            using Find = void (*)(uint64_t*, uintptr_t, const uint32_t*);
            if (g_dev) for (const uint32_t hash : {0x471C330Du, 0xD3D4CC5Cu}) {
                uint64_t out = 0;
                game::at<Find>(0x246F320)(&out, w, &hash);
                log("locked sound: tone %08X in the weapon's sound set: %016llX%s", hash, static_cast<unsigned long long>(out),
                    out == ~0ull ? " (not there)" : "");
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { dlog("locked sound: exception (weapon %p)", reinterpret_cast<void*>(w)); return; }
    dlog("locked sound: weapon %p, owner %p flag7 %d, source %p entity %p local player %d", reinterpret_cast<void*>(w),
        reinterpret_cast<void*>(owner), flag, reinterpret_cast<void*>(src), reinterpret_cast<void*>(ent), local);
}

// The camera: the game's own lock setter (0x14351A330) sets bit 1 of +0x106E when you are in a vehicle, and with it
// set the look-at (0x14073ECE0) does not turn to the lock. Raw writes of the handle left it clear, so the camera
// turned. The mod sets it while its handle is in, and clears it on release if it set it.
float targetDist = 0.f;  // for the log

void reticleLock(uintptr_t want) {
    static uint32_t mine = 0;
    static bool setLook = false;
    static int notes = 0;
    static ULONGLONG said = 0;
    const uintptr_t inf = game::info();
    const uintptr_t obj = inf ? game::read<uintptr_t>(inf + 0x10C8) : 0;
    if (!obj || !readable(obj + 0xFC0, 0x300)) return;
    volatile uint32_t* slot = reinterpret_cast<volatile uint32_t*>(obj + 0xFC0);
    volatile uint8_t* kind = reinterpret_cast<volatile uint8_t*>(obj + 0x1010);
    volatile uint8_t* look = reinterpret_cast<volatile uint8_t*>(obj + 0x106E);
    if (!want) {
        if (mine && *slot == mine) {
            *slot = 0x1FFFF;
            *kind = 0;
            if (setLook) *look = uint8_t(*look & ~2);
        }
        mine = 0;
        game::holdKeep(false);
        setLook = false;
        return;
    }
    const uint32_t h = handleOf(want);
    if (h != mine) {
        notes = 0;
        const uintptr_t t = game::read<uintptr_t>(inf + 0x10B8);
        if (t && readable(t + 0xE1C, 4)) *reinterpret_cast<volatile float*>(t + 0xE1C) = 0.f;
    }
    if (g_dev && mine == h && *slot != h && notes < 5) { ++notes; log("reticle: our handle gone by the next tick (now %08X kind %d, target at %.0f m)", *slot, *kind, targetDist); }
    *slot = h;
    *kind = 1;
    if (!(*look & 2)) { *look = uint8_t(*look | 2); setLook = true; }
    mine = h;
    game::holdKeep(true);
    const ULONGLONG now = GetTickCount64();
    if (g_dev && now - said >= 500) {
        said = now;
        const uintptr_t timer = game::read<uintptr_t>(inf + 0x10B8);
        // The HUD object the game colours (0x1407C7F20 ends: rdi = 0x144DD7510(ped id), sf = 0x14518CF10([rdi+0x9C]), its +0xD8 is 0 / 1 / 2
        // white / yellow / red). Read the same way here, to see whether it exists for this vehicle.
        uintptr_t hudObj = 0, hudSf = 0;
        uint32_t hudRef = 0;
        int hudColour = -1;
        __try {
            const uintptr_t self = game::read<uintptr_t>(obj + 8);
            hudObj = game::at<uintptr_t (*)(uint32_t)>(0x4DD7510)(game::read<uint32_t>(self + 0x9C));
            hudRef = hudObj ? game::read<uint32_t>(hudObj + 0x9C) : 0;
            hudSf = hudObj ? game::at<uintptr_t (*)(uint32_t)>(0x518CF10)(hudRef) : 0;
            hudColour = hudSf ? game::read<int>(hudSf + 0xD8) : -1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        log("reticle hud: object %llX, ref %08X, sf object %llX, its colour %d", static_cast<unsigned long long>(hudObj), hudRef,
            static_cast<unsigned long long>(hudSf), hudColour);
        const uintptr_t modeInfo = game::read<uintptr_t>(inf + 0x10D0);  // [info+0x10D0]: +0x18 is the targeting mode the game's lock code switches on
        log("reticle: handle %08X at %.0f m, state %d, locked for %.2f s, +106E %02X (ours %d), +1709 %02X, +16BC %02X, "
            "+1700 %08X, targeting mode info flags %X / +14 %d / +18 %d", h, targetDist, game::read<int>(obj + 0x12C0), timer ? game::read<float>(timer + 0xE1C) : -1.f,
            *look, setLook, game::read<uint8_t>(obj + 0x1709), game::read<uint8_t>(obj + 0x16BC),
            game::read<uint32_t>(obj + 0x1700), modeInfo ? game::read<uint32_t>(modeInfo + 0x10) : 0u,
            modeInfo ? game::read<int>(modeInfo + 0x14) : -1, modeInfo ? game::read<int>(modeInfo + 0x18) : -1);
    }
}

// The vehicle (pointer) the reticle locks, 0: none.
void handTargetToGame(uintptr_t want) {
    if (!game::ready()) return;
    // ponytail: 0x142C2FA90's patch (holdCamera) went on in 0.9.0 and the camera still turned, so it stays off.
    reticleLock(want);
}


// The vehicle the game itself picks as the one nearest your aim (its soft-lock candidate, the small white mark on it), as a
// pool pointer; 0 when none. In a turret vehicle that is where you are really aiming, whatever the middle of the screen is.
uintptr_t gameCandidate() {
    alignas(16) uint64_t out[4] = {};
    if (!PLAYER::_GET_PLAYER_FREE_AIM_CLOSEST_ENTITY(PLAYER::GET_PLAYER_INDEX(), reinterpret_cast<Any>(out))) return 0;
    Entity e{};
    e.a = out[0]; e.b = out[1];
    return ENTITY::DOES_ENTITY_EXIST(e) && ENTITY::IS_ENTITY_A_VEHICLE(e) ? game::pointerOf(e) : 0;
}
const float kCandidateBonus = 0.35f;  // score multiplier for the game's own candidate (beats the lock's 0.5 stickiness)
const float kCandidateEnter = 0.80f;  // and it may be picked this far from the middle of the screen

// What the game itself holds as your lock and as your aim target (static analysis: its own vehicle lock). Logged on
// change only, to see whether it works from a vehicle before the mod relies on it.
void logGameTarget(const char* name, bool aim, Entity& last, const Vector3& me) {
    alignas(16) uint64_t out[4] = {};
    const int player = PLAYER::GET_PLAYER_INDEX();
    const BOOL got = aim ? PLAYER::GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(player, reinterpret_cast<Any>(out))
                         : PLAYER::_GET_PLAYER_FREE_AIM_CLOSEST_ENTITY(player, reinterpret_cast<Any>(out));
    Entity e{};
    if (got) { e.a = out[0]; e.b = out[1]; }
    if (e.a == last.a && e.b == last.b) return;
    last = e;
    if (!ENTITY::DOES_ENTITY_EXIST(e)) { log("game %s: none", name); return; }
    log("game %s: model %016llX vehicle %d at %.0f m", name, static_cast<unsigned long long>(modelOf(e)),
        ENTITY::IS_ENTITY_A_VEHICLE(e), dist(ENTITY::GET_ENTITY_COORDS(e, TRUE), me));
}


// Line of sight from the camera to each candidate, by async probes (START_SHAPE_TEST_LOS_PROBE, read on later
// frames): visible when nothing is hit, the hit is within 1 m of the point aimed at (1 m above its origin) or the hit is a vehicle or ped. Results kept 400 ms.
struct Sight { uintptr_t ptr; bool visible; ULONGLONG at; };
struct Probe { int handle; uintptr_t ptr; Vector3 to; ULONGLONG since; };
int syncAsked = 0, syncAnswered = 0, probeStarted = 0, probeSeen = 0, probeHidden = 0, probeZero = 0, probeTimedOut = 0;  // for the status line
std::vector<Sight> sights;
std::vector<Probe> probes;
const ULONGLONG kSightFor = 400;
// 1 visible, 0 hidden, -1 not known (no fresh result).
int sightOf(uintptr_t ptr, ULONGLONG now) {
    for (const Sight& s : sights) if (s.ptr == ptr && now - s.at <= kSightFor) return s.visible ? 1 : 0;
    return -1;
}
bool probing(uintptr_t ptr) {
    for (const Probe& p : probes) if (p.ptr == ptr) return true;
    return false;
}
void startProbe(uintptr_t ptr, Vector3 to, const Vehicle& mine) {
    if (probing(ptr) || probes.size() >= 6) return;
    to.z += 1.f;  // the body, not its origin by the ground: rays at the origin stopped on the road in front (0.11.11)
    const int h = SHAPETEST::START_SHAPE_TEST_LOS_PROBE(CAM::GET_GAMEPLAY_CAM_COORD(), to, 511, mine, 7);  // 511: map, vehicles, peds, objects, foliage
    if (h) { probes.push_back({h, ptr, to, GetTickCount64()}); ++probeStarted; }
}
// Visible when nothing is hit, the hit is within 1 m of the point aimed at, what was hit is the vehicle itself, a ped, or
// another vehicle touching it (within kBeside of the point: two side by side flickered). A vehicle further in front of
// it hides it, as it would stop the missile; buildings, the ground and props hide it too.
const float kBeside = 6.f;  // m
bool clearOf(const uint64_t* hit, const uint64_t* end, const uint64_t* ent, const Vector3& to, uintptr_t ptr) {
    if (!(hit[0] & 0xFF)) return true;
    const float* e = reinterpret_cast<const float*>(end);
    const float gap = dist(Vector3{e[0], e[1], e[2]}, to);
    if (gap < 1.f) return true;
    Entity h;
    h.a = ent[0]; h.b = ent[1];
    if (!ENTITY::DOES_ENTITY_EXIST(h)) return false;
    if (ENTITY::IS_ENTITY_A_PED(h)) return true;
    if (!ENTITY::IS_ENTITY_A_VEHICLE(h)) return false;
    return game::pointerOf(h) == ptr || gap < kBeside;
}
void pollProbes(ULONGLONG now) {
    for (size_t i = 0; i < probes.size();) {
        alignas(16) uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, ent[2] = {};
        const uint32_t st = vh::invoke<uint32_t>(0xAEF704E212175383ull, probes[i].handle, hit, end, normal, ent, FALSE);
        const bool timedOut = now - probes[i].since > 500;
        if (st != 2 && !timedOut) { if (st == 0) ++probeZero; ++i; continue; }  // still running (1, or 0 on some frames)
        bool visible = false;
        if (st == 2) {
            visible = clearOf(hit, end, ent, probes[i].to, probes[i].ptr);
            ++(visible ? probeSeen : probeHidden);
        } else {  // no answer: no result either, so it's probed again (seen-by-default locked through walls)
            ++probeTimedOut;
            probes.erase(probes.begin() + i);
            continue;
        }
        bool found = false;
        for (Sight& s : sights) if (s.ptr == probes[i].ptr) { s.visible = visible; s.at = now; found = true; }
        if (!found) sights.push_back({probes[i].ptr, visible, now});
        probes.erase(probes.begin() + i);
    }
    sights.erase(std::remove_if(sights.begin(), sights.end(), [&](const Sight& s) { return now - s.at > 2000; }), sights.end());
}

// Sight right now, by the game's synchronous probe (the answer is there the same frame): 1 clear, 0 hidden, -1 no answer
// (then the async probes above answer a few frames later). Two rays, 0.5 m and 1.3 m above the vehicle's origin; seen if
// either gets there (a lamp post in front of one doesn't hide the vehicle).
int sightNow(uintptr_t ptr, const Vector3& at, const Vehicle& mine, ULONGLONG now) {
    const Vector3 from = CAM::GET_GAMEPLAY_CAM_COORD();
    bool answered = false;
    for (const float up : {0.5f, 1.3f}) {
        const Vector3 to = {at.x, at.y, at.z + up};
        ++syncAsked;
        const int h = SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(from, to, 511, mine, 7);
        if (!h) continue;
        alignas(16) uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, ent[2] = {};
        if (vh::invoke<uint32_t>(0xAEF704E212175383ull, h, hit, end, normal, ent, FALSE) != 2) continue;  // GET_SHAPE_TEST_RESULT
        ++syncAnswered;
        answered = true;
        if (clearOf(hit, end, ent, to, ptr)) return 1;
    }
    if (answered) return 0;
    const int c = sightOf(ptr, now);
    if (c < 0 && !probing(ptr)) startProbe(ptr, at, mine);
    return c;
}

struct Cand { uintptr_t ptr; Vector3 pos; bool moving; Entity e; float score, d; };

// Numpad "/": what the vehicle you're in is built from, to compare one with turrets and one without: its model, the
// mod items on it (native 0xA94B764BC661FD57) and the presets it can take (0xC16C62D9131B10A7), as Diezel reads them.
std::string hashList(uint64_t native, const Vehicle& v) {
    alignas(16) uint64_t buf[8] = {};
    vh::invoke<void>(native, v, reinterpret_cast<Any>(buf));
    std::string out;
    const uint64_t arr = buf[0];
    if (!arr || !readable(uintptr_t(arr), 0x28)) return " (none)";
    const uint64_t n = reinterpret_cast<const uint64_t*>(arr)[2];
    if (!n || n > 1024 || !readable(uintptr_t(arr + 0x28), size_t(n) * 4)) return " (none)";
    char b[16];
    for (uint64_t i = 0; i < n; ++i) { snprintf(b, sizeof b, " %08X", reinterpret_cast<const uint32_t*>(arr + 0x28)[i]); out += b; }
    return out;
}
void dumpVehicle(const char* why) {
    const Ped me = PLAYER::PLAYER_PED_ID();
    const Vehicle v = PED::GET_VEHICLE_PED_IS_USING(me, FALSE);
    if (!ENTITY::DOES_ENTITY_EXIST(v)) { log("vehicle dump (%s): not in a vehicle", why); return; }
    log("vehicle dump (%s): model %016llX, weapon %08X", why, static_cast<unsigned long long>(modelOf(v)), vehicleWeapon(me));
    log("vehicle dump (%s): items on:%s", why, hashList(0xA94B764BC661FD57ull, v).c_str());
    log("vehicle dump (%s): presets possible:%s", why, hashList(0xC16C62D9131B10A7ull, v).c_str());
    std::string extras;  // IS_VEHICLE_EXTRA_TURNED_ON 0..63: turrets may be extras, not items
    for (int i = 0; i < 64; ++i)
        if (vh::invoke<BOOL>(0xDAE82BAE3137EEBDull, v, i)) extras += " " + std::to_string(i);
    log("vehicle dump (%s): extras on:%s", why, extras.empty() ? " none" : extras.c_str());
}

// Test helpers: numpad "-" puts you in a new Ridgway 8 m ahead; Ctrl + numpad "-" in a new Lazer (key 0x6C0088BE0B1440A1, as Diezel logs it) 400 m above where you
// are, already flying; numpad "*" in an armed APC (spawnArmedApc).
// The APC preset 0x871A2B9B has the same 25 parts as 0xC1445B20 (machine gun only) but for the turret: 7D49571E instead of 07B616D2.
// Your old vehicle stays where it was.
void spawnForTest(const char* name, uint64_t key, float up, float ahead, float speed, uint32_t preset) {
    const Ped me = PLAYER::PLAYER_PED_ID();
    if (!ENTITY::DOES_ENTITY_EXIST(me)) return;
    vh::invoke<void>(0x9DB903CF05D701C5ull, key, FALSE);  // REQUEST_MODEL with the 64-bit key
    for (int waited = 0; waited < 5000 && !vh::invoke<BOOL>(0x622A2E49ED7C4747ull, key); waited += 50) {
        WAIT(50);
        vh::invoke<void>(0x9DB903CF05D701C5ull, key, FALSE);
    }
    const Vector3 at = ENTITY::GET_ENTITY_COORDS(me, TRUE);
    const float heading = ENTITY::GET_ENTITY_HEADING(me), h = heading * 0.0174533f;
    const Vector3 pos{at.x - std::sin(h) * ahead, at.y + std::cos(h) * ahead, at.z + up};
    Vehicle v{};
    const BOOL ok = spawnVehicle(key, pos, heading, &v);
    vh::invoke<void>(0xD742B065B5269106ull, key);  // SET_MODEL_AS_NO_LONGER_NEEDED
    if (!ok || !ENTITY::DOES_ENTITY_EXIST(v)) {
        log("%s: spawn failed", name);
        char msg[64];
        snprintf(msg, sizeof msg, "ViceRedline: %s spawn failed", name);
        showNotification(msg);
        return;
    }
    if (preset) {
        for (int i = 0; i < 3; ++i) WAIT(0);  // its parts are set up in its first frames
        vh::invoke<void>(0x6641A3E95C5A9BCFull, v, uint64_t(preset));
    }
    PED::SET_PED_INTO_VEHICLE(me, v, -1);
    for (int i = 0; i < 20 && PED::GET_VEHICLE_PED_IS_USING(me, FALSE) != v; ++i) WAIT(0);
    VEHICLE::SET_VEHICLE_ENGINE_ON(v, TRUE, TRUE, FALSE);
    if (speed > 0.f) VEHICLE::SET_VEHICLE_FORWARD_SPEED(v, speed, FALSE);
    log("%s: spawned at (%.0f, %.0f, %.0f)%s", name, pos.x, pos.y, pos.z, preset ? " with its preset" : "");
    WAIT(500);
    dumpVehicle(name);
}

// Numpad "*": an APC that has its weapons. With the preset applied and you put in at once it had the turret's model but no
// weapon (22/12/2026), so this waits for the parts first, asks the game for the weapon, gets you out and in again, and then
// goes through its other presets, each on a new APC, until one gives a weapon. Every step is logged.
int weaponIndex(uintptr_t ped) {  // the vehicle weapon the game has selected for you, -1: none (what 0x144F3F430 is given)
    __try {
        const uintptr_t c = game::ready() && ped ? game::at<uintptr_t (*)(uint32_t)>(0x4F3A1D0)(*reinterpret_cast<const uint32_t*>(ped + 0x9C)) : 0;
        return c ? *reinterpret_cast<const int*>(c + 0x14C0) : -2;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -3; }
}
bool armed(const char* step, uint32_t preset) {
    const Ped me = PLAYER::PLAYER_PED_ID();
    uint32_t w = 0;
    for (int waited = 0; waited < 2000 && !(w = vehicleWeapon(me)); waited += 100) WAIT(100);
    BOOL set = FALSE;
    if (w != kApcMissiles) {
        set = WEAPON::SET_CURRENT_PED_VEHICLE_WEAPON(me, Hash(kApcMissiles));
        WAIT(300);
    }
    const uint32_t now = vehicleWeapon(me);
    log("apc try %08X, %s: weapon %08X, asked for the missiles: %d, weapon now %08X, index %d", preset, step, w, set, now, weaponIndex(game::pointerOf(me)));
    return now == kApcMissiles;
}
void spawnArmedApc() {
    const Ped me = PLAYER::PLAYER_PED_ID();
    if (!ENTITY::DOES_ENTITY_EXIST(me)) return;
    if (PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)) { showNotification("ViceRedline: get out of the vehicle first"); return; }
    const Vector3 home = ENTITY::GET_ENTITY_COORDS(me, TRUE);
    const float heading = ENTITY::GET_ENTITY_HEADING(me), h = heading * 0.0174533f;
    const Vector3 pos{home.x - std::sin(h) * 8.f, home.y + std::cos(h) * 8.f, home.z + 0.5f};
    showNotification("ViceRedline: looking for an armed APC, wait");
    const uint32_t presets[] = {0x871A2B9Bu, 0u, 0xACE2C9DFu, 0x823F16EEu, 0xC1445B20u};  // 0: as it comes
    for (const uint32_t preset : presets) {
        vh::invoke<void>(0x9DB903CF05D701C5ull, kApcModel, FALSE);  // REQUEST_MODEL with the 64-bit key
        for (int waited = 0; waited < 5000 && !vh::invoke<BOOL>(0x622A2E49ED7C4747ull, kApcModel); waited += 50) {
            WAIT(50);
            vh::invoke<void>(0x9DB903CF05D701C5ull, kApcModel, FALSE);
        }
        Vehicle v{};
        const BOOL ok = spawnVehicle(kApcModel, pos, heading, &v);
        vh::invoke<void>(0xD742B065B5269106ull, kApcModel);  // SET_MODEL_AS_NO_LONGER_NEEDED
        if (!ok || !ENTITY::DOES_ENTITY_EXIST(v)) { log("apc try %08X: spawn failed", preset); continue; }
        for (int i = 0; i < 3; ++i) WAIT(0);
        if (preset) vh::invoke<void>(0x6641A3E95C5A9BCFull, v, uint64_t(preset));
        WAIT(1500);  // its parts load
        if (!ENTITY::DOES_ENTITY_EXIST(v)) { log("apc try %08X: gone", preset); continue; }
        log("apc try %08X: items on:%s", preset, hashList(0xA94B764BC661FD57ull, v).c_str());
        const auto enter = [&] {
            PED::SET_PED_INTO_VEHICLE(me, v, -1);
            for (int i = 0; i < 30 && PED::GET_VEHICLE_PED_IS_USING(me, FALSE) != v; ++i) WAIT(0);
            VEHICLE::SET_VEHICLE_ENGINE_ON(v, TRUE, TRUE, FALSE);
        };
        const auto leave = [&] {
            ENTITY::SET_ENTITY_COORDS(me, home, FALSE, FALSE, FALSE, FALSE, 0.f);
            WAIT(300);
            return !PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE);
        };
        enter();
        bool got = armed("got in", preset);
        if (!got && leave()) { enter(); got = armed("got in again", preset); }
        if (got) {
            dumpVehicle("armed apc");
            showNotification("ViceRedline: armed APC ready");
            return;
        }
        if (preset == presets[4]) break;  // the last one stays
        if (!leave()) { log("apc try %08X: still in it, stopped", preset); break; }
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(v, TRUE, TRUE);
        VEHICLE::DELETE_VEHICLE(reinterpret_cast<Any>(&v));
        WAIT(200);
    }
    showNotification("ViceRedline: no preset gave the APC its missiles");
}

// Hot reload: when a plugin in this folder changes (name, size or write time), ViceHook reloads every plugin, as Insert
// does. Waits until the change has sat still for 1 s so a copy in progress isn't loaded half done.
// ponytail: polls the folder every 0.5 s, FindFirstChangeNotification if that ever shows in the frame time.
ULONGLONG asiStamp() {
    wchar_t dir[MAX_PATH];
    if (!GetModuleFileNameW(g_self, dir, MAX_PATH)) return 0;
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash) return 0;
    wcscpy_s(slash + 1, dir + MAX_PATH - slash - 1, L"*.asi");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(dir, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    ULONGLONG sum = 14695981039346656037ull;  // FNV-1a over name, size and write time
    do {
        for (const wchar_t* c = fd.cFileName; *c; ++c) sum = (sum ^ *c) * 1099511628211ull;
        const DWORD v[3] = {fd.nFileSizeLow, fd.ftLastWriteTime.dwLowDateTime, fd.ftLastWriteTime.dwHighDateTime};
        for (DWORD x : v) sum = (sum ^ x) * 1099511628211ull;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return sum;
}

void hotReloadTick() {
    static ULONGLONG base = 0, seen = 0, changedAt = 0, nextPoll = 0;
    static auto reload = reinterpret_cast<void (*)()>(
        GetProcAddress(GetModuleHandleW(L"ViceHook.dll"), "pluginsReload"));  // ViceHook 0.9.0+
    if (!reload) return;
    const ULONGLONG now = GetTickCount64();
    if (now < nextPoll) return;
    nextPoll = now + 500;
    const ULONGLONG cur = asiStamp();
    if (!base) { base = seen = cur; return; }
    if (cur != seen) { seen = cur; changedAt = now; return; }
    if (cur != base && now - changedAt >= 1000) {
        base = cur;
        log("hot reload: a plugin in the mods folder changed, reloading plugins");
        SetEnvironmentVariableW(L"VICEREDLINE_RELOADED", L"1");  // survives the reload; the next load says so on screen
        reload();
    }
}


// The Ridgway's rockets as a lock weapon. In the game's data the Lazer's and the APC's missiles are one weapon with flag 7
// and ammo with a lock time of 0.75 s; the Ridgway's has no flag and 0 s, so its reticle went straight to red and stood still.
// While you hold it, its loaded data gets those values, in memory only: the times, the three ammo fields that are 1 on the
// Lazer (+0x230..+0x238, meaning unknown) and the flags. Changed only if it holds what the files do, and put back afterwards.
namespace ridgway {
uintptr_t def = 0, base = 0, ammo = 0;  // what is changed now, 0: nothing
bool warned = false;
struct Field { int off; uint32_t was, now; };
const Field kFields[] = {{0x218, 0, 0x3F400000}, {0x21C, 0, 0x3E19999A}, {0x230, 0, 0x3F800000}, {0x234, 0, 0x3F800000}, {0x238, 0, 0x3F800000}};
// The flags stand twice: in the vehicle weapon (+0x74 / +0x78) and in the weapon's own data (+0x348 / +0x34C). The APC's missiles
// have 7, 8, 41; the Ridgway's 41 and 49. The game places the reticle on screen in 0x140B19260: with 49 in the weapon's own
// data it is a fixed point, without it and with 7 in the vehicle weapon it follows the locked target.
const uint32_t kFlagsWas[2] = {0u, 0x00020200u}, kFlagsNow[2] = {0x180u, 0x00000200u};
// Its range, in the weapon's own data at +0x12C: 510 m, the Lazer's and the APC's 5000 m.
const uint32_t kRangeWas = 0x43FF0000u, kRangeNow = 0x459C4000u;
volatile uint32_t& u32(uintptr_t p) { return *reinterpret_cast<volatile uint32_t*>(p); }
uintptr_t ptr(uintptr_t p) { return p ? *reinterpret_cast<const uintptr_t*>(p) : 0; }

void restore() {
    if (!def) return;
    __try {
        if (ammo && u32(ammo + 8) == 0x454EA14Bu)
            for (const Field& f : kFields) if (u32(ammo + f.off) == f.now) u32(ammo + f.off) = f.was;
        for (const uintptr_t f : {def + 0x74, base + 0x348})
            if (u32(f) == kFlagsNow[0] && u32(f + 4) == kFlagsNow[1]) { u32(f) = kFlagsWas[0]; u32(f + 4) = kFlagsWas[1]; }
        if (u32(base + 0x12C) == kRangeNow) u32(base + 0x12C) = kRangeWas;
        dlog("ridgway: weapon data put back");
    } __except (EXCEPTION_EXECUTE_HANDLER) { dlog("ridgway: weapon data gone before it could be put back"); }
    def = base = ammo = 0;
}

// The selected vehicle weapon and the ammo data the reticle's state function (0x1407C7F20) reads the lock time from:
// w, its definition [w+0x28], the weapon data [definition+0x28], then [[data+0x110] + 8 * [w+0x14]] (count: word at +0x118),
// its +0x30 is the shot info, of class 7E6720C3 when it has a lock time, whose +0x10 is the ammo data.
struct Weapon { uintptr_t def, data, base, ammo; uint32_t index, count; bool lockClass; };
Weapon find(uintptr_t ped) {
    Weapon r{};
    const uintptr_t c = game::at<uintptr_t (*)(uint32_t)>(0x4F3A1D0)(u32(ped + 0x9C));
    const uintptr_t w = c ? game::at<uintptr_t (*)(uintptr_t, uint32_t)>(0xB1C590)(ptr(c + 0x1420), u32(c + 0x14C0)) : 0;
    r.def = w ? ptr(w + 0x28) : 0;
    r.data = r.def ? ptr(r.def + 0x28) : 0;
    if (!r.data) return r;
    r.base = ptr(r.data + 0x10);  // as the files have it, less the first 0x40 bytes: its id at +8
    r.index = u32(w + 0x14);
    r.count = *reinterpret_cast<const uint16_t*>(r.data + 0x118);
    if (r.index >= r.count) return r;
    const uintptr_t slot = ptr(ptr(r.data + 0x110) + 8ull * r.index), info = slot ? ptr(slot + 0x30) : 0;
    if (!info) return r;
    r.lockClass = (*reinterpret_cast<bool (**)(uintptr_t, uint32_t)>(ptr(info) + 8))(info, 0x7E6720C3u);
    r.ammo = ptr(info + 0x10);
    return r;
}

void apply(uintptr_t ped) {
    if (def || !ped || !game::ready()) return;
    __try {
        const Weapon w = find(ped);
        if (!w.data) return;
        if (!w.base || u32(w.base + 8) != 0x73F7C04Bu || u32(w.base + 0x348) != kFlagsWas[0] || u32(w.base + 0x34C) != kFlagsWas[1] ||
            u32(w.def + 0x74) != kFlagsWas[0] || u32(w.def + 0x78) != kFlagsWas[1]) {
            if (!warned) log("ridgway: weapon flags not as in the files, left alone");
            warned = true;
            return;
        }
        // The ammo is changed only when it is the one in the files, value by value.
        bool ok = w.lockClass && w.ammo && u32(w.ammo + 8) == 0x454EA14Bu && u32(w.ammo + 0x228) == 0x41F00000u;
        for (const Field& f : kFields) ok = ok && u32(w.ammo + f.off) == f.was;
        def = w.def; base = w.base; ammo = ok ? w.ammo : 0;
        if (ammo) for (const Field& f : kFields) u32(ammo + f.off) = f.now;
        for (const uintptr_t f : {def + 0x74, base + 0x348}) { u32(f) = kFlagsNow[0]; u32(f + 4) = kFlagsNow[1]; }
        const bool longer = u32(base + 0x12C) == kRangeWas;
        if (longer) u32(base + 0x12C) = kRangeNow;
        dlog("ridgway: weapon data changed: flags in both places, lock time %s, range %s", ammo ? "0.75 s" : "NOT changed (ammo not as in the files)",
             longer ? "5000 m" : "NOT changed (not 510 m)");
    } __except (EXCEPTION_EXECUTE_HANDLER) { if (!warned) log("ridgway: exception reading the weapon"); warned = true; }
}

// Once per weapon: its flags and ammo data, to compare the Ridgway's with the Lazer's and the APC's.
void describe(uint32_t weapon, uintptr_t ped) {
    if (!ped || !game::ready()) return;
    __try {
        const Weapon w = find(ped);
        if (!w.data) { log("shot info %08X: none", weapon); return; }
        const bool a = w.ammo && readable(w.ammo, 0x240), b = w.base && readable(w.base, 0x360);
        const auto at = [&](int off) { return a ? u32(w.ammo + off) : 0u; };
        log("shot info %08X: flags %08X %08X, own data %08X flags %08X %08X fixed point %.3f %.3f, ammo %u of %u, lock class %d, id %08X, +218 %08X +21C %08X +228 %08X +230 %08X +234 %08X +238 %08X", weapon,
            u32(w.def + 0x74), u32(w.def + 0x78), b ? u32(w.base + 8) : 0u, b ? u32(w.base + 0x348) : 0u, b ? u32(w.base + 0x34C) : 0u,
            b ? *reinterpret_cast<const float*>(w.base + 0x24C) : 0.f, b ? *reinterpret_cast<const float*>(w.base + 0x250) : 0.f, w.index, w.count, w.lockClass, at(8), at(0x218), at(0x21C), at(0x228), at(0x230), at(0x234), at(0x238));
    } __except (EXCEPTION_EXECUTE_HANDLER) { log("shot info %08X: exception", weapon); }
}

// Each frame, with the vehicle weapon you hold (0: none or on foot).
void tick(uint32_t weapon, uintptr_t ped) {
    static uint32_t was = 0;
    if (g_dev && weapon != was) { was = weapon; if (weapon) describe(weapon, ped); }
    if (weapon == 0x33B3A657u) apply(ped); else { restore(); warned = false; }
}
}  // namespace ridgway

// How long the missiles fly before they blow up on their own: +0x58 and +0x60 of their ammo data, 5 s for the Lazer's and the APC's
// (one ammo) and 10 s for the Ridgway's, so far targets were never reached. Both go to 45 s in memory while you hold the weapon,
// and back 45 s after you last did (a missile in the air may read them live). The same data serves everyone who fires that missile.
// Seen in the game with 30 s (28/12/2026): missiles without a target were gone at 30.1 s, 4600 m away.
namespace flight {
const uint32_t kLong = 0x42340000u;  // 45 s
const ULONGLONG kLongMs = 45000;
struct Ammo { uint32_t id, was; uintptr_t at; ULONGLONG held; };
Ammo ammos[] = {{0xF0C7CF36u, 0x40A00000u, 0, 0}, {0x454EA14Bu, 0x41200000u, 0, 0}};

void put(Ammo& a, uint32_t from, uint32_t to) {
    __try {
        if (ridgway::u32(a.at + 8) == a.id)
            for (const int off : {0x58, 0x60}) if (ridgway::u32(a.at + off) == from) ridgway::u32(a.at + off) = to;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void restore(ULONGLONG unusedFor, ULONGLONG now) {
    for (Ammo& a : ammos)
        if (a.at && now - a.held >= unusedFor) { put(a, kLong, a.was); a.at = 0; dlog("flight: %08X back to its own flight time", a.id); }
}
uintptr_t ammoOf(uintptr_t ped, uint32_t& id) {
    __try {
        const ridgway::Weapon w = ridgway::find(ped);
        if (!w.lockClass || !w.ammo) return 0;
        id = ridgway::u32(w.ammo + 8);
        return w.ammo;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
// The APC's missiles leave as fast as the locked target asks for (+0x78, read at launch: 0x143B0D3C1), the game's own 70 m/s being the
// least. In the air they do a bit over twice that: 155 m/s on average from 70, 408 from 200, which was too fast to turn into near
// aircraft (28/12/2026). The Lazer fires the same ammo, so this stays on only while you are in the APC.
const uint32_t kLaunchWas = 0x428C0000u;                // 70 m/s
const float kLaunchMin = 70.f, kLaunchMax = 650.f;      // m/s
const float kLaunchAir = 100.f;                         // m/s: the least against aircraft
const float kInAir = 2.1f;                              // speed in the air / launch speed, up to about
const float kAirMost = 600.f;                           // m/s: a launch at 500 went no faster than this on average
const float kArrive = 4.f;                              // s: the flight time aimed for, between those two
const float kFar = 2000.f, kFarBoost = 0.25f;           // m, and m/s in the air more for each metre past it: room enough to turn
uintptr_t fastAt = 0;        // the APC's ammo while the mod sets its launch speed
float launch = kLaunchMin;   // what is in there now
float away = 0.f;            // how fast the locked target gets farther, m/s

// A target coming at you needs no less than the distance asks for.
float launchFor(float d, float leaving, bool air) {
    return (std::min)((std::max)((d / kArrive + (std::max)(d - kFar, 0.f) * kFarBoost + (std::max)(leaving, 0.f)) / kInAir, air ? kLaunchAir : kLaunchMin), kLaunchMax);
}
void setLaunch(float v) {
    if (!fastAt || v == launch) return;
    __try {
        volatile float& f = *reinterpret_cast<volatile float*>(fastAt + 0x78);
        if (f == launch) f = v;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    launch = v;
}
void speed(uintptr_t at) {  // the ammo to take over, 0: back to the game's own speed
    if (at == fastAt) return;
    setLaunch(kLaunchMin);
    fastAt = 0;
    __try { if (at && ridgway::u32(at + 0x78) == kLaunchWas) fastAt = at; } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void aim(uintptr_t target, float d, ULONGLONG now) {  // every tick, so the speed is right whenever you fire
    static uintptr_t was = 0;
    static float wasD = 0.f;
    static ULONGLONG wasAt = 0;
    if (!target) { was = 0; setLaunch(kLaunchMin); return; }
    if (target != was) { was = target; wasD = d; wasAt = now; away = 0.f; }
    else if (now - wasAt >= 250) { away = (d - wasD) * 1000.f / float(now - wasAt); wasD = d; wasAt = now; }
    setLaunch(launchFor(d, away, aircraft(target)));
}
void tick(uintptr_t ped, bool apc, ULONGLONG now) {
    static ULONGLONG next = 0;
    if (!apc) speed(0);
    if (now < next || !ped || !game::ready()) return;
    next = now + 250;
    uint32_t id = 0;
    const uintptr_t at = ammoOf(ped, id);
    if (apc && at && id == ammos[0].id) speed(at);
    for (Ammo& a : ammos) {
        if (!at || a.id != id) continue;
        if (a.at != at) { a.at = at; put(a, a.was, kLong); dlog("flight: %08X now flies %.0f / %.0f s", id, game::read<float>(at + 0x58), game::read<float>(at + 0x60)); }
        a.held = now;
    }
}

// Every projectile in the game's pool ([0x1499AAF70], laid out as the vehicles' one; entity handle at +0x2C, matrix at
// [+8] & ~15), from the frame it appears to the one it is gone: how long and how far it flew and how near the lock it ended.
// The ones you fired keep the aircraft they were fired at, so the reticle's countdown is always about that one.
struct Shot {
    uint32_t handle; ULONGLONG born; Vector3 from, last; float nearest;
    bool close, mine;      // first seen beside your vehicle; has left it right after you fired
    uint32_t target;       // the handle of what was locked as it left, 0: nothing
    float sampleD, closing;  // its distance to the target at sampleAt, and how fast that shrinks (m/s, < 0: not known yet)
    ULONGLONG sampleAt;
    float cruise;            // the speed to keep up, 0: the game's own flight
    ULONGLONG told;
    float expect;            // the closing speed it should get to, 0: not known (only the APC's launch speed is ours)
};
Shot shots[256];
ULONGLONG lastFired = 0;
bool projectile(uint32_t i, uint32_t& handle, uintptr_t& entity, Vector3& pos, uint32_t& cap) {
    __try {
        const uintptr_t p = *game::at<const uintptr_t*>(0x99AAF70);
        if (!p) { cap = 0; return false; }
        const uintptr_t store = ridgway::ptr(p), flags = ridgway::ptr(p + 0x28);
        const uint32_t mask = ridgway::u32(p + 0x30);
        cap = ridgway::u32(p + 0xC);
        if (i >= cap || !store || (ridgway::u32(flags + i * 4ull) & mask) != mask) return false;
        const uintptr_t slot = store + uint64_t(i) * ridgway::u32(p + 8), m = ridgway::ptr(slot + 8) & ~uintptr_t(15);
        handle = ridgway::u32(slot + 0x2C);
        if (!m) return false;
        entity = m;
        const float* f = reinterpret_cast<const float*>(m + 0x70);
        const int16_t* tile = reinterpret_cast<const int16_t*>(m + 0x7C);  // x and y have a coarse part here (0x144DC3790)
        pos.x = f[0] + tile[0] * 32.0f; pos.y = f[1] + tile[1] * 32.0f; pos.z = f[2];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { cap = 0; return false; }
}
// Past kVeryFar the launch speed is not enough: a missile slows down on the way (610 m/s on average over 7 s, 350 over 34 s,
// 28/12/2026) and whatever sets its speed is held to the top speed of its physics object (0x1401E49D0). So for those the mod raises
// that top speed and keeps the speed up as SET_ENTITY_VELOCITY does (0x1401E3B80 on the part 0x144DD11E0 finds, as the launch
// itself). The top speed is written where the object's own setter writes it (0x14069E140): through SET_ENTITY_MAX_SPEED's code
// (0x142751180) it stayed at 500. Only how fast it goes: where it heads stays with the game's own homing.
const float kVeryFar = 5000.f, kFarGrow = 2500.f;     // m: from there the speed grows e times every kFarGrow
const float kCruise = 600.f, kCruiseMost = 2000.f;    // m/s: at kVeryFar, and the most (about 8 km)
float cruiseFor(float d) { return d <= kVeryFar ? 0.f : (std::min)(kCruise * std::exp((d - kVeryFar) / kFarGrow), kCruiseMost); }
const float kCeiling = 2200.f;                        // m/s: the top speed while one of those flies
float g_top = 0.f;  // the top speed the game gave the missiles, 0: not seen yet
uintptr_t raised[32];  // the objects given kCeiling; missiles may share one
void raise(uintptr_t body) {
    if (*reinterpret_cast<const uintptr_t*>(*reinterpret_cast<const uintptr_t*>(body) + 0x90) != game::base + 0x69E140) return;
    for (uintptr_t& b : raised) {
        if (b && b != body) continue;
        b = body;
        *reinterpret_cast<volatile float*>(body + 0x64) = kCeiling;
        return;
    }
}
void lowerAll() {  // an object may be gone by now: only what still holds our value is written
    for (uintptr_t& b : raised) {
        if (!b) continue;
        __try {
            volatile float& f = *reinterpret_cast<volatile float*>(b + 0x64);
            if (f == kCeiling && *reinterpret_cast<const uintptr_t*>(*reinterpret_cast<const uintptr_t*>(b) + 0x90) == game::base + 0x69E140) f = g_top;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        b = 0;
    }
}

// Returns the speed it had, < 0: unreadable. top: the top speed it had before this.
float keepSpeed(uintptr_t entity, float want, float& top) {
    __try {
        const uintptr_t inst = ridgway::ptr(entity + 0x38), body = inst ? ridgway::ptr(inst + 8) : 0;
        const uintptr_t part = game::at<uintptr_t (*)(uint32_t)>(0x4DD11E0)(ridgway::u32(entity + 0x9C));
        if (!body || !part) return -1.f;
        top = *reinterpret_cast<const volatile float*>(body + 0x64);
        if (g_top <= 0.f) g_top = top;
        if (top != kCeiling) raise(body);
        alignas(16) float v[4] = {};
        game::at<void (*)(uintptr_t, float*)>(0x4E40A00)(part, v);
        const float is = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (!(is > 20.f && is < 10000.f)) return -1.f;
        if (std::fabs(is - want) > want * 0.03f) {
            for (int i = 0; i < 3; ++i) v[i] *= want / is;
            v[3] = 0.f;
            game::at<void (*)(uintptr_t, float*)>(0x1E3B80)(part, v);
        }
        return is;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1.f; }
}

// The missile you fired first of those still flying at that target: where it is now and how fast it goes. false: none.
bool oldest(uint32_t targetHandle, Vector3& pos, Vector3& vel) {
    int first = -1;
    for (int i = 0; i < 256; ++i)
        if (shots[i].handle && shots[i].mine && targetHandle && shots[i].target == targetHandle && (first < 0 || shots[i].born < shots[first].born)) first = i;
    if (first < 0) return false;
    uint32_t h = 0, cap = 0;
    uintptr_t entity = 0;
    if (!projectile(uint32_t(first), h, entity, pos, cap) || h != shots[first].handle) return false;
    vel = Vector3{};
    __try {
        const uintptr_t part = game::at<uintptr_t (*)(uint32_t)>(0x4DD11E0)(ridgway::u32(entity + 0x9C));
        alignas(16) float v[4] = {};
        if (part) game::at<void (*)(uintptr_t, float*)>(0x4E40A00)(part, v);
        if (std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2])) { vel.x = v[0]; vel.y = v[1]; vel.z = v[2]; }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return true;
}

// Every frame. car: yours, target / targetHandle: the lock (null, 0: none). now leaves out the time spent paused.
void watch(ULONGLONG now, const Vector3* car, const Vector3* target, uint32_t targetHandle, bool targetIsAir) {
    if (!game::ready()) return;
    uint32_t cap = 256;
    bool cruising = false;
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t h = 0;
        uintptr_t entity = 0;
        Vector3 pos{};
        const bool here = i < cap && projectile(i, h, entity, pos, cap);
        Shot& s = shots[i];
        if (s.handle && (!here || h != s.handle)) {
            if (dist(s.from, s.last) > 10.f) dlog("missile: gone after %.2f s, %.0f m from where it started, %.0f m from the lock (nearest %.0f m)%s", float(now - s.born) / 1000.f, dist(s.from, s.last), target ? dist(s.last, *target) : -1.f, s.nearest < 1e8f ? s.nearest : -1.f, s.mine ? ", yours" : "");
            s.handle = 0;
        }
        if (!here) continue;
        if (!s.handle) {
            s = Shot{};
            s.handle = h; s.born = now; s.from = pos; s.nearest = 1e9f; s.closing = -1.f;
            s.close = car && dist(pos, *car) < 40.f;
        }
        s.last = pos;
        if (target) s.nearest = (std::min)(s.nearest, dist(pos, *target));
        if (s.close && !s.mine) {  // the loaded ones are in the pool too, and move with the vehicle
            s.target = targetHandle;
            s.mine = car && dist(pos, *car) > 25.f && lastFired && now - lastFired < 3000;
            if (s.mine) {
                if (fastAt) s.expect = (std::min)(launch * kInAir, kAirMost) - away;
                if (targetIsAir && target) s.cruise = cruiseFor(dist(pos, *target));
                if (s.cruise > 0.f) s.expect = s.cruise - away;
            }
        }
        if (s.cruise > 0.f) {
            cruising = true;
            const bool same = target && targetHandle && s.target == targetHandle;
            const float left = same ? dist(pos, *target) : s.sampleD;
            // slower again in the last stretch, to be able to turn into it
            const float want = (std::min)(s.cruise, (std::max)(left * 0.6f, kCruise));
            float top = 0.f;
            const float is = keepSpeed(entity, want, top);
            if (g_dev && now - s.told >= 500) { s.told = now; log("missile: flew at %.0f m/s, wanted %.0f, top speed %.0f (the game's %.0f), %.0f m to go", is, want, top, g_top, left); }
        }
        if (!s.mine || !target || !targetHandle || s.target != targetHandle) continue;
        const float d = dist(pos, *target);
        if (!s.sampleAt || now - s.sampleAt > 1000) { s.sampleD = d; s.sampleAt = now; }  // first look, or you locked another in between
        else if (now - s.sampleAt >= 250) {
            const float v = (std::max)((s.sampleD - d) * 1000.f / float(now - s.sampleAt), 0.f);
            s.closing = s.closing < 0.f ? v : s.closing + (v - s.closing) * 0.4f;
            s.sampleD = d; s.sampleAt = now;
        }
    }
    if (!cruising) lowerAll();
}
// Seconds until the first missile you fired at the locked target reaches it, < 0: none on its way. One that went past it no longer
// closes in and leaves the place to the next.
float hitsIn(uint32_t targetHandle, const Vector3& target, ULONGLONG now) {
    const Shot* first = nullptr;
    float speed = 0.f;
    for (const Shot& s : shots) {
        if (!s.handle || !s.mine || !targetHandle || s.target != targetHandle || (first && s.born >= first->born)) continue;
        // still speeding up in its first seconds, when what it does now would say twice the time (28/12/2026)
        const float v = now - s.born < 3000 ? (std::max)(s.closing, s.expect) : s.closing;
        if (v > 30.f) { first = &s; speed = v; }
    }
    return first ? dist(first->last, target) / speed : -1.f;
}
}  // namespace flight

// The middle mouse button, with an aircraft locked: a camera of the game's own that keeps to it, zoomed in, until the button is
// pressed again or the lock is gone. The wheel zooms in and out. Shift held: what the first missile still flying at that aircraft
// sees, over the zoom if it is on. The usual camera turns to it too, so the turret faces it and leaving is no jump.
namespace sight {
const float kZoom = 5.f, kZoomLeast = 2.f, kZoomMost = 30.f;  // times
// The game draws no view narrower than this (a 120 mm lens, seen 28/12/2026 with less asked for), about 3.6 times. Past it the camera
// moves up the line to the aircraft instead, which makes it as large on the screen.
const float kNarrowest = 11.4212f;                            // degrees; the tangent of half of it is 0.1
const float kNearest = 40.f;                                  // m from the aircraft
const float kNotch = 1.25f;                                   // times more for each notch of the wheel
float zoom = kZoom, zoomTo = kZoom;                           // now, and what it is moving to
const ULONGLONG kKeep = 1500;  // ms it stays on an aircraft whose lock is gone: it may only have passed behind something
const float kD2r = 0.0174533f;
int cam = 0;
uintptr_t on = 0;     // the aircraft zoomed in on, 0: no zoom
uintptr_t rideOf = 0;  // the aircraft whose missile you look from, 0: none
Vector3 rideEye{}, rideTo{};
ULONGLONG lockedAt = 0, lastAt = 0, rideAt = 0, rideSaid = 0;
void drop(bool cut) {  // back to the usual camera; a cut from far away, where a move would fly over the map
    if (!cam) return;
    CAM::RENDER_SCRIPT_CAMS(FALSE, cut ? FALSE : TRUE, 250, TRUE, FALSE, 0);
    CAM::DESTROY_CAM(cam, FALSE);
    cam = 0;
}
void close(const char* why) {
    if (on || rideOf) dlog("sight: off, %s", why);
    drop(rideOf != 0);
    on = rideOf = 0;
}
void show(const Vector3& eye, const Vector3& to, float fov, bool cut) {
    const bool fresh = !cam;
    if (fresh) cam = CAM::CREATE_CAMERA(26379945, FALSE);  // the type the game's scripts use
    if (!cam) return;
    CAM::SET_CAM_COORD(cam, eye, FALSE);
    CAM::POINT_CAM_AT_COORD(cam, to);
    CAM::SET_CAM_FOV(cam, fov);
    if (!fresh) return;
    CAM::SET_CAM_ACTIVE(cam, TRUE);
    CAM::RENDER_SCRIPT_CAMS(TRUE, cut ? FALSE : TRUE, 250, TRUE, FALSE, 0);
}
// Turns the usual camera to a point, a part of the way each frame.
void face(const Vector3& to) {
    const Vector3 from = CAM::GET_GAMEPLAY_CAM_COORD(), rot = CAM::GET_GAMEPLAY_CAM_ROT(2);  // radians
    const float x = to.x - from.x, y = to.y - from.y, z = to.z - from.z;
    const float yaw = std::remainder(std::atan2(-x, y) - rot.z, 6.2831853f), pitch = std::atan2(z, std::hypot(x, y)) - rot.x;
    CAM::_0x19A22EB794602C16(CAM::GET_GAMEPLAY_CAM_RELATIVE_HEADING() + yaw * 0.3f, CAM::GET_GAMEPLAY_CAM_RELATIVE_PITCH() + pitch * 0.3f);
}
// Notches of the wheel since the last call, up positive.
int wheel() {
    struct Mouse { uint32_t size; float x, y; BOOL inside; uint32_t buttons; int32_t wheel; } m{sizeof(Mouse)};  // VhMouse
    static const auto get = reinterpret_cast<BOOL (*)(Mouse*)>(GetProcAddress(GetModuleHandleW(L"ViceHook.dll"), "getMouseState"));  // 0.12.0+
    static int32_t seen = 0;
    static bool known = false;
    if (!get || !get(&m)) { known = false; return 0; }
    if (!known) { known = true; seen = m.wheel; }
    const int n = (m.wheel - seen) / 120;
    seen += n * 120;
    return n;
}
// The missile's view. false: none to show.
const ULONGLONG kLinger = 1000;  // ms it stays where the missile ended
const float kRideFov = 50.f;
bool ride(uintptr_t locked, bool held, ULONGLONG now) {
    const uintptr_t of = locked ? locked : rideOf;
    Vector3 to{}, pos{}, vel{};
    if (held && of && game::alive(of) && game::posOf(of, to) && flight::oldest(handleOf(of), pos, vel)) {
        const float x = to.x - pos.x, y = to.y - pos.y, z = to.z - pos.z, d = std::sqrt(x * x + y * y + z * z);
        const float v = std::sqrt(vel.x * vel.x + vel.y * vel.y + vel.z * vel.z);
        // Ahead of its nose, by what it flies until the frame is drawn too, or it would jump in and out of the picture. In the last
        // metres the camera stays back, to see it hit.
        const float ahead = (std::min)(v * 0.03f + 6.f, d - 30.f), k = v > 1.f ? ahead / v : 0.f;
        rideEye = pos;
        rideEye.x += vel.x * k; rideEye.y += vel.y * k; rideEye.z += vel.z * k;
        rideTo = to;
        if (!rideOf) { rideSaid = 0; dlog("ride: on, the missile %.0f m from the aircraft", d); }
        rideOf = of;
        rideAt = now;
        if (g_dev && now - rideSaid >= 1000) {
            float sx = -1.f, sy = -1.f;
            project(to, sx, sy);
            log("ride: %.0f m to go, %.0f m/s, the aircraft at %.3f %.3f of the screen", d, v, sx, sy);
            rideSaid = now;
        }
        face(to);
    } else if (rideOf && (!held || now - rideAt > kLinger)) {
        dlog("ride: off, %s", held ? "no missile left" : "let go");
        if (!on) drop(true);
        rideOf = 0;
    }
    if (!rideOf) return false;
    show(rideEye, rideTo, kRideFov, true);
    return true;
}
// Every frame. locked: the aircraft locked, 0: none; missiles: in the APC with its missile turret; keys: the game has your input
void tick(uintptr_t locked, bool missiles, bool keys, ULONGLONG now) {
    static bool was = false;
    const bool down = (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0, press = down && !was && keys;
    was = down;
    const int turned = wheel();
    if (locked || cam) PAD::DISABLE_CONTROL_ACTION(0, 0x9959A6F0, TRUE);  // INPUT_LOOK_BEHIND, the same button
    // the wheel is the zoom's here: it must not change the weapon or the radio station
    if (cam) for (const Hash h : {0x889A626Fu, 0x24E94299u, 0xC0D874E5u, 0x0C97BAC7u, 0xD0842EDFu, 0xF78D7337u, 0xFD0F0C2Cu, 0xCC1075A7u, 0x22E0F7E7u, 0x9785CE13u}) PAD::DISABLE_CONTROL_ACTION(0, h, TRUE);
    Vector3 to{};
    const char* over = nullptr;
    if (press && on) over = "the button";
    else if (press && locked) {
        on = locked;
        lastAt = now;
        zoom = zoomTo = kZoom;
        dlog("sight: on");
    }
    if (locked && locked == on) lockedAt = now;
    if (on && !over) over = now - lockedAt > kKeep ? "the lock is gone" : !game::alive(on) || !game::posOf(on, to) ? "the aircraft is gone" : nullptr;
    if (over) {
        dlog("sight: off, %s", over);
        on = 0;
        if (!rideOf) drop(false);
    }
    if (turned && keys && on && !rideOf) zoomTo = (std::min)((std::max)(zoomTo * std::pow(kNotch, float(turned)), kZoomLeast), kZoomMost);
    if (ride(locked, missiles && keys && (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0, now) || !on) return;
    face(to);
    const Vector3 from = CAM::GET_GAMEPLAY_CAM_COORD();
    float fov = CAM::GET_GAMEPLAY_CAM_FOV();
    if (!(fov > 10.f && fov < 120.f)) fov = 50.f;
    zoom += (zoomTo - zoom) * (1.f - std::exp(-float(now - lastAt) / 80.f));
    lastAt = now;
    const float half = std::tan(fov * 0.5f * kD2r) / zoom, halfLeast = std::tan(kNarrowest * 0.5f * kD2r);
    const float range = dist(from, to), left = (std::min)((std::max)(range * (std::min)(half / halfLeast, 1.f), kNearest), range);
    const float part = range > 1.f ? left / range : 1.f;  // of the way that stays between the two
    Vector3 eye = from;
    eye.x = to.x - (to.x - from.x) * part; eye.y = to.y - (to.y - from.y) * part; eye.z = to.z - (to.z - from.z) * part;
    show(eye, to, 2.f * std::atan((std::max)(half, halfLeast)) / kD2r, false);
}
}  // namespace sight

// Before a reload takes the plugin out, while the game's functions can still be called.
void onUnload() { sight::close("unloading"); }

void scriptMain() {
    g_dev = devFileHere();
    log(g_dev ? "ready " VERSION " (phk.dev found: test keys, diagnostics and hot reload on)" : "ready " VERSION);
    wchar_t flag[4];
    if (g_dev && GetEnvironmentVariableW(L"VICEREDLINE_RELOADED", flag, 4)) {
        SetEnvironmentVariableW(L"VICEREDLINE_RELOADED", nullptr);
        showNotification("ViceRedline: plugins reloaded");
    }
    if (getGameVersion() == 1794606036u) support::join("ViceRedline", VERSION);
    std::vector<Entity> around;
    Entity target{};  // the old scan's pick
    Entity gameLock{}, gameAim{};
    uintptr_t picked = 0;                    // the vehicle locked, as a pointer (0: none)
    uintptr_t lastAimed = 0;
    float pickedAt = 0.f;
    int walked = 0;
    float worstScan = 0.f, worstCheck = 0.f;
    int emptySkipped = 0, wrecksSkipped = 0;
    std::vector<Vector3> lastPos;  // each pool slot's position at the last scan, for "moving"
    ULONGLONG lastScan = 0;
    // A lock is let go at once when its vehicle leaves the view (past kLeave, behind you), is destroyed or goes out of
    // sight. A rival takes a still-good lock over only after beating it for kSwitchAfter (two close vehicles flickered).
    const ULONGLONG kSwitchAfter = 300;
    uintptr_t rival = 0;
    ULONGLONG rivalSince = 0;
    int hiddenSkipped = 0, switches = 0;
    float nearOut = 0.f;          // nearest vehicle in view turned down since the last status line, and why
    const char* nearWhy = "none";
    std::vector<Cand> cands;
    bool fireWas = false;
    ULONGLONG scanned = 0, said = 0;
    ULONGLONG play = 1;  // ms of play, from the game's own timer: the PC's clock goes on while the game is paused
    int timerWas = 0;
    bool apcMissiles = false;  // in the APC with its missile turret, as of the last frame
    for (;;) {
        WAIT(0);
        support::tick();
        {
            const int t = MISC::GET_GAME_TIMER();
            if (timerWas && t > timerWas) play += (std::min)(t - timerWas, 1000);
            timerWas = t;
        }
        const bool draw = drawAllowed(GetTickCount64());
        sight::tick(picked && game::alive(picked) && aircraft(picked) ? picked : 0, apcMissiles, draw, GetTickCount64());
        if (g_dev) {
            hotReloadTick();
            static bool lazerKey = false, apcKey = false, dumpKey = false;
            const bool dumpDown = (GetAsyncKeyState(VK_DIVIDE) & 0x8000) != 0;
            if (dumpDown && !dumpKey) dumpVehicle("numpad /");
            dumpKey = dumpDown;
            const bool lazerDown = (GetAsyncKeyState(VK_SUBTRACT) & 0x8000) != 0, apcDown = (GetAsyncKeyState(VK_MULTIPLY) & 0x8000) != 0;
            if (lazerDown && !lazerKey) {
                if (GetAsyncKeyState(VK_CONTROL) & 0x8000) spawnForTest("lazer", kLazerModel, 400.f, 0.f, 80.f, 0);
                else spawnForTest("ridgway", kRidgwayModel, 0.5f, 8.f, 0.f, 0);  // comes with its weapon, no preset needed
            }
            if (apcDown && !apcKey) { picked = 0; handTargetToGame(0); spawnArmedApc(); }
            lazerKey = lazerDown;
            apcKey = apcDown;
        }
        const ULONGLONG now = GetTickCount64();
        const Ped me = PLAYER::PLAYER_PED_ID();
        if (!ENTITY::DOES_ENTITY_EXIST(me) || !PED::IS_PED_IN_ANY_VEHICLE(me, FALSE, FALSE, FALSE)) {
            sight::close("on foot");
            apcMissiles = false;
            ridgway::restore();
            flight::speed(0);
            flight::restore(flight::kLongMs, now);
            flight::watch(play, nullptr, nullptr, 0, false);
            g_modeKey = false;  // on foot the key does nothing, now or later
            picked = 0;
            handTargetToGame(0);
            continue;
        }
        const Vehicle car = PED::GET_VEHICLE_PED_IS_USING(me, FALSE);
        if (!ENTITY::DOES_ENTITY_EXIST(car) || !game::ready()) continue;
        const uint32_t weapon = vehicleWeapon(me);
        ridgway::tick(weapon, game::pointerOf(me));
        apcMissiles = modelOf(car) == kApcModel && weapon == kApcMissiles;
        flight::tick(game::pointerOf(me), apcMissiles, now);
        flight::restore(flight::kLongMs, now);
        const Vector3 at = ENTITY::GET_ENTITY_COORDS(car, TRUE);
        {
            Vector3 p{};
            const bool on = picked && (!game::poolOk || game::alive(picked)) && game::posOf(picked, p);
            flight::watch(play, &at, on ? &p : nullptr, on ? handleOf(picked) : 0, on && aircraft(picked));
        }
        float fov = CAM::GET_GAMEPLAY_CAM_FOV();
        if (!(fov > 10.f && fov < 120.f)) fov = 50.f;
        const float tanHalf = std::tan(fov * 0.5f * 0.0174533f);
        const uint64_t carModel = modelOf(car);
        const bool inApc = carModel == kApcModel || carModel == kRidgwayModel;  // short-range turret vehicles
        const float reach = inApc ? kAirRange : kRange;
        if (g_dev && now - said >= 3000) {
            said = now;
            log("vehicle %016llX weapon %08X in the air %d, pool %d, vehicles walked %d, locked %d at %.0f m, wanted %d, "
                "worst scan %.1f ms, worst pool check %.1f ms, empty skipped %d, wrecks skipped %d, hidden skipped %d, switches %d, probes %d (seen %d, hidden %d, timed out %d, 0-status frames %d)",
                static_cast<unsigned long long>(modelOf(car)), weapon, ENTITY::IS_ENTITY_IN_AIR(car) != FALSE, game::poolOk,
                walked, picked != 0, pickedAt, PLAYER::GET_PLAYER_WANTED_LEVEL(me), worstScan, worstCheck, emptySkipped, wrecksSkipped, hiddenSkipped, switches, probeStarted,
                probeSeen, probeHidden, probeTimedOut, probeZero);  // wanted: takes the ped
            for (int i = 0; i < game::drvCount; ++i) {
                game::DrvStat& t = game::drvStat[i];
                log("driver place %d: moving hit %d miss %d | parked: both yes %d, field only %d, game only %d, both no %d | game says empty, far: field yes %d no %d",
                    i, t.movedHit, t.movedMiss, t.yy, t.yn, t.ny, t.nn, t.farYes, t.farNo);
            }
            log("seat object (parked vehicles tested): near none %d some %d counted %d | distant none %d some %d counted %d", seatsNone[0], seatsSome[0], seatsCounted[0], seatsNone[1], seatsSome[1], seatsCounted[1]);
            log("nearest in view turned down: %.0f m, %s; sync rays %d (answered %d)", nearOut, nearWhy, syncAsked, syncAnswered);
            syncAsked = syncAnswered = 0;
            nearOut = 0.f; nearWhy = "none";
            worstScan = worstCheck = 0.f;
            emptySkipped = wrecksSkipped = hiddenSkipped = switches = 0;
            probeStarted = probeSeen = probeHidden = probeTimedOut = probeZero = 0;
        }
        if (g_dev) {
            logGameTarget("lock", false, gameLock, at);
            logGameTarget("aim", true, gameAim, at);
        }
        pollProbes(now);
        const bool modeKey = g_modeKey;
        g_modeKey = false;
        if (!locksFrom(carModel, weapon)) {
            if (picked) dlog("drop: weapon %08X does not lock", weapon);
            if (weapon) sight::close("another weapon");  // 0: only for a moment, or no weapon: the lock's own time covers it
            picked = 0;
            handTargetToGame(0);
            continue;
        }
        if (modeKey) {
            g_mode = (g_mode + 1) % kModes;
            const char* const names[kModes] = {"Lock-on: aircraft and ground", "Lock-on: aircraft only", "Lock-on: ground only"};
            showNotification(names[g_mode]);
            dlog("%s", names[g_mode]);
        }
        if (now - scanned >= kScanEvery) {
            scanned = now;
            LARGE_INTEGER t0, t1, hz;
            QueryPerformanceCounter(&t0);
            const uintptr_t own = game::pointerOf(car);
            if (!game::poolOk) {
                std::vector<game::Known> others;  // to check the pool's position against
                for (const Entity& e : managedList([&](Any b) { PED::GET_PED_NEARBY_VEHICLES(me, b); }))
                    if (others.size() < 3 && !(e.a == car.a && e.b == car.b))
                        others.push_back({game::pointerOf(e), ENTITY::GET_ENTITY_COORDS(e, TRUE)});
                game::checkPool(own, at, others);
            }
            if (g_dev) {
                game::calibDriver(own, game::pointerOf(me));
                game::calibDriver(own, handleOf(game::pointerOf(me)));
            }
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&hz);
            const float checkMs = float(t1.QuadPart - t0.QuadPart) * 1000.f / float(hz.QuadPart);
            if (checkMs > worstCheck) worstCheck = checkMs;
            QueryPerformanceCounter(&t0);
            const uintptr_t was = picked;
            const Entity wasTarget = target;
            picked = 0;
            walked = 0;
            // Only vehicles someone is in: moving faster than 1.5 m/s since the last scan, or the game's seat count.
            const float dt = lastScan ? float(now - lastScan) / 1000.f : 0.f;
            lastScan = now;
            cands.clear();
            // The ones in view, each scored by how near the crosshair it is (in vehicle sizes); the best are checked below.
            const uintptr_t aimed = inApc ? gameCandidate() : 0;
            if (aimed != lastAimed) {
                lastAimed = aimed;
                Vector3 p{};
                Spot sp{};
                if (aimed && game::posOf(aimed, p) && spotOf(p, at, sp, reach)) dlog("game candidate: %.0f m, %.2f of the screen from the middle (cheb), picked %d", dist(p, at), sp.cheb, picked == aimed);
                else if (aimed) dlog("game candidate: off screen or unreadable");
            }
            const auto consider = [&](uintptr_t ptr, const Vector3& pos, bool moving, const Entity& e, float closing) {
                if (!modeTakes(aircraft(ptr))) return;
                Spot sp;
                const float d = dist(pos, at);
                const float leave = inApc && d < kHoldNear ? kLeaveNear : kLeave;
                if (!spotOf(pos, at, sp, reach) || sp.cheb > (ptr == aimed ? kCandidateEnter : ptr == was ? leave : kEnter)) return;
                if (inApc && d > (ptr == was ? kApcLeave : kApcRange) && !aircraft(ptr)) return;  // spotOf already stops at reach
                const float size = (std::max)(kBodyRadius / ((std::max)(d, 1.f) * tanHalf), kMinSize);
                float score = sp.off / size + kNearWeight * (std::min)(d, kRange) / kRange;
                if (inApc && closing > 0.f) score *= 1.f - kApproachBonus * (std::min)(closing / kApproachFull, 1.f);  // a threat
                if (ptr == aimed) score *= kCandidateBonus;  // the game's own candidate: where you aim
                if (ptr == was) score *= 0.5f;  // the current lock is sticky
                cands.push_back({ptr, pos, moving, e, score, d});
            };
            if (game::poolOk) {  // every vehicle the game has, at any distance
                const game::Pool& v = game::vehicles;
                if (lastPos.size() != v.cap) lastPos.assign(v.cap, Vector3{});
                for (uint32_t i = 0; i < v.cap; ++i) {
                    if ((*reinterpret_cast<const uint32_t*>(v.flags + i * 4ull) & v.mask) != v.mask) continue;
                    const uintptr_t ptr = v.store + uint64_t(i) * v.size;
                    if (ptr == own) continue;
                    ++walked;
                    Vector3 pos;
                    if (!game::posOf(ptr, pos)) continue;
                    const Vector3 prev = lastPos[i];
                    lastPos[i] = pos;
                    const bool known = dt > 0.f && dt < 1.f && (prev.x != 0.f || prev.y != 0.f);
                    float closing = 0.f;  // m/s towards you
                    if (known) {
                        const float away = dist(pos, at);
                        if (away > 1.f) closing = ((pos.x - prev.x) * (at.x - pos.x) + (pos.y - prev.y) * (at.y - pos.y) + (pos.z - prev.z) * (at.z - pos.z)) / (dt * away);
                    }
                    consider(ptr, pos, known && dist(pos, prev) > 1.5f * dt, Entity{}, closing);
                }
            } else {  // the old scan: lists of the people around and line probes
                around = vehiclesAround(me, car);
                for (const Entity& e : vehiclesAhead(car)) if (!has(around, e)) around.push_back(e);
                if (was && ENTITY::DOES_ENTITY_EXIST(target) && !has(around, target)) around.push_back(target);
                walked = int(around.size());
                for (const Entity& e : around)
                    consider(game::pointerOf(e), ENTITY::GET_ENTITY_COORDS(e, TRUE), ENTITY::GET_ENTITY_SPEED(e) > 1.5f, e, 0.f);
            }
            std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.score < b.score; });
            // The best first: occupied, alive and in sight. Up to eight are tested for sight (two rays each), and the
            // current lock is tested even when it ranks behind, to know whether it may stay.
            bool wasGood = false, wasSeen = true;  // wasSeen: nothing left to learn about the current lock
            for (const Cand& c : cands) if (was && c.ptr == was) wasSeen = false;
            const char* wasWhy = "left the view";
            int tested = 0;
            for (const Cand& c : cands) {
                if (picked && (!was || wasSeen)) break;
                if (tested >= 8) break;
                const bool mine = c.ptr == was;
                const auto out = [&](const char* why) {
                    if (!nearOut || c.d < nearOut) { nearOut = c.d; nearWhy = why; }
                    if (mine) { wasWhy = why; wasSeen = true; }
                };
                occFar = c.d > 150.f;
                occDist = c.d;
                const bool seatCount = c.moving || occupied(c.ptr);
                if (g_dev) game::sampleDriver(c.ptr, c.moving, seatCount, c.d > 150.f);
                if (!seatCount) { ++emptySkipped; out("empty"); continue; }
                if (healthOf(c.ptr) < kMinHealth) { ++wrecksSkipped; out("wreck"); continue; }
                ++tested;
                if (sightNow(c.ptr, c.pos, car, now) != 1) { ++hiddenSkipped; out("hidden"); continue; }
                if (mine) { wasGood = true; wasSeen = true; }
                if (!picked) { picked = c.ptr; target = c.e; }
            }
            // A rival nearer where you look takes a still-good lock over only after kSwitchAfter; a lock that went bad
            // (out of the view, hidden, empty, wrecked) is let go at once.
            if (was && picked != was && wasGood && picked) {
                if (rival != picked) { rival = picked; rivalSince = now; }
                if (now - rivalSince < kSwitchAfter) { picked = was; target = wasTarget; }
            }
            if (picked && picked != was) {
                Vector3 p{};
                if (game::posOf(picked, p)) dlog("lock: vehicle type %d%s at %.0f m", typeOf(picked), aircraft(picked) ? " (aircraft)" : "", dist(p, at));
            }
            if (picked == was) { if (wasGood) rival = 0; } else {
                rival = 0;
                if (was) {
                    ++switches;
                    Vector3 p{};
                    if (picked) game::posOf(picked, p);
                    if (picked) dlog("switch: to a vehicle at %.0f m, the old lock %s", dist(p, at), wasGood ? "beaten" : wasWhy);
                    else dlog("drop: the lock %s", wasWhy);
                }
            }
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&hz);
            const float ms = float(t1.QuadPart - t0.QuadPart) * 1000.f / float(hz.QuadPart);
            if (ms > worstScan) worstScan = ms;
        }
        if (picked) {  // between scans: still in the view and alive, or let go at once
            Vector3 pos{};
            const bool here = game::poolOk ? game::alive(picked) && game::posOf(picked, pos)
                                           : ENTITY::DOES_ENTITY_EXIST(target) && (pos = ENTITY::GET_ENTITY_COORDS(target, TRUE), true);
            Spot sp{};
            if (!here || healthOf(picked) < kMinHealth) { dlog("drop: lock wrecked or gone"); picked = 0; }
            else if (!modeTakes(aircraft(picked))) picked = 0;  // the mode has just changed
            else if (!spotOf(pos, at, sp, reach) || sp.cheb > kLeave) { dlog("drop: lock left the view"); picked = 0; }
            else if (inApc && dist(pos, at) > kApcLeave && !aircraft(picked)) { dlog("drop: too far for this vehicle"); picked = 0; }
            else {
                targetDist = pickedAt = dist(pos, at);
                if (aircraft(picked)) {
                    const float hit = flight::hitsIn(handleOf(picked), pos, play);
                    readout(picked, pos, pickedAt, hit, draw, play);
                    static ULONGLONG told = 0;
                    if (hit >= 0.f && play - told >= 2000) { told = play; dlog("missile: hits in %.1f s", hit); }
                }
            }
        }
        flight::aim(picked, pickedAt, now);
        handTargetToGame(picked);
        {  // red (locked): the game's locked tone, once per lock
            static int lastState = 3;
            const int st = picked ? reticleState() : 3;
            if (st == 2 && lastState != 2) lockedSound(game::pointerOf(me));
            lastState = st;
        }

        const bool shooting = PED::IS_PED_SHOOTING(me) != FALSE;
        if (shooting && !fireWas) dlog("fire: weapon %08X, mod target %d at %.0f m, health %.0f, reticle state %d, launch speed %.0f m/s", weapon,
                                      picked != 0, pickedAt, picked ? healthOf(picked) : 0.f, reticleState(), flight::fastAt ? flight::launch : -1.f);
        fireWas = shooting;
        if (shooting) flight::lastFired = play;
    }
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID exiting) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        g_self = module;
        scriptRegister(module, scriptMain);
        keyboardHandlerRegister(onKey);
        if (const auto onUnloading = reinterpret_cast<void (*)(HMODULE, void (*)())>(
                GetProcAddress(GetModuleHandleW(L"ViceHook.dll"), "unloadHandlerRegister"))) onUnloading(module, onUnload);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (!exiting) {  // unloaded with the game running: the next copy expects the game's own data and code
            pause::release();
            ridgway::restore();
            flight::speed(0);
            flight::restore(0, GetTickCount64());
            flight::lowerAll();
            game::holdKeep(false);
        }
        keyboardHandlerUnregister(onKey);
        scriptUnregister(module);
    }
    return TRUE;
}
