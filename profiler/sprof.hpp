#pragma once

#include <cstdint>

namespace sandstone::prof {

constexpr int kMaxZones = 128;
constexpr int kMaxGePasses = 32;
constexpr uint16_t kInvalidId = 0xFFFF;

enum Counter : uint8_t { Draws, Triangles, Vertices, TextureBinds, CounterCount };

struct Config {
    const char* captureDirectory = nullptr;
    uint32_t build = 0;
    bool ge = false;
};

struct Summary {
    float frameMs = 0;
    float buildMs = 0;
    float geTailMs = 0;
    float presentMs = 0;
    float geBusyMs = 0;
    float cpuLoad = 0;
    unsigned zoneCount = 0;
    unsigned passCount = 0;
    const char* zoneName[kMaxZones] = {};
    const char* passName[kMaxGePasses] = {};
    float zoneInclusiveMs[kMaxZones] = {};
    float zoneSelfMs[kMaxZones] = {};
    float gePassMs[kMaxGePasses] = {};
    float counters[CounterCount] = {};
};

bool init(const Config& config);
void shutdown();

void beginFrame();     // Before update and list construction.
void listBuilt();      // Immediately before sceGuFinish.
void geDone();         // After waiting for the list with sceGuSync.
void endFrame();       // After presenting the frame.

// Labels must outlive the profiler. Register static labels once.
uint16_t registerZone(const char* name);
uint16_t registerPass(const char* name);
void geMark(uint16_t pass);
void count(Counter counter, uint32_t amount = 1);

class Scope {
public:
    explicit Scope(uint16_t zone);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    uint32_t frame_;
    bool active_;
};

const Summary& summary();

// Request and save only between measured frames, from the same thread.
bool requestCapture(unsigned frames);
bool capturing();
bool captureReady();
bool saveCapture();
const char* lastCapturePath();

} // namespace sandstone::prof
