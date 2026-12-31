#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string_view>

// The game and the instrumented build use the same renderer and physics code.
// Only the instrumented build can change the feature set at runtime.
namespace Rgds::Qa {
using Us = int64_t;
inline constexpr unsigned panelFps = 60;

enum class Mode { Base, Repeat, Logic, Empty, Simple, NoActors, NoStatic, NoRead, NoDisplay, Merge, Ui, Trilinear, Lod, Dry, NoWave, NoBlend, NoReflection, NoDepth, NoAmbient, NoSky, Clip, Stash, Plain, Shift, Edge, Swatch, Bilinear, Nearest, Layer, Rows, Texel, Watch, Early };
// Keep the water mode numbers from existing traces.
enum class WaterCull { Off = 0, Clip = 1, Shift = 3, Depth = 5 };

#if defined(RGDS_QA)
inline constexpr auto logPrefix = "QA ";
#else
inline constexpr auto logPrefix = "RGDS ";
#endif
inline bool independentBlend = false;
// Visibility is a cost hint only. Both water paths draw all potentially visible patches.
inline std::atomic<int> wet{-1};

#if !defined(RGDS_QA)
// Native 640x480, 120 m. Keep in sync with the measured candidate in qa45.py.
inline constexpr std::string_view native45[] = {
  "clip", "depthcopy", "async", "prime", "font", "directories",
  "interactive", "prefetch", "cull", "ahead", "bodies", "fixedpose",
  "partial", "plain", "stash", "skin", "balance", "floatbvh",
  "cells", "pencil", "layer", "active", "shift", "watch",
  "duet", "order", "palette", "particles", "upload", "rows",
  "speech", "growth", "early", "sets", "ondemand", "quiet",
  "roster", "park", "movement", "catalog", "stable", "guard",
  "priority", "prefix", "keys", "localtree", "vertical", "borrow",
  "posequeue", "panel", "trio", "rest", "quadland",
  };

consteval bool enabled(std::string_view feature) {
  for(auto item:native45)
    if(item==feature)
      return true;
  return false;
  }

struct Config {
  unsigned slots = 2;
  bool flip = true;
  unsigned fpsLimit = panelFps;
  };

inline constexpr Config config() { return {}; }

inline bool usePrime() {
  return enabled("prime") && !std::getenv("RGDS_HEADLESS") && !std::getenv("RGDS_CAPTURE");
  }

// No replay, frame statistics, timestamps or sensor sampling in the shipping build.
struct Frame {
  static constexpr Mode mode = Mode::Base;
  WaterCull waterCull = WaterCull::Off;
  bool water = false, ghost = false, hit = false;
  unsigned merged = 0;
  int prime = -1;
  bool gameplay = false;
  bool needsPixels() const { return prime<0; }
  };

inline Frame current, ready;
#else
struct Frame;
#endif

void armGpu(unsigned slot);
void readGpu(Frame& frame, unsigned slot);
void stopGpu();
}
