#include "pingcounter.hpp"
#include "modules/ModuleRegistry.hpp"
#include <bedrocktools/memory/Signatures.hpp>
#include "core/memory/Hooks.hpp"
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

// ---- Sumber ping -----------------------------------------------------------------------------
// RakNet   : RakNetConnector::mAvgPing (int, ms). Connector RakNet yang menganggur melaporkan 0 / tidak
//            diperbarui, jadi pada server NetherNet (WebRTC) nilainya tidak valid.
// NetherNet: WebRTCNetworkPeer (LeviLamina: mc/network/WebRTCNetworkPeer.h, NetworkPeer.h).
//
// Layout dihitung ulang untuk Android arm64-v8a (Itanium ABI, LP64). LeviLamina dibuat dari PDB MSVC,
// jadi hanya yang bebas-STL / bebas-ABI yang dipakai apa adanya:
//
//   NetworkPeer::NetworkStatus (semua tipe primitif -> offset sama di MSVC dan arm64):
//     +0x00 mLoad(int)  +0x08 mCurrentPing(i64 ms)  +0x10 mAveragePing(i64 ms)  +0x18 mApproximateMaxBps
//     +0x1C mCurrentPacketLoss  +0x20 mAveragePacketLoss  +0x28 mTotalBytesReceived  +0x30 mTotalBytesSent
//     +0x38 mCurrentBytesSendBuffer  +0x40 mICEState  +0x44 mUsingRelays   sizeof = 0x48
//   WebRTCNetworkPeer (ukuran anggota dari header; shared_ptr=16, variant NetworkID=24 -> sama di libc++):
//     +0x00 vptr  +0x08 mPeer(shared_ptr)  +0x18 mNetherNetConnector(24)  +0x30 mPeerId(24)
//     +0x48 mSessionId  +0x50 mIsLan  +0x58 mNetherNetNetworkStatus(WebRtcNetworkStatus, 80)
//     -> mCurrentPing @0x60, mAveragePing @0x68
//
// Vtable Itanium: destruktor memakai 2 slot (D1, D0) sedangkan MSVC hanya 1, jadi indeks MSVC + 1:
//   [0]~D1 [1]~D0 [2]sendPacket [3]getNetworkStatus [4]update [5]flush [6]isLocal [7]isEncrypted [8]isLan [9]_receivePacket
// getNetworkStatus() mengembalikan struct 0x48 byte -> arm64 memakai x8 sebagai alamat hasil (sret), `this` di x0.
// (diverifikasi dengan clang --target=aarch64-linux-android: getNetworkStatus = vtable+0x18, update = vtable+0x20)
namespace {
using Clock = std::chrono::steady_clock;

constexpr std::size_t kGetNetworkStatusSlot = 3;
constexpr std::size_t kStatusCurrentPingOffset = 0x08;
constexpr std::size_t kStatusAveragePingOffset = 0x10;
constexpr std::size_t kPeerNetworkStatusOffset = 0x58;  // WebRTCNetworkPeer::mNetherNetNetworkStatus
constexpr long long kNetherNetReadIntervalMs = 250;
constexpr long long kFreshMs = 1500;                    // update berhenti -> sumber dianggap tidak aktif
constexpr long long kMaxValidPingMs = 10000;

struct NetworkStatusBuffer { alignas(8) unsigned char data[0x80]; };  // sizeof(NetworkStatus)=0x48; sisa untuk keamanan
using GetNetworkStatusFn = NetworkStatusBuffer (*)(void* peer);

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

bool validPing(long long v) { return v >= 0 && v <= kMaxValidPingMs; }

// average bila sudah terisi (> 0), jika belum pakai ping saat ini.
long long pickPing(long long average, long long current) {
    if (validPing(average) && average > 0) return average;
    if (validPing(current) && current > 0) return current;
    return validPing(average) ? average : -1;
}

std::atomic<int> g_rakPing{-1};
std::atomic<long long> g_rakStamp{0};
std::atomic<int> g_nnPing{-1};
std::atomic<long long> g_nnStamp{0};
std::atomic<long long> g_nnLastRead{0};

bool isFresh(long long stamp, long long now) {
    return stamp != 0 && now - stamp < kFreshMs;
}
}

static void (*_update_orig)(void* _this) = nullptr;
static void (*_nn_update_orig)(void* _peer) = nullptr;
static PingCounterModule* g_pingMod = nullptr;

static void _update_hook(void* _this) {
    if (_update_orig) {
        _update_orig(_this);
    }

    if (g_pingMod && g_pingMod->enabled && _this) {
        int avgPing = *(int*)((uintptr_t)_this + bedrocktools::sdk::offsets::RakNetConnector::mAvgPing);
        if (avgPing >= 0 && avgPing <= kMaxValidPingMs) {
            g_rakPing.store(avgPing, std::memory_order_release);
            g_rakStamp.store(nowMs(), std::memory_order_release);
        }
    }
}

// WebRTCNetworkPeer::update() hanya dipanggil untuk peer NetherNet yang hidup.
// Ping utama dibaca lewat virtual getNetworkStatus(); sebagai pembanding/cadangan dibaca juga langsung
// dari anggota mNetherNetNetworkStatus (+0x58). Bila vcall tidak masuk akal, pakai nilai anggota.
static void _nn_update_hook(void* peer) {
    if (_nn_update_orig) {
        _nn_update_orig(peer);
    }

    if (!peer || !g_pingMod || !g_pingMod->enabled) return;
    const long long now = nowMs();
    if (now - g_nnLastRead.load(std::memory_order_relaxed) < kNetherNetReadIntervalMs) return;
    g_nnLastRead.store(now, std::memory_order_relaxed);

    long long ping = -1;

    auto** vtable = *reinterpret_cast<void***>(peer);
    if (vtable && vtable[kGetNetworkStatusSlot]) {
        const auto status = reinterpret_cast<GetNetworkStatusFn>(vtable[kGetNetworkStatusSlot])(peer);
        ping = pickPing(*reinterpret_cast<const long long*>(status.data + kStatusAveragePingOffset),
                        *reinterpret_cast<const long long*>(status.data + kStatusCurrentPingOffset));
    }
    if (ping < 0) {
        const auto base = reinterpret_cast<std::uintptr_t>(peer) + kPeerNetworkStatusOffset;
        ping = pickPing(*reinterpret_cast<const long long*>(base + kStatusAveragePingOffset),
                        *reinterpret_cast<const long long*>(base + kStatusCurrentPingOffset));
    }
    if (ping < 0) return;  // layout tidak cocok -> abaikan

    g_nnPing.store(static_cast<int>(ping), std::memory_order_release);
    g_nnStamp.store(now, std::memory_order_release);
}

// RakNet bila valid (> 0 dan masih diperbarui), jika tidak NetherNet bila masih hidup, jika tidak 0.
static int resolvePing() {
    const long long now = nowMs();
    const int rak = g_rakPing.load(std::memory_order_acquire);
    if (rak > 0 && isFresh(g_rakStamp.load(std::memory_order_acquire), now)) return rak;

    const int nn = g_nnPing.load(std::memory_order_acquire);
    if (nn >= 0 && isFresh(g_nnStamp.load(std::memory_order_acquire), now)) return nn;

    return 0;
}

static float calcTextWidth(const std::string& text, float size) {
    float width = 0;
    for (char c : text) {
        if (c == 'i' || c == 'l' || c == '1' || c == ':' || c == '.' || c == ' ') width += size * 0.3f;
        else if (c == 'm' || c == 'w' || c == 'M' || c == 'W') width += size * 0.8f;
        else width += size * 0.58f;
    }
    return width;
}

PingCounterModule::PingCounterModule() 
    : Module("Ping Counter", "Displays the server ping on screen.") {
    m_patched = false;
    m_patchTarget = nullptr;
    g_pingMod = this;
}

PingCounterModule::~PingCounterModule() {
    if (g_pingMod == this) g_pingMod = nullptr;
}

void PingCounterModule::onInit() {
    if (m_patchTarget || m_nnPatchTarget) return;
    using bedrocktools::memory::SignatureId;
    uintptr_t addr = bedrocktools::memory::resolve(SignatureId::RaknetUpdate);
    if (addr != 0) {
        m_patchTarget = (void*)addr;
    }
    uintptr_t nnAddr = bedrocktools::memory::resolve(SignatureId::WebRtcPeerUpdate);
    if (nnAddr != 0) {
        m_nnPatchTarget = (void*)nnAddr;
    }
}

void PingCounterModule::applyPatch() {
    if (!m_patched && m_patchTarget) {
        m_patched = bedrocktools::hooks::install(m_patchTarget, (void*)_update_hook, (void**)&_update_orig) != nullptr;
    }
    if (!m_nnPatched && m_nnPatchTarget) {
        m_nnPatched = bedrocktools::hooks::install(m_nnPatchTarget, (void*)_nn_update_hook, (void**)&_nn_update_orig) != nullptr;
    }
}

void PingCounterModule::onEnable() {
    applyPatch();
}

void PingCounterModule::onDisable() {
}

void PingCounterModule::onFrame() {
    if (!enabled) return;

    m_ping = resolvePing();
    std::string text = "Ping: " + std::to_string(m_ping) + " ms";

    std::vector<PLModMenu_DrawCommand> cmds;
    
    float boxW = calcTextWidth(text, m_size) + 12.0f; 
    float boxH = m_size + 8.0f;
    float boxX = hudPosX;
    float boxY = hudPosY;

    if (m_background) {
        PLModMenu_DrawCommand bgCmd = {};
        bgCmd.type = PL_DRAW_RECT_FILLED;
        bgCmd.x = boxX;
        bgCmd.y = boxY;
        bgCmd.w = boxW;
        bgCmd.h = boxH;
        int alpha = (int)(m_backgroundOpacity * 255.0f);
        bgCmd.color = (alpha << 24) | 0x000000;
        cmds.push_back(bgCmd);
    }

    PLModMenu_DrawCommand txtCmd = {};
    txtCmd.type = PL_DRAW_TEXT;
    txtCmd.x = boxX; 
    txtCmd.y = boxY;
    txtCmd.w = boxW;
    txtCmd.h = boxH;
    txtCmd.color = 0xFFFFFFFF; 
    txtCmd.size = m_size;
    txtCmd.text = text.c_str();
    cmds.push_back(txtCmd);

    submitDrawCommands(moduleId, cmds);
}

void PingCounterModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    if (j.contains("hudPosX")) hudPosX = j["hudPosX"].get<float>();
    if (j.contains("hudPosY")) hudPosY = j["hudPosY"].get<float>();
    if (j.contains("isHudModule")) isHudModule = j["isHudModule"].get<bool>();
    if (j.contains("m_size")) m_size = j["m_size"].get<float>();
    if (j.contains("m_background")) m_background = j["m_background"].get<bool>();
    if (j.contains("m_backgroundOpacity")) m_backgroundOpacity = j["m_backgroundOpacity"].get<float>();
}

void PingCounterModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["hudPosX"] = hudPosX;
    j["hudPosY"] = hudPosY;
    j["isHudModule"] = isHudModule;
    j["m_size"] = m_size;
    j["m_background"] = m_background;
    j["m_backgroundOpacity"] = m_backgroundOpacity;
}
