#include "pingcounter.hpp"
#include "modules/ModuleRegistry.hpp"
#include "core/GameHooks.hpp"
#include "core/memory/Hooks.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
using bedrocktools::memory::SignatureId;
namespace offsets = bedrocktools::sdk::offsets;

constexpr std::size_t kGetNetworkStatusSlot = 3;
constexpr std::size_t kStatusCurrentPingOffset = 0x08;
constexpr std::size_t kStatusAveragePingOffset = 0x10;
constexpr std::size_t kPeerNetworkStatusOffset = 0x58;
constexpr long long kNetherNetReadIntervalMs = 250;
constexpr long long kFreshMs = 1500;
constexpr long long kMaxValidPingMs = 10000;

constexpr int kRequestChunkRadiusId = 69;
constexpr long long kProbeIntervalMs = 4000;
constexpr long long kProbeTimeoutMs = 3000;
constexpr long long kProbeSampleFreshMs = 15000;
constexpr std::size_t kProbeSamples = 5;

struct NetworkStatusBuffer { alignas(8) unsigned char data[0x80]; };
using GetNetworkStatusFn = NetworkStatusBuffer (*)(void* peer);
using HandleFn = void (*)(void* self, void* networkId, void* callback, std::shared_ptr<void>& packet);
using SendToServerFn = void* (*)(void*, void*);
using GetPacketSenderFn = void* (*)(void*);
using GetLocalPlayerFn = void* (*)(void*);
using CreatePacketFn = std::shared_ptr<void> (*)(int);

long long nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

bool validPing(long long v) { return v > 0 && v <= kMaxValidPingMs; }

long long pickPing(long long average, long long current) {
    if (validPing(average)) return average;
    if (validPing(current)) return current;
    return -1;
}

bool isFresh(long long stamp, long long now) {
    return stamp != 0 && now - stamp < kFreshMs;
}

std::atomic<int> g_rakPing{-1};
std::atomic<long long> g_rakStamp{0};
std::atomic<int> g_nnPing{-1};
std::atomic<long long> g_nnStamp{0};
std::atomic<long long> g_nnLastRead{0};

std::mutex g_probeMutex;
struct ProbeSample { int ping = 0; long long stamp = 0; };
std::array<ProbeSample, kProbeSamples> g_probeSamples{};
std::size_t g_probeNext = 0;
std::atomic<int> g_chunkRadius{0};
std::atomic<bool> g_probePending{false};
std::atomic<long long> g_probeSentAt{0};
std::atomic<long long> g_probeLastAt{0};

SendToServerFn g_sendToServer = nullptr;
GetPacketSenderFn g_getPacketSender = nullptr;
GetLocalPlayerFn g_getLocalPlayer = nullptr;
CreatePacketFn g_createPacket = nullptr;
bool g_eventSubscribed = false;
}

static void (*_update_orig)(void* _this) = nullptr;
static void (*_nn_update_orig)(void* _peer) = nullptr;
static HandleFn _chunk_radius_orig = nullptr;
static PingCounterModule* g_pingMod = nullptr;

static void _update_hook(void* _this) {
    if (_update_orig) {
        _update_orig(_this);
    }

    if (g_pingMod && g_pingMod->enabled && _this) {
        int avgPing = *(int*)((uintptr_t)_this + offsets::RakNetConnector::mAvgPing);
        if (validPing(avgPing)) {
            g_rakPing.store(avgPing, std::memory_order_release);
            g_rakStamp.store(nowMs(), std::memory_order_release);
        }
    }
}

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
    if (ping < 0) return;

    g_nnPing.store(static_cast<int>(ping), std::memory_order_release);
    g_nnStamp.store(now, std::memory_order_release);
}

static void _chunk_radius_hook(void* self, void* networkId, void* callback, std::shared_ptr<void>& packet) {
    const long long now = nowMs();
    if (_chunk_radius_orig) {
        _chunk_radius_orig(self, networkId, callback, packet);
    }

    if (!g_pingMod || !g_pingMod->enabled || !packet) return;
    const int radius = *reinterpret_cast<const int*>(reinterpret_cast<std::uintptr_t>(packet.get()) + offsets::Packet::Size);
    if (radius > 0 && radius <= 255) g_chunkRadius.store(radius, std::memory_order_release);

    if (!g_probePending.exchange(false, std::memory_order_acq_rel)) return;
    const long long rtt = now - g_probeSentAt.load(std::memory_order_acquire);
    if (rtt <= 0 || rtt > kMaxValidPingMs) return;

    std::lock_guard lock(g_probeMutex);
    g_probeSamples[g_probeNext] = {static_cast<int>(rtt), now};
    g_probeNext = (g_probeNext + 1) % kProbeSamples;
}

static bool passiveValid(long long now) {
    const int rak = g_rakPing.load(std::memory_order_acquire);
    if (rak > 0 && isFresh(g_rakStamp.load(std::memory_order_acquire), now)) return true;
    const int nn = g_nnPing.load(std::memory_order_acquire);
    return nn > 0 && isFresh(g_nnStamp.load(std::memory_order_acquire), now);
}

static int probePing(long long now) {
    std::lock_guard lock(g_probeMutex);
    int best = 0;
    for (const auto& sample : g_probeSamples) {
        if (sample.ping <= 0 || now - sample.stamp > kProbeSampleFreshMs) continue;
        if (best == 0 || sample.ping < best) best = sample.ping;
    }
    return best;
}

static int resolvePing() {
    const long long now = nowMs();
    const int rak = g_rakPing.load(std::memory_order_acquire);
    if (rak > 0 && isFresh(g_rakStamp.load(std::memory_order_acquire), now)) return rak;

    const int nn = g_nnPing.load(std::memory_order_acquire);
    if (nn > 0 && isFresh(g_nnStamp.load(std::memory_order_acquire), now)) return nn;

    return probePing(now);
}

static void sendProbe(void* client) {
    const int radius = g_chunkRadius.load(std::memory_order_acquire);
    if (radius <= 0 || !g_createPacket || !g_sendToServer || !g_getPacketSender) return;
    void* sender = g_getPacketSender(client);
    if (!sender) return;

    std::shared_ptr<void> packet = g_createPacket(kRequestChunkRadiusId);
    if (!packet) return;
    auto* payload = reinterpret_cast<std::byte*>(packet.get()) + offsets::Packet::Size;
    *reinterpret_cast<int*>(payload) = radius;
    *reinterpret_cast<std::uint8_t*>(payload + 4) = static_cast<std::uint8_t>(radius);

    const long long now = nowMs();
    g_probeSentAt.store(now, std::memory_order_release);
    g_probeLastAt.store(now, std::memory_order_release);
    g_probePending.store(true, std::memory_order_release);
    g_sendToServer(sender, packet.get());
}

static void probeTick(void* client) {
    if (!client || !g_pingMod || !g_pingMod->enabled || !g_pingMod->m_activeProbe) return;
    if (g_chunkRadius.load(std::memory_order_acquire) <= 0) return;

    const long long now = nowMs();
    if (passiveValid(now)) {
        g_probePending.store(false, std::memory_order_release);
        return;
    }

    if (g_probePending.load(std::memory_order_acquire)) {
        if (now - g_probeSentAt.load(std::memory_order_acquire) <= kProbeTimeoutMs) return;
        g_probePending.store(false, std::memory_order_release);
    }
    if (now - g_probeLastAt.load(std::memory_order_acquire) < kProbeIntervalMs) return;
    if (g_getLocalPlayer && !g_getLocalPlayer(client)) return;

    sendProbe(client);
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
    if (m_patchTarget || m_nnPatchTarget || m_probePatchTarget) return;
    uintptr_t addr = bedrocktools::memory::resolve(SignatureId::RaknetUpdate);
    if (addr != 0) {
        m_patchTarget = (void*)addr;
    }
    uintptr_t nnAddr = bedrocktools::memory::resolve(SignatureId::WebRtcPeerUpdate);
    if (nnAddr != 0) {
        m_nnPatchTarget = (void*)nnAddr;
    }
    uintptr_t probeAddr = bedrocktools::memory::resolve(SignatureId::ChunkRadiusUpdatedHandle);
    if (probeAddr != 0) {
        m_probePatchTarget = (void*)probeAddr;
    }

    g_sendToServer = reinterpret_cast<SendToServerFn>(bedrocktools::memory::resolve(SignatureId::LoopbackPacketSenderSendToServer));
    g_getPacketSender = reinterpret_cast<GetPacketSenderFn>(bedrocktools::memory::resolve(SignatureId::ClientInstanceGetPacketSender));
    g_getLocalPlayer = reinterpret_cast<GetLocalPlayerFn>(bedrocktools::memory::resolve(SignatureId::ClientInstanceGetLocalPlayer));
    g_createPacket = reinterpret_cast<CreatePacketFn>(bedrocktools::memory::resolve(SignatureId::MinecraftPacketsCreatePacket));

    if (!g_eventSubscribed) {
        g_eventSubscribed = true;
        bedrocktools::events::bus().subscribe<bedrocktools::events::ClientInstanceUpdateEvent>([](auto&) {
            probeTick(bedrocktools::core::gamehooks::clientInstance());
        });
    }
}

void PingCounterModule::applyPatch() {
    if (!m_patched && m_patchTarget) {
        m_patched = bedrocktools::hooks::install(m_patchTarget, (void*)_update_hook, (void**)&_update_orig) != nullptr;
    }
    if (!m_nnPatched && m_nnPatchTarget) {
        m_nnPatched = bedrocktools::hooks::install(m_nnPatchTarget, (void*)_nn_update_hook, (void**)&_nn_update_orig) != nullptr;
    }
    if (!m_probePatched && m_probePatchTarget) {
        m_probePatched = bedrocktools::hooks::install(m_probePatchTarget, (void*)_chunk_radius_hook, (void**)&_chunk_radius_orig) != nullptr;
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
    if (j.contains("m_activeProbe")) m_activeProbe = j["m_activeProbe"].get<bool>();
    if (j.contains("m_size")) m_size = j["m_size"].get<float>();
    if (j.contains("m_background")) m_background = j["m_background"].get<bool>();
    if (j.contains("m_backgroundOpacity")) m_backgroundOpacity = j["m_backgroundOpacity"].get<float>();
}

void PingCounterModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["hudPosX"] = hudPosX;
    j["hudPosY"] = hudPosY;
    j["isHudModule"] = isHudModule;
    j["m_activeProbe"] = m_activeProbe;
    j["m_size"] = m_size;
    j["m_background"] = m_background;
    j["m_backgroundOpacity"] = m_backgroundOpacity;
}
