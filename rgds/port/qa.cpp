#include "qa.h"

#include <Tempest/Log>
#include <algorithm>
#include <arm_acle.h>
#include <cstring>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace Rgds::Qa {
Frame current;
Frame ready;

namespace {
constexpr const char* modes[]  = {"base", "repeat", "logic", "empty", "simple", "noactors", "nostatic", "noread", "nodisplay", "merge", "ui", "trilinear", "lod",
                                "dry", "nowave", "noblend", "noreflection", "nodepth", "noambient", "nosky", "clip", "stash", "plain", "shift", "edge", "swatch", "bilinear", "nearest", "layer", "rows", "texel", "watch", "early"};
constexpr const char* states[] = {"menu", "load", "save", "video", "paused", "play"};
constexpr unsigned block = 10;

Mode parseMode(std::string_view name) {
  auto i = std::find(std::begin(modes), std::end(modes), name);
  if(i==std::end(modes))
    throw std::runtime_error("Invalid QA mode");
  return Mode(i-modes);
  }

const std::vector<Mode>& variants() {
  static const auto list = [] {
    std::vector<Mode> ret;
    if(auto env = std::getenv("RGDS_QA_VARIANTS")) {
      std::string_view s(env);
      while(!s.empty()) {
        const auto i = s.find(',');
        ret.push_back(parseMode(s.substr(0,i)));
        if(i==std::string_view::npos)
          break;
        s.remove_prefix(i+1);
        }
      } else {
      for(unsigned i=0; i<=unsigned(Mode::Lod); ++i)
        ret.push_back(Mode(i));
      }
    if(ret.size()<2 || ret.size()>std::size(modes))
      throw std::runtime_error("Invalid QA variant count");
    return ret;
    }();
  return list;
  }

struct Flip {
  Us id, time;
  uint32_t sequence;
  };
struct Shot {
  Us id;
  std::vector<uint8_t> pixels;
  };

Frame slots[3];
std::vector<Frame> frames;
std::vector<Flip> flips;
std::vector<Shot> shots;
unsigned replay = 0, elapsed = 0, matrix = 0, lastSlot = 0, settle = 0;
Us serial = 0, poll = 0;
bool playing = false;
std::atomic<unsigned> paths{0};

unsigned number(const char* key, unsigned fallback = 0) {
  if(auto s = std::getenv(key))
    return unsigned(std::strtoul(s, nullptr, 10));
  return fallback;
  }

// Two independent CRC streams on the RG DS. Only enabled on replay audits.
__attribute__((target("crc"))) uint64_t pixels(const void* ptr) {
  const auto* src = static_cast<const uint8_t*>(ptr);
  uint32_t a = ~0u, b = ~0u;
  for(size_t off=0; off<640*480*4; off+=16) {
    uint64_t v[2];
    std::memcpy(v,src+off,sizeof(v));
    a = __crc32d(a,v[0]);
    b = __crc32cd(b,v[1]);
    }
  return (uint64_t(~a)<<32) | uint64_t(~b);
  }

Config options() {
  Config c;
  c.slots      = number("RGDS_QA_SLOTS", 3);
  c.durationMs = number("RGDS_QA_MS");
  c.freezeMs   = number("RGDS_QA_POSE");
  c.stepMs     = number("RGDS_QA_STEP", c.freezeMs>0 ? 20 : 0);
  c.flip       = number("RGDS_QA_FLIP")!=0;
  c.gpu        = number("RGDS_QA_GPU", 1)!=0;
  c.segments   = number("RGDS_QA_SEGMENTS")!=0;
  const bool cap45 = number("RGDS_QA_CAP45") != 0;
  const bool cap60 = number("RGDS_QA_CAP60") != 0;
  if(cap45 && cap60)
    throw std::runtime_error("Select only one frame rate");
  c.fpsLimit = cap60 ? panelFps : cap45 ? 45 : 0;
  if(c.slots<2 || c.slots>3 || c.stepMs>100)
    throw std::runtime_error("Invalid QA settings");
  if(auto s = std::getenv("RGDS_QA_MODE"))
    c.mode = parseMode(s);
  if(c.fpsLimit && (std::getenv("RGDS_UNCAPPED") || !c.flip || c.freezeMs || c.stepMs || c.mode != Mode::Base))
    throw std::runtime_error("Frame pacing requires real-time gameplay and page flips");
  return c;
  }
}

const Config& config() {
  static const Config c = options();
  return c;
  }

bool enabled(std::string_view feature) {
  static const auto options = [] {
    const auto env = std::getenv("RGDS_QA_OPT");
    return std::string(",")+(env ? env : "")+",";
    }();
  return options.find(","+std::string(feature)+",")!=std::string::npos;
  }

bool usePrime() {
  return enabled("prime") && config().flip && (std::getenv("RGDS_UNCAPPED") || config().fpsLimit);
  }

void start() {
  const auto& c = config();
  if(c.fpsLimit)
    Tempest::Log::i("QA limit=", c.fpsLimit, " synchronous presentation");
  Tempest::Log::i("QA slots=", c.slots, " flip=", int(c.flip), " gpu=", int(c.gpu),
                  " segments=", int(c.segments), " step=", c.stepMs, " pose=", c.freezeMs,
                  " mode=", modes[int(c.mode)], " uncapped=", int(std::getenv("RGDS_UNCAPPED")!=nullptr));
  if(auto opt = std::getenv("RGDS_QA_OPT"))
    Tempest::Log::i("QA options=", opt);
  if(enabled("audit"))
    Tempest::Log::i("QA actor digest=2 exact poses and waypoint");
  if(c.freezeMs) {
    std::string list;
    for(auto m:variants()) {
      if(!list.empty())
        list += ',';
      list += modes[int(m)];
      }
    Tempest::Log::i("QA variants=", list);
    }
  frames.reserve(12000);
  flips.reserve(9000);
  beginSensors();
  }

void input(Us when) {
  poll = when;
  }

bool finished() {
  if(config().freezeMs>0)
    return matrix>=18*variants().size()*block+config().slots-1;
  const auto drain = config().stepMs*(config().slots-1);
  return config().durationMs>0 && replay>=config().durationMs+drain;
  }

bool frozen() {
  return config().freezeMs>0 && elapsed>=config().freezeMs;
  }

unsigned gameMs() {
  return elapsed;
  }

unsigned replayMs() {
  return replay;
  }

void begin(Us started) {
  current = Frame{};
  sets = {};
  land = {};
  fileReads = {};
  current.id = ++serial;
  current.input = poll;
  current.started = started;
  }

void pathQuery() {
  paths.fetch_add(1,std::memory_order_relaxed);
  }

void simulate(State state, unsigned dt) {
  auto& f = current;
  f.state = state;
  f.paths = paths.exchange(0,std::memory_order_relaxed);
  f.dt = dt;
  if(state==State::Play) {
    static const bool caps = enabled("caps");
    if(!playing && caps) {
      Tempest::Log::i("QA textures live=", textures.live.load(), " bytes=", textures.bytes.load(),
                      " mip_bytes=", textures.mipBytes.load(), " bc_files=", textures.bcFiles.load(),
                      " bc_base_rgba=", textures.bcTopBytes.load());
      }
    if(frozen() && settle<8) {
      ++settle;
      } else if(frozen()) {
      // Rotate the starting point so a variant does not always run first.
      const auto count = unsigned(variants().size());
      const unsigned round = matrix/(count*block);
      f.round = round<18 ? int(round)-2 : -3;
      f.sample = int(matrix%block);
      f.mode = variants()[(matrix/block+round)%count];
      ++matrix;
      } else {
      if(playing) {
        elapsed += dt;
        replay += dt;
        }
      f.mode = config().mode;
      }
    playing = true;
    }
  static const bool menus = enabled("menus");
  const bool paused = menus && playing && f.state==State::Paused;
  if(paused)
    replay += config().stepMs ? config().stepMs : 20;
  f.gameMs = elapsed;
  f.replayMs = replay;
  if((f.state==State::Play || paused) && f.readback()) {
    static const unsigned interval = number("RGDS_QA_SHOT_MS");
    static const bool compare = enabled("pixels");
    f.compare = compare;
    static Us nextShot = number("RGDS_QA_SHOT_START");
    static unsigned scheduled = 0;
    f.capture = f.round==0 && f.sample==int(block)-1;
    if(interval && f.replayMs>=nextShot && scheduled<32) {
      nextShot = f.replayMs+interval;
      f.capture = true;
      ++scheduled;
      }
    }
  }

void submitted(unsigned slot) {
  lastSlot = slot;
  current.slot = slot;
  current.descriptors = sets;
  current.physicsQueries = land;
  current.files = fileReads;
  current.music = musicPeak.exchange(0,std::memory_order_relaxed);
  current.queueBytes = musicCopies.exchange(0,std::memory_order_relaxed);
  current.queueGrows = musicGrows.exchange(0,std::memory_order_relaxed);
  slots[slot] = current;
  }

void bottom(Us duration) {
  slots[lastSlot].bottom = duration;
  }

Frame& previous(unsigned slot) {
  return slots[slot];
  }

void complete(const void* rgba) {
  if(ready.compare && rgba)
    ready.rgbaCrc = pixels(rgba);
  frames.push_back(ready);
  if(!ready.capture || !rgba)
    return;
  auto& shot = shots.emplace_back();
  shot.id = ready.id;
  const auto p = static_cast<const uint8_t*>(rgba);
  shot.pixels.assign(p,p+640*480*4);
  }

void flipped(uint32_t seq, Us time, Us id) {
  flips.push_back({id,time,seq});
  }

void stop() {
  endSensors();
  std::ofstream out("frames.csv");
  out << "id,state,game_ms,dt_ms,mode,round,sample,input,started,logic_end,anim_end,encoded,submitted,"
         "wait_start,waited,copied,present,complete,script,npc,perception,checks,physics,audio,"
         "animation,camera,assistant,bottom,reuse,record,instances,depth,visibility,workers,index,presenter,"
         "part0,part1,part2,part3,clusters,visible,meshlets,actors,batches,triangles,hit,rebuilt,depth_used,"
         "gpu,gpu_prepare,gpu_geometry,gpu_light,gpu_post,gpu_copy,x,y,z,yaw,depth_read,depth_reduce,depth_async,merged,lod,water,ghost,interactive,policy,npcs,near_npcs,prime,capture,water_cull,mobs,asleep,paths,dialog,attack,weapon,hp,actor_state,sets,set_hit,set_saved,replay_ms,focus_id,focus_hp,scan_begin,scan_end,seq0,seq1,ns0,ns1,rgba_crc,instance_bytes,tree_queries,tree_hits,tree_updates,tree_rays,float_queries,float_hits,float_tris,float_rays,commands,ui_paint,ui_mesh,lookup,lookups,vector_fetch,npc_anim,mob_anim,opaque,sections,texel_tris,alpha_tris,water_seen,order,particles,index_wait,index_work,slot,gpu_ticks_start,gpu_ticks_end,music,queue_bytes,queue_grows,retained,saved_cull,early_tris,same_layout\n";
  for(const auto& f:frames) {
    out << f.id << ',' << states[int(f.state)] << ',' << f.gameMs << ',' << f.dt << ',' << modes[int(f.mode)]
        << ',' << f.round << ',' << f.sample << ',' << f.input << ',' << f.started << ',' << f.logicEnd
        << ',' << f.animEnd << ',' << f.encoded << ',' << f.submitted << ',' << f.waitStart << ',' << f.waited
        << ',' << f.copied << ',' << f.present << ',' << f.complete << ',' << f.script << ',' << f.npc
        << ',' << f.perception << ',' << f.checks << ',' << f.physics << ',' << f.audio << ',' << f.animation
        << ',' << f.camera << ',' << f.assistant << ',' << f.bottom << ',' << f.reuse << ',' << f.record
        << ',' << f.instances << ',' << f.depth << ',' << f.visibility << ',' << f.workers << ',' << f.index
        << ',' << f.presenter;
    for(auto part:f.parts)
      out << ',' << part;
    out << ',' << f.clusters << ',' << f.visible << ',' << f.meshlets << ',' << f.actors << ',' << f.batches
        << ',' << f.triangles << ',' << f.hit << ',' << f.rebuilt << ',' << f.depthUsed << ',' << f.gpu
        << ',' << f.prepareGpu << ',' << f.geometryGpu << ',' << f.lightGpu << ',' << f.postGpu << ',' << f.copyGpu
        << ',' << f.x << ',' << f.y << ',' << f.z << ',' << f.yaw
        << ',' << f.depthRead << ',' << f.depthReduce << ',' << f.depthAsync
        << ',' << f.merged << ',' << f.lod << ',' << f.water << ',' << f.ghost
        << ',' << f.interactive << ',' << f.policy << ',' << f.npcs << ',' << f.nearNpcs << ',' << f.prime << ',' << int(f.capture) << ',' << int(f.waterCull) << ',' << f.mobs << ',' << f.asleep
        << ',' << f.paths << ',' << f.dialog << ',' << f.attack << ',' << f.weapon << ',' << f.hp
        << ',' << f.actorState << ',' << f.descriptors.total << ',' << f.descriptors.hit << ',' << f.descriptors.saved
        << ',' << f.replayMs << ',' << f.focusId << ',' << f.focusHp << ',' << f.scanBegin << ',' << f.scanEnd
        << ',' << f.seq0 << ',' << f.seq1 << ',' << f.ns0 << ',' << f.ns1 << ',' << f.rgbaCrc
        << ',' << f.instanceBytes << ',' << f.physicsQueries.treeQueries << ',' << f.physicsQueries.treeHits
        << ',' << f.physicsQueries.treeUpdates << ',' << f.physicsQueries.treeRays << ',' << f.physicsQueries.floatQueries << ',' << f.physicsQueries.floatHits
        << ',' << f.physicsQueries.floatTris << ',' << f.physicsQueries.floatRays << ',' << f.commands
        << ',' << f.uiPaint << ',' << f.uiMesh << ',' << f.files.us << ',' << f.files.count << ',' << f.vectorFetch << ',' << f.npcAnim << ',' << f.mobAnim << ',' << f.opaque << ',' << f.sections << ',' << f.texelTris << ',' << f.alphaTris << ',' << f.waterSeen << ',' << f.order << ',' << f.particles << ',' << f.indexWait << ',' << f.indexWork
        << ',' << f.slot << ',' << f.gpuStart << ',' << f.gpuEnd
        << ',' << f.music << ',' << f.queueBytes << ',' << f.queueGrows << ',' << f.retained << ',' << f.savedCull << ',' << f.earlyTris << ',' << f.sameLayout << '\n';
    }
  out.close();
  std::ofstream drm("flips.csv");
  drm << "id,time,sequence\n";
  for(auto flip:flips)
    drm << flip.id << ',' << flip.time << ',' << flip.sequence << '\n';
  drm.close();
  for(const auto& s:shots) {
    std::ofstream shot("frame-"+std::to_string(s.id)+".rgba", std::ios::binary);
    shot.write(reinterpret_cast<const char*>(s.pixels.data()), std::streamsize(s.pixels.size()));
    }
  Tempest::Log::i("QA frames=", frames.size(), " flips=", flips.size(), " shots=", shots.size(), " saved=", int(out && drm));
  }
}
