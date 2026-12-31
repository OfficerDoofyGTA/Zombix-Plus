// Zombix Plus by OfficerDoofy: carry more Zombix, and one Zombix heals you completely.
// GTA VI 1.0.2.1, VISE plugin. Where the game keeps an item's record was learned from VISE (MIT).
#include <vise.hpp>
#include <vise_game.hpp>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr char NAME[] = "zombix-plus", VERSION[] = "0.1.2";
constexpr uint32_t ZOMBIX = 0x2D06662Eu;       // CONSUMABLE_POCKET_PILLS_001
constexpr uint32_t CARRIED_SLOT = 0xDFB35A06u; // where the bottles you carry are
constexpr uint32_t BUILD = 0x6AF783D4u;       // the build stamp of 1.0.2.1, the same in every port
constexpr uint64_t RVA_ITEMS = 0x0ABB75A0u, RVA_LOOKUP = 0x03339ED0u;
constexpr uint8_t LOOKUP[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x85, 0xD2, 0x75, 0x19, 0x48, 0x8B, 0x05, 0xC0, 0xD6, 0x87, 0x07};
constexpr uint64_t N_INV_ID = 0x5C09919CEC2DCB5Dull, N_QTY = 0x0368842118780FA2ull, N_HEALTH = 0x158C3F087DC97878ull,
                   N_MAX_HEALTH = 0x17CDB10CB8FF5BE9ull, N_SET_HEALTH = 0x742054EA53D89812ull;

vise::Host g_host{nullptr};
vise_handle_t g_tick{};
int g_limit = 20;
bool g_full = true;
uint64_t g_base = 0, g_where = 0; // the game, and the address of the limit
int64_t g_game_limit = 0;         // what the game had there
bool g_told = false;
double g_clock = 0, g_next_count = 0, g_heal_at = -1;
int64_t g_count = -1;
uint64_t g_who = 0;

void say(const char* fmt, ...) {
    char b[400]; va_list a; va_start(a, fmt); int n = vsnprintf(b, sizeof b, fmt, a); va_end(a);
    if (n > 0) g_host.log(VISE_LOG_INFO, std::string_view(b, size_t(n) < sizeof b ? size_t(n) : sizeof b - 1));
}
bool rd(uint64_t a, void* out, size_t n) {
    SIZE_T got = 0;
    return a > 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(a), out, n, &got) && got == n;
}
bool wr(uint64_t a, const void* in, size_t n) {
    SIZE_T put = 0;
    return a > 0x10000 && WriteProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(a), in, n, &put) && put == n;
}
template <class T> T get(uint64_t a) { T v{}; if (!rd(a, &v, sizeof v)) v = T{}; return v; }

void settings() {
    char path[MAX_PATH]; HMODULE me = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const char*>(&settings), &me)) return;
    DWORD n = GetModuleFileNameA(me, path, sizeof path);
    if (n < 5 || n >= sizeof path) return;
    memcpy(path + n - 4, ".ini", 5);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;
    int v = int(GetPrivateProfileIntA("Zombix", "MaxBottles", g_limit, path));
    g_limit = v < 5 ? 5 : v > 99 ? 99 : v;
    g_full = GetPrivateProfileIntA("Zombix", "FullHeal", 1, path) != 0;
}
// the game's image: by its build stamp (not by its size, native ports have another one) and by the first bytes of the function that reads the item table
void find_game() {
    MEMORY_BASIC_INFORMATION m{};
    uint64_t last = 0;
    for (uint64_t a = 0x10000; VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof m) == sizeof m;) {
        uint64_t b = reinterpret_cast<uint64_t>(m.AllocationBase), next = reinterpret_cast<uint64_t>(m.BaseAddress) + m.RegionSize;
        if (m.State == MEM_COMMIT && b && b != last) {
            last = b;
            uint32_t pe = get<uint16_t>(b) == 0x5A4D ? get<uint32_t>(b + 0x3C) : 0;
            uint8_t got[sizeof LOOKUP];
            if (pe && pe < 0x1000 && get<uint32_t>(b + pe) == 0x4550 && get<uint32_t>(b + pe + 8) == BUILD &&
                rd(b + RVA_LOOKUP, got, sizeof got) && !memcmp(got, LOOKUP, sizeof got)) { g_base = b; break; }
        }
        if (next <= a) break;
        a = next;
    }
}
// the item table: entries of 0x68 bytes, sorted by the item's hash; +0x48 a list of {limit, slot}, +0x50 how many
uint64_t find_limit() {
    uint64_t mgr = get<uint64_t>(g_base + RVA_ITEMS), list = get<uint64_t>(mgr + 0x58);
    int lo = 0, hi = int(get<uint16_t>(mgr + 0x60)) - 1;
    while (list && lo <= hi) {
        int mid = (lo + hi) / 2;
        uint64_t e = list + uint64_t(mid) * 0x68;
        uint32_t key = get<uint32_t>(e);
        if (key < ZOMBIX) lo = mid + 1;
        else if (key > ZOMBIX) hi = mid - 1;
        else {
            uint64_t limits = get<uint64_t>(e + 0x48);
            int n = get<uint16_t>(e + 0x50);
            for (int i = 0; i < n && i < 16; ++i)
                if (get<uint32_t>(limits + i * 16 + 8) == CARRIED_SLOT) return limits + i * 16;
            return 0;
        }
    }
    return 0;
}
void keep_limit() {
    uint64_t at = find_limit();
    if (!at) return;
    int64_t now = get<int64_t>(at), want = g_limit;
    if (now == want) return;
    if (now < 1 || now > 1000) {
        if (!g_told) say("%s: unexpected limit %lld, left alone", NAME, (long long)now);
        g_told = true;
        return;
    }
    if (wr(at, &want, 8)) {
        if (!g_where) g_game_limit = now;
        g_where = at;
        say("%s: carry limit %lld -> %lld", NAME, (long long)now, (long long)get<int64_t>(at));
    } else if (!g_told) {
        g_told = true;
        say("%s: the limit could not be written", NAME);
    }
}
// The game reads a save soon after it starts and cuts what you carry down to the limit it has at that moment. So the limit
// is changed by a thread of our own, as soon as the item table is there and before any save is read.
std::atomic<bool> g_stop{false};
HANDLE g_early = nullptr;
DWORD WINAPI early(void*) {
    const uint64_t start = GetTickCount64();
    find_game();
    while (!g_base && !g_stop && GetTickCount64() - start < 30000) { Sleep(500); find_game(); }
    if (!g_base) { say("%s: this is not GTA VI 1.0.2.1, the carry limit stays as it is", NAME); return 0; }
    bool done = false;
    while (!g_stop) { // and it stays there, in case the game loads the table again
        const uint64_t mgr = get<uint64_t>(g_base + RVA_ITEMS);
        if (get<uint64_t>(mgr + 0x58) && get<uint16_t>(mgr + 0x60) >= 1000) {
            keep_limit();
            const uint64_t at = find_limit();
            done = at && get<int64_t>(at) == g_limit;
        }
        Sleep(done || GetTickCount64() - start > 180000 ? 50 : 1);
    }
    return 0;
}
int64_t carried(const vise::game::NativeInvoker& inv, const vise::NativeHandle& ped, uint64_t& who) {
    auto id = inv.try_call<int32_t>(N_INV_ID, ped);
    if (!id || *id == 0 || *id == -1) return -1;
    who = uint64_t(uint32_t(*id));
    int64_t best = 0;
    for (int f = 0; f < 2; ++f) {
        auto q = inv.try_call<int64_t>(N_QTY, *id, ZOMBIX, f != 0);
        if (q && *q > best && *q < 100000) best = *q;
    }
    return best;
}
void VISE_CALL on_tick(void*, double dt) {
    if (!g_host || !(dt > 0) || dt > 10) return;
    g_clock += dt;
    const vise::game::NativeInvoker inv(g_host);
    if (!inv.ready()) return;
    if (g_clock < g_next_count) return;
    g_next_count = g_clock + 0.1;
    const auto ped = vise::game::Player::local(inv).ped();
    if (!ped.valid()) return;
    uint64_t who = 0;
    int64_t n = carried(inv, ped.handle(), who);
    if (n < 0) return;
    if (who != g_who) { g_who = who; g_count = n; g_heal_at = -1; say("%s: inventory %08X carries %lld", NAME, unsigned(who), (long long)n); return; }
    if (n != g_count) {
        auto h = inv.try_call<int32_t>(N_HEALTH, ped.handle());
        say("%s: bottles %lld -> %lld, health %d", NAME, (long long)g_count, (long long)n, h ? *h : -1);
        if (n == g_count - 1 && g_full) g_heal_at = g_clock + 1.5; // after the game's own part
        g_count = n;
    }
    if (g_heal_at >= 0 && g_clock >= g_heal_at) {
        g_heal_at = -1;
        auto h = inv.try_call<int32_t>(N_HEALTH, ped.handle()), m = inv.try_call<int32_t>(N_MAX_HEALTH, ped.handle());
        if (h && m && *h > 0 && *h < *m) {
            inv.invoke_void(N_SET_HEALTH, ped.handle(), *m, vise::NativeHandle{}, false, false);
            say("%s: healed %d -> %d", NAME, *h, *m);
        }
    }
}
} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    const vise::Host api(host);
    if (const auto st = api.check(); st != VISE_OK) return st;
    if (g_host) return VISE_ERR_ALREADY_REGISTERED;
    if (!api.has_capability("script_tick")) return VISE_ERR_NOT_SUPPORTED;
    if (const auto st = vise::fill_info(info, NAME, VERSION, "OfficerDoofy"); st != VISE_OK) return st;
    g_host = api;
    settings();
    if (const auto st = api.register_tick(&on_tick, nullptr, &g_tick); st != VISE_OK) { g_host = vise::Host{nullptr}; return st; }
    g_stop = false;
    g_early = CreateThread(nullptr, 0, &early, nullptr, 0, nullptr);
    say("%s: v%s loaded, up to %d bottles, full heal %s", NAME, VERSION, g_limit, g_full ? "on" : "off");
    return VISE_OK;
}
VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    if (!g_host || g_host.get() != host) return;
    if (vise_handle_valid(g_tick)) g_host.unregister_tick(g_tick);
    g_stop = true;
    if (g_early) { WaitForSingleObject(g_early, 5000); CloseHandle(g_early); g_early = nullptr; }
    if (g_where && get<int64_t>(g_where) == g_limit) wr(g_where, &g_game_limit, 8);
    g_host = vise::Host{nullptr};
}
