#pragma once

#include "rgds_profile.h"

#if defined(RGDS_QA)
namespace Rgds::Qa {
using Clock = std::chrono::steady_clock;

inline Us micros(Clock::time_point t = Clock::now()) {
  return std::chrono::duration_cast<std::chrono::microseconds>(t.time_since_epoch()).count();
  }

enum class State { Menu, Loading, Saving, Video, Paused, Play };

struct Config {
  unsigned slots = 3;
  unsigned durationMs = 0;
  unsigned freezeMs = 0;
  unsigned stepMs = 0;
  bool flip = false;
  bool gpu = true;
  bool segments = false;
  unsigned fpsLimit = 0;
  Mode mode = Mode::Base;
  };

const Config& config();
bool enabled(std::string_view feature);
bool usePrime();

// Durations and timestamps in microseconds, except for the simulated game clock.
// Actual device-memory requests from Tempest. The allocator can keep one
// block in reserve. Count it until vkFreeMemory, not when a resource dies.
struct DeviceStats {
  std::atomic<Us> bytes{0}, calls{0}, failed{0};
  };
inline DeviceStats deviceMemory;

struct TextureStats {
  std::atomic<Us> live{0}, bytes{0}, mipBytes{0};
  std::atomic<Us> bcFiles{0}, bcTopBytes{0};
  };
inline TextureStats textures;
struct LandStats {
  Us treeQueries = 0, treeHits = 0, treeUpdates = 0, treeRays = 0;
  Us floatQueries = 0, floatHits = 0, floatTris = 0, floatRays = 0;
  };
inline thread_local LandStats land;

struct DescriptorStats {
  Us total = 0, hit = 0, saved = 0;
  };
inline thread_local DescriptorStats sets;
struct FileStats {
  Us us = 0, count = 0;
  };
inline thread_local FileStats fileReads;
inline std::atomic<Us> musicPeak{0}, musicCopies{0}, musicGrows{0};
struct Frame {
  FileStats files;
  DescriptorStats descriptors;
  LandStats physicsQueries;
  Us id = 0, gameMs = 0, dt = 0, replayMs = 0;
  Us scanBegin = 0, scanEnd = 0;
  uint64_t seq0 = 0, seq1 = 0, ns0 = 0, ns1 = 0;
  Us focusId = -1, focusHp = -1;
  State state = State::Menu;
  Mode mode = Mode::Base;
  int round = -1, sample = -1;
  Us input = 0, started = 0, logicEnd = 0, animEnd = 0, encoded = 0, submitted = 0;
  Us waitStart = 0, waited = 0, copied = 0, present = 0, complete = 0;
  Us script = 0, npc = 0, perception = 0, checks = 0, physics = 0, audio = 0;
  Us animation = 0, camera = 0, assistant = 0, bottom = 0, reuse = 0, record = 0;
  Us indexWait = 0, indexWork = 0;
  Us music = 0, queueBytes = 0, queueGrows = 0, retained = 0;
  Us savedCull = 0, earlyTris = 0, sameLayout = 0;
  Us particles = 0, order = 0, interactive = 0, policy = 0, npcs = 0, nearNpcs = 0, mobs = 0, asleep = 0;
  Us paths = 0, dialog = 0, attack = 0, weapon = 0, hp = 0;
  uint64_t actorState = 0;
  Us depthRead = 0, depthReduce = 0, depthAsync = 0;
  Us instanceBytes = 0, commands = 0;
  Us uiPaint = 0, uiMesh = 0, vectorFetch = 0;
  Us texelTris = 0, alphaTris = 0, waterSeen = -1;
  Us npcAnim = 0, mobAnim = 0, opaque = 0, sections = 0;
  Us instances = 0, depth = 0, visibility = 0, workers = 0, index = 0, presenter = 0;
  std::array<Us, 4> parts = {};
  Us clusters = 0, visible = 0, meshlets = 0, actors = 0, batches = 0, triangles = 0;
  Us hit = 0, rebuilt = 0, depthUsed = 0, merged = 0, lod = 0, water = 0, ghost = 0;
  WaterCull waterCull = WaterCull::Off;
  unsigned slot = 0;
  uint64_t gpuStart = 0, gpuEnd = 0;
  Us gpu = -1, prepareGpu = -1, geometryGpu = -1, lightGpu = -1, postGpu = -1, copyGpu = -1;
  Us x = 0, y = 0, z = 0, yaw = 0;
  std::array<float, 3> focus = {};
  bool hasFocus = false;
  bool capture = false, compare = false;
  uint64_t rgbaCrc = 0;
  int prime = -1;
  bool needsPixels() const { return readback() && (prime<0 || capture || compare); }
  bool draw() const { return mode!=Mode::Logic && mode!=Mode::Empty; }
  bool readback() const { return draw() && mode!=Mode::NoRead; }
  bool display() const { return readback() && mode!=Mode::NoDisplay; }
  };

extern Frame current;
extern Frame ready;
void start();
void stop();
void input(Us when);
bool finished();
bool frozen();
unsigned gameMs();
unsigned replayMs();
void begin(Us started);
void simulate(State state, unsigned dt);
void submitted(unsigned slot);
void bottom(Us duration);
Frame& previous(unsigned slot);
void complete(const void* rgba);
void flipped(uint32_t seq, Us time, Us id);
void pathQuery();
void beginSensors();
void endSensors();
}
#endif
