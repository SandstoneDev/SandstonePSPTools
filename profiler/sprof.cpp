#include "sprof.hpp"
#include "gesamp_internal.h"

#include <pspgu.h>
#include <pspiofilemgr.h>
#include <pspthreadman.h>
#include <pspsysmem.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

// Optional GE sampler (gesamp.h): gesamp_start fills gesamp_hook, gesamp_stop clears it.

namespace sandstone::prof {
namespace {

constexpr unsigned kMaxDepth = 16;
constexpr unsigned kSummaryFrames = 60;
constexpr unsigned kMaxSignals = 64;
constexpr unsigned kCaptureEvents = 40000;
constexpr unsigned kCaptureFrames = 600;
constexpr unsigned kFirstSignal = 0x7000;
enum EventKind : uint8_t { Zone, Pass, Frame, Phase, Count };

struct Event {
    uint32_t begin, end;
    uint16_t id;
    uint8_t depth, kind;
};
static_assert(sizeof(Event) == 12, "WPRF event layout");

struct Registry {
    const char* zones[kMaxZones] = {};
    const char* passes[kMaxGePasses] = {};
    unsigned zoneCount = 0, passCount = 0;
} labels;

struct ZoneState {
    uint32_t begin, children;
    uint16_t id;
};

struct State {
    bool initialized = false, frameOpen = false, ge = false;
    bool built = false, done = false;
    uint32_t build = 0, frameIndex = 0, t0 = 0, tBuilt = 0, tGe = 0;
    uint64_t idleStart = 0;
    unsigned depth = 0, windowFrames = 0;
    ZoneState stack[kMaxDepth] = {};
    uint32_t counters[CounterCount] = {};
    uint32_t framePass[kMaxGePasses] = {};
    uint32_t frameGeUs = 0;

    uint64_t inc[kMaxZones] = {}, self[kMaxZones] = {}, passes[kMaxGePasses] = {};
    uint64_t sums[CounterCount] = {};
    uint64_t frameUs = 0, buildUs = 0, tailUs = 0, presentUs = 0, geUs = 0, idleUs = 0;
    Summary last;

    char directory[192] = {}, lastPath[224] = {};
    Event* events = nullptr;
    unsigned eventCount = 0, frameFirst = 0, remaining = 0, capturedFrames = 0;
    bool full = false;
};

State g;
volatile unsigned signalCount = 0;
volatile uint16_t signalId[kMaxSignals];
volatile uint32_t signalTime[kMaxSignals], finishTime = 0;
volatile bool sawFinish = false, acceptSignals = false;
// Own alias: some pspsdk releases have no GuCallback typedef; sceGuSetCallback returns void*.
using SprofGuCallback = void (*)(int);
SprofGuCallback previousSignal = nullptr, previousFinish = nullptr;

uint32_t now() { return sceKernelGetSystemTimeLow(); }

uint64_t idleTime()
{
    SceKernelSystemStatus status = {};
    status.size = sizeof(status);
    if (sceKernelReferSystemStatus(&status) < 0) return 0;
    return (static_cast<uint64_t>(status.idleClocks.hi) << 32) | status.idleClocks.low;
}

void onSignal(int id)
{
    if (auto hook = gesamp_hook.note_signal) hook(id);
    const unsigned value = static_cast<unsigned>(id);
    if (value >= kFirstSignal && value < kFirstSignal + kMaxGePasses) {
        const unsigned slot = signalCount;
        if (acceptSignals && slot < kMaxSignals) {
            signalTime[slot] = now();
            signalId[slot] = static_cast<uint16_t>(value - kFirstSignal);
            signalCount = slot + 1;
        }
    } else if (previousSignal) {
        previousSignal(id);
    }
}

void onFinish(int id)
{
    if (auto hook = gesamp_hook.note_finish) hook();
    if (acceptSignals) {
        finishTime = now();
        sawFinish = true;
    }
    if (previousFinish) previousFinish(id);
}

uint16_t intern(const char* name, const char** table, unsigned& size, unsigned capacity)
{
    if (!name || !*name) return kInvalidId;
    for (unsigned i = 0; i < size; ++i)
        if (table[i] == name || std::strcmp(table[i], name) == 0) return static_cast<uint16_t>(i);
    if (size == capacity) return kInvalidId;
    table[size] = name;
    return static_cast<uint16_t>(size++);
}

void record(EventKind kind, uint32_t begin, uint32_t end, uint16_t id, uint8_t depth = 0)
{
    if (!g.remaining) return;
    if (g.eventCount == kCaptureEvents) {
        g.full = true;
        return;
    }
    g.events[g.eventCount++] = {begin, end, id, depth, kind};
}

void publishSummary()
{
    auto& s = g.last;
    const float factor = 0.001f / g.windowFrames;
    s.frameMs = static_cast<float>(g.frameUs) * factor;
    s.buildMs = static_cast<float>(g.buildUs) * factor;
    s.geTailMs = static_cast<float>(g.tailUs) * factor;
    s.presentMs = static_cast<float>(g.presentUs) * factor;
    s.geBusyMs = static_cast<float>(g.geUs) * factor;
    s.cpuLoad = g.frameUs > g.idleUs ? 1.0f - static_cast<float>(g.idleUs) / g.frameUs : 0;
    s.zoneCount = labels.zoneCount;
    s.passCount = labels.passCount;
    for (unsigned i = 0; i < s.zoneCount; ++i) {
        s.zoneName[i] = labels.zones[i];
        s.zoneInclusiveMs[i] = static_cast<float>(g.inc[i]) * factor;
        s.zoneSelfMs[i] = static_cast<float>(g.self[i]) * factor;
        g.inc[i] = g.self[i] = 0;
    }
    for (unsigned i = 0; i < s.passCount; ++i) {
        s.passName[i] = labels.passes[i];
        s.gePassMs[i] = static_cast<float>(g.passes[i]) * factor;
        g.passes[i] = 0;
    }
    for (unsigned i = 0; i < CounterCount; ++i) {
        s.counters[i] = static_cast<float>(g.sums[i]) / g.windowFrames;
        g.sums[i] = 0;
    }
    g.frameUs = g.buildUs = g.tailUs = g.presentUs = g.geUs = g.idleUs = 0;
    g.windowFrames = 0;
}

bool writeExact(SceUID fd, const void* data, unsigned size)
{
    return sceIoWrite(fd, data, size) == static_cast<int>(size);
}

bool writeLabels(SceUID fd, const char* const* names, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        const size_t length = std::strlen(names[i]);
        const auto size = static_cast<uint8_t>(length < 255 ? length : 255);
        if (!writeExact(fd, &size, sizeof(size)) || !writeExact(fd, names[i], size)) return false;
    }
    return true;
}

} // namespace

bool init(const Config& config)
{
    if (g.initialized) return false;
    const size_t length = config.captureDirectory ? std::strlen(config.captureDirectory) : 0;
    if (length >= sizeof(g.directory)) return false;
    if (length) std::memcpy(g.directory, config.captureDirectory, length + 1);
    g.build = config.build;
    g.ge = config.ge;
    if (g.ge) {
        previousSignal = reinterpret_cast<SprofGuCallback>(sceGuSetCallback(GU_CALLBACK_SIGNAL, onSignal));
        previousFinish = reinterpret_cast<SprofGuCallback>(sceGuSetCallback(GU_CALLBACK_FINISH, onFinish));
    }
    g.initialized = true;
    return true;
}

void shutdown()
{
    if (!g.initialized) return;
    acceptSignals = false;
    if (g.ge) {
        sceGuSetCallback(GU_CALLBACK_SIGNAL, previousSignal);
        sceGuSetCallback(GU_CALLBACK_FINISH, previousFinish);
    }
    std::free(g.events);
    g = State{};
}

void beginFrame()
{
    if (!g.initialized || g.frameOpen) return;
    if (auto hook = gesamp_hook.frame_begin) hook();
    signalCount = 0;
    sawFinish = false;
    g.built = g.done = false;
    g.depth = 0;
    g.frameFirst = g.eventCount;
    g.full = false;
    g.frameGeUs = 0;
    std::memset(g.framePass, 0, sizeof(g.framePass));
    std::memset(g.counters, 0, sizeof(g.counters));
    g.idleStart = idleTime();
    g.t0 = now();
    g.frameOpen = true;
    acceptSignals = g.ge;
}

void listBuilt()
{
    if (!g.frameOpen || g.built) return;
    g.tBuilt = now();
    g.built = true;
}

void geDone()
{
    if (!g.frameOpen || g.done) return;
    g.tGe = now();
    g.done = true;
    acceptSignals = false;
    const unsigned n = signalCount;
    const uint32_t finish = sawFinish ? finishTime : g.tGe;
    for (unsigned i = 0; i < n; ++i) {
        const auto id = signalId[i];
        const uint32_t start = signalTime[i];
        const uint32_t end = i + 1 < n ? signalTime[i + 1] : finish;
        const uint32_t elapsed = end - start;
        if (elapsed <= g.tGe - g.t0) {
            g.framePass[id] += elapsed;
            g.frameGeUs += elapsed;
            record(Pass, start, end, id);
        }
    }
    // After the GE finished the frame: closes gesamp's frame and runs its replay probe.
    if (auto hook = gesamp_hook.frame_end) hook();
}

void endFrame()
{
    if (!g.frameOpen) return;
    if (!g.built) listBuilt();
    if (!g.done) geDone();
    const uint32_t end = now();
    const uint64_t idleEnd = idleTime();
    g.frameOpen = false;
    g.frameUs += end - g.t0;
    g.buildUs += g.tBuilt - g.t0;
    if (g.tGe - g.t0 >= g.tBuilt - g.t0) {
        g.tailUs += g.tGe - g.tBuilt;
        g.presentUs += end - g.tGe;
    } else {
        g.presentUs += end - g.tBuilt;
    }

    g.geUs += g.frameGeUs;
    if (g.idleStart && idleEnd >= g.idleStart) g.idleUs += idleEnd - g.idleStart;
    for (unsigned i = 0; i < labels.passCount; ++i) g.passes[i] += g.framePass[i];
    for (unsigned i = 0; i < CounterCount; ++i) g.sums[i] += g.counters[i];

    if (g.remaining) {
        record(Frame, g.t0, end, static_cast<uint16_t>(g.frameIndex));
        record(Phase, g.tBuilt, g.tBuilt, 0);
        record(Phase, g.tGe, g.tGe, 1);
        for (uint16_t i = 0; i < CounterCount; ++i) record(Count, g.counters[i], 0, i);
        if (g.full) {
            g.eventCount = g.frameFirst;
            g.remaining = 0;
            if (!g.capturedFrames) {
                std::free(g.events);
                g.events = nullptr;
            }
        } else {
            ++g.capturedFrames;
            --g.remaining;
        }
    }

    ++g.frameIndex;
    if (++g.windowFrames == kSummaryFrames) publishSummary();
}

uint16_t registerZone(const char* name)
{
    return intern(name, labels.zones, labels.zoneCount, kMaxZones);
}

uint16_t registerPass(const char* name)
{
    return intern(name, labels.passes, labels.passCount, kMaxGePasses);
}

void geMark(uint16_t pass)
{
    if (g.ge && g.frameOpen && !g.done && pass < labels.passCount)
        sceGuSignal(GU_BEHAVIOR_CONTINUE, kFirstSignal + pass);
}

void count(Counter counter, uint32_t amount)
{
    if (g.frameOpen && counter < CounterCount) g.counters[counter] += amount;
}

Scope::Scope(uint16_t id) : frame_(g.frameIndex), active_(g.frameOpen && id < labels.zoneCount)
{
    if (!active_) return;
    if (g.depth < kMaxDepth) g.stack[g.depth] = {now(), 0, id};
    ++g.depth;
}

Scope::~Scope()
{
    if (!active_ || !g.frameOpen || g.frameIndex != frame_ || !g.depth) return;
    if (--g.depth >= kMaxDepth) return;
    const auto& zone = g.stack[g.depth];
    const uint32_t end = now(), elapsed = end - zone.begin;
    g.inc[zone.id] += elapsed;
    if (elapsed >= zone.children) g.self[zone.id] += elapsed - zone.children;
    if (g.depth) g.stack[g.depth - 1].children += elapsed;
    record(Zone, zone.begin, end, zone.id, static_cast<uint8_t>(g.depth));
}

const Summary& summary() { return g.last; }

bool requestCapture(unsigned frames)
{
    if (!g.initialized || g.frameOpen || !g.directory[0] || g.events ||
        !frames || frames > kCaptureFrames) return false;
    g.events = static_cast<Event*>(std::malloc(kCaptureEvents * sizeof(Event)));
    if (!g.events) return false;
    g.lastPath[0] = 0;
    g.eventCount = g.capturedFrames = 0;
    g.remaining = frames;
    return true;
}

bool capturing() { return g.remaining != 0; }
bool captureReady() { return g.events && !g.remaining && g.capturedFrames; }
const char* lastCapturePath() { return g.lastPath; }

bool saveCapture()
{
    if (!captureReady() || g.frameOpen) return false;
    sceIoMkdir(g.directory, 0777);
    char path[sizeof(g.lastPath)] = {};
    SceUID fd = -1;
    for (unsigned i = 0; i < 1000; ++i) {
        std::snprintf(path, sizeof(path), "%s/prof%03u.bin", g.directory, i);
        SceIoStat status;
        if (sceIoGetstat(path, &status) >= 0) continue;
        fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL, 0666);
        break;
    }

    if (fd < 0) return false;
    const uint32_t header[8] = {0x46525057u, 1u, g.build, 0u, labels.zoneCount,
                               labels.passCount, g.eventCount, g.capturedFrames};
    const bool wrote = writeExact(fd, header, sizeof(header)) &&
                       writeLabels(fd, labels.zones, labels.zoneCount) &&
                       writeLabels(fd, labels.passes, labels.passCount) &&
                       writeExact(fd, g.events, g.eventCount * sizeof(Event));
    const bool closed = sceIoClose(fd) >= 0;
    if (!wrote || !closed) {
        sceIoRemove(path);
        return false;
    }

    std::strcpy(g.lastPath, path);
    std::free(g.events);
    g.events = nullptr;
    return true;
}

} // namespace sandstone::prof
