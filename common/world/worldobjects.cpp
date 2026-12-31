#include "worldobjects.h"
#if defined(RGDS)
#include "qa.h"
#include "world/waypoint.h"
#include <bit>
namespace Qa = Rgds::Qa;
#endif

#include "game/serialize.h"
#include "world/objects/itemtorchburning.h"
#include "world/objects/item.h"
#include "world/objects/npc.h"
#include "world/objects/interactive.h"
#include "world/objects/vob.h"
#include "world/collisionzone.h"
#include "world/triggers/cscamera.h"
#include "world/triggers/pfxcontroller.h"
#include "world/triggers/triggerworldstart.h"
#include "world/triggers/abstracttrigger.h"
#include "world.h"
#include "utils/workers.h"
#include "utils/dbgpainter.h"
#include "gothic.h"

#include <Tempest/Painter>
#include <Tempest/Application>
#include <Tempest/Log>

using namespace Tempest;

int32_t WorldObjects::MobStates::stateByTime(gtime t) const {
  t = t.timeInDay();
  for(size_t i=routines.size(); i>0; ) {
    --i;
    if(routines[i].time<=t) {
      return routines[i].state;
      }
    }
  if(routines.size()>0)
    return routines.back().state;
  return 0;
  }

void WorldObjects::MobStates::save(Serialize& fout) {
  fout.write(curState,scheme);
  fout.write(uint32_t(routines.size()));
  for(auto& i:routines) {
    fout.write(i.time,i.state);
    }
  }

void WorldObjects::MobStates::load(Serialize& fin) {
  fin.read(curState,scheme);
  uint32_t sz=0;
  fin.read(sz);
  routines.resize(sz);
  for(auto& i:routines) {
    fin.read(i.time,i.state);
    }
  }

WorldObjects::SearchOpt::SearchOpt(float rangeMin, float rangeMax, float azi, float elevDo, float elevUp,
                                   TargetCollect collectAlgo, TargetType collectType, WorldObjects::SearchFlg flags)
  :rangeMin(rangeMin), rangeMax(rangeMax), azi(azi), elevDo(elevDo), elevUp(elevUp),
   collectAlgo(collectAlgo), collectType(collectType), flags(flags) {
  }

WorldObjects::WorldObjects(World& owner):owner(owner){
  npcNear.reserve(512);
  }

WorldObjects::~WorldObjects() {
  }

void WorldObjects::load(Serialize &fin) {
  {
  uint16_t v = 0;
  fin.setEntry("worlds/",fin.worldName(),"/version");
  fin.read(v);
  fin.setVersion(v);
  }
  itemArr.clear();
  items.clear();

  uint32_t sz = fin.directorySize("worlds/",fin.worldName(),"/npc/");
  npcArr.resize(sz);
  for(size_t i=0; i<sz; ++i)
    npcArr[i] = std::make_unique<Npc>(owner,size_t(-1),"");
  for(size_t i=0; i<npcArr.size(); ++i) {
    npcArr[i]->load(fin,i,"/npc/");
    }

  if(fin.version()>50) {
    sz = fin.directorySize("worlds/",fin.worldName(),"/npc_invalid/");
    npcInvalid.resize(sz);
    for(size_t i=0; i<npcInvalid.size(); ++i)
      npcInvalid[i] = std::make_unique<Npc>(owner,size_t(-1),"");
    for(size_t i=0; i<npcInvalid.size(); ++i)
      npcInvalid[i]->load(fin,i,"/npc_invalid/");
    }

  fin.setEntry("worlds/",fin.worldName(),"/items");
  fin.read(sz);
  for(size_t i=0; i<sz; ++i) {
    auto it = std::make_unique<Item>(owner,fin,Item::T_World);
    itemArr.emplace_back(std::move(it));
    items.add(itemArr.back().get());
    }

  for(auto& i:rootVobs)
    i->loadVobTree(fin);

  fin.setEntry("worlds/",fin.worldName(),"/triggerEvents");
  fin.read(sz);
  triggerEvents.resize(sz);
  for(auto& i:triggerEvents)
    i.load(fin);

  fin.setEntry("worlds/",fin.worldName(),"/routines");
  fin.read(sz);
  routines.resize(sz);
  for(auto& i:routines)
    i.load(fin);

  for(auto& i:interactiveObj)
    i->postValidate();
  for(auto& i:npcArr)
    i->postValidate();
  }

void WorldObjects::save(Serialize &fout) {
  fout.setEntry("worlds/",fout.worldName(),"/version");
  fout.write(Serialize::Version::Current);

  for(size_t i=0; i<npcArr.size(); ++i)
    npcArr[i]->save(fout,i,"/npc/");
  for(size_t i=0; i<npcInvalid.size(); ++i)
    npcInvalid[i]->save(fout,i,"/npc_invalid/");

  fout.setEntry("worlds/",fout.worldName(),"/items");
  fout.write(uint32_t(itemArr.size()));
  for(auto& i:itemArr)
    i->save(fout);

  fout.setEntry("worlds/",fout.worldName(),"/mobsi");
  for(auto& i:rootVobs)
    i->saveVobTree(fout);

  fout.setEntry("worlds/",fout.worldName(),"/triggerEvents");
  fout.write(uint32_t(triggerEvents.size()));
  for(auto& i:triggerEvents)
    i.save(fout);

  fout.setEntry("worlds/",fout.worldName(),"/routines");
  fout.write(uint32_t(routines.size()));
  for(auto& i:routines)
    i.save(fout);
  }

void WorldObjects::tick(uint64_t dt, uint64_t dtPlayer) {
#if defined(RGDS)
#if defined(RGDS_QA)
  const auto npcStart = Qa::micros();
#endif
  static const bool prefetch = Qa::enabled("prefetch");
  static const bool ahead    = Qa::enabled("ahead");
#if defined(RGDS_QA)
  Qa::current.npcs = Qa::Us(npcArr.size());
#endif
#endif
  auto passive=std::move(sndPerc);
  sndPerc.clear();

  bool needSort = false;
#if defined(RGDS)
  static const bool stage = Qa::enabled("stage");
  static const bool order = Qa::enabled("order");
  static const bool roster = Qa::enabled("roster");
  static const bool check = Qa::enabled("check_order");
  if(roster) {
    const auto epoch = Npc::handleEpoch.load(std::memory_order_relaxed);
    // Detect insertion, removal and reordering even if the size is unchanged.
    // Loads or destruction invalidate all entries, including address reuse.
    if(idEpoch!=epoch || idOwners.size()!=npcArr.size() ||
       !std::equal(idOwners.begin(),idOwners.end(),npcArr.begin(),[](const Npc* p, const auto& npc) {
         return p==npc.get();
         })) {
      idEpoch = epoch;
      liveIds.resize(npcArr.size());
      idOwners.resize(npcArr.size());
      for(size_t i=0; i<npcArr.size(); ++i) {
        idOwners[i] = npcArr[i].get();
        liveIds[i] = &npcArr[i]->handle().id;
        }
      }
    if(check) {
      for(size_t i=0; i<npcArr.size(); ++i)
        if(liveIds[i]!=&npcArr[i]->handle().id)
          throw std::logic_error("QA invalid NPC ID pointer");
      }
    }
  auto inverted = [&](size_t first, size_t last) {
    if(roster) {
      for(size_t i=first; i<last; ++i) {
        if(i+16<last)
          __builtin_prefetch(liveIds[i+16]);
        if(*liveIds[i-1]>*liveIds[i])
          return true;
        }
      return false;
      }
    for(size_t i=first; i<last; ++i) {
      if(stage && i+32<last)
        __builtin_prefetch(npcArr[i+32].get());
      if(ahead && i+16<last)
        npcArr[i+16]->prefetchId();
      if(npcArr[i-1]->handle().id>npcArr[i]->handle().id)
        return true;
      }
    return false;
    };
  // IDs can be changed by scripts. Inspect the current values each tick,
  // including the pair across each boundary. Sort and run scripts serially.
  if(order && npcArr.size()>=256) {
    constexpr size_t lanes = 4;
    bool result[lanes] = {};
    const auto pairs = npcArr.size()-1;
    Workers::parallelTasks(lanes,[&](size_t i) {
      result[i] = inverted(1+pairs*i/lanes,1+pairs*(i+1)/lanes);
      });
    for(auto r:result)
      needSort |= r;
    if(check && needSort!=(!std::is_sorted(npcArr.begin(),npcArr.end(),[](const auto& a,const auto& b) {
         return a->handle().id<b->handle().id;
         })))
      throw std::logic_error("QA NPC order differs from serial check");
    } else {
    needSort = inverted(1,npcArr.size());
    }
#if defined(RGDS_QA)
  Qa::current.order = Qa::micros()-npcStart;
#endif
#else
  for(size_t i=1; i<npcArr.size(); ++i) {
    auto& a = npcArr[i-1];
    auto& b = npcArr[i-0];
    if(a->handle().id>b->handle().id) {
      needSort = true;
      break;
      }
    }
#endif

  if(needSort) {
    std::sort(npcArr.begin(),npcArr.end(),[](std::unique_ptr<Npc>& a, std::unique_ptr<Npc>& b){
      return a->handle().id<b->handle().id;
      });
    }

  auto       camera  = Gothic::inst().camera();
  const bool freeCam = (camera!=nullptr && camera->isFree());
  const auto pl      = owner.player();
  for(size_t i=0; i<npcArr.size(); ++i) {
#if defined(RGDS)
    static const bool movement = Qa::enabled("movement");
    if(movement) {
      if(i+14<npcArr.size())
        npcArr[i+14]->prefetchTickPointers();
      if(i+6<npcArr.size())
        npcArr[i+6]->prefetchTickData();
      } else if(prefetch && i+6<npcArr.size())
      npcArr[i+6]->prefetchTick();
#endif
    auto& npc = *npcArr[i];
    uint64_t d = (pl==&npc ? dtPlayer : dt);
    if(freeCam && pl==&npc)
      continue;
    npc.tick(d);
    }
#if defined(RGDS_QA)
  Qa::current.npc += Qa::micros()-npcStart;
#endif

  for(auto& i:routines) {
    auto s = i.stateByTime(owner.time());
    if(s!=i.curState) {
      setMobState(i.scheme,s);
      i.curState = s;
      }
    }

  collisionZn.erase(std::remove_if(collisionZn.begin(), collisionZn.end(), [](CollisionZone* b){
    return b==nullptr;
    }), collisionZn.end());

  for(CollisionZone* z:collisionZn)
    z->tick(dt);

#if defined(RGDS)
#if defined(RGDS_QA)
  const auto interactive = Qa::micros();
  Qa::current.mobs = Qa::Us(interactiveObj.size());
#endif
  if(!activeMobs.empty()) {
    static const bool check = Qa::enabled("check_mobs");
    for(size_t i=0; i<interactiveObj.size(); ++i) {
      auto* mob = interactiveObj.begin()[i];
      if(activeMobs[i]) {
        mob->tick(dt);
        } else {
#if defined(RGDS_QA)
        ++Qa::current.asleep;
#endif
        if(check && !mob->canSleep())
          throw std::logic_error("QA stale interactive state");
        }
      }
    } else if(prefetch) {
    for(auto i=interactiveObj.begin(), end=interactiveObj.end(); i!=end; ++i) {
      if(end-i>12)
        i[12]->prefetchTick();
      (*i)->tick(dt);
      }
    } else
#endif
    for(auto& i:interactiveObj)
      i->tick(dt);
#if defined(RGDS_QA)
  Qa::current.interactive += Qa::micros()-interactive;
#endif

  for(auto i:triggersTk)
    i->tick(dt);

  tickTriggers(dt);

  bullets.remove_if([](Bullet& b){
    return b.isFinished();
    });

  for(size_t i=0; i<effects.size();) {
    if(effects[i].timeUntil<owner.tickCount()) {
      effects[i].eff.setActive(false);
      effects[i] = std::move(effects.back());
      effects.pop_back();
      } else {
      effects[i].eff.tick(dt);
      ++i;
      }
    }

#if defined(RGDS_QA)
  const auto policy = Qa::micros();
#endif
  npcNear.clear();
  //const int   PERC_DIST_INTERMEDIAT = 1000;
  const float nearDist              = 3000*3000;
  const float farDist               = 6000*6000;

  auto cpos  = camera!=nullptr ? camera->originLwc() : Vec3();
  auto plPos = pl!=nullptr ? pl->position() : cpos;
#if defined(RGDS)
  static const bool gather = Qa::enabled("posequeue");
  if(gather) {
    poseList.clear();
    poseOwners.clear();
    poseEpoch = Npc::handleEpoch.load(std::memory_order_relaxed);
    }
  for(size_t index=0; index<npcArr.size(); ++index) {
    if(ahead && index+12<npcArr.size())
      npcArr[index+12]->prefetchPolicy();
    auto& i = npcArr[index];
    if(gather) {
      // Only Npc::tick writes deferredMs. Read it with the adjacent AI
      // policy. All other animation tests stay live.
      poseOwners.push_back(i.get());
      if(!i->deferredAnimation())
        poseList.push_back(i.get());
      }
#else
  for(auto& i:npcArr) {
#endif
    float dist = (i->position()-plPos).quadLength();
    if(dist<nearDist){
      npcNear.push_back(i.get());
      if(i.get()!=pl)
        i->setProcessPolicy(NpcProcessPolicy::AiNormal);
      } else
    if(dist<farDist) {
      i->setProcessPolicy(NpcProcessPolicy::AiFar);
      } else {
      i->setProcessPolicy(NpcProcessPolicy::AiFar2);
      }
    // debug
    // if(i.get()!=pl)
    //   i->setProcessPolicy(NpcProcessPolicy::AiFar2);
    }
  tickNear(dt);
#if defined(RGDS_QA)
  Qa::current.policy += Qa::micros()-policy;
  Qa::current.nearNpcs = Qa::Us(npcNear.size());
  static const bool audit = Qa::enabled("audit");
  if(audit) {
    uint64_t state = 14695981039346656037ull;
    const auto add = [&](uint64_t n) { state = (state^n)*1099511628211ull; };
    const auto point = [&](const Vec3& p) {
      add(std::bit_cast<uint32_t>(p.x));
      add(std::bit_cast<uint32_t>(p.y));
      add(std::bit_cast<uint32_t>(p.z));
      };
    for(const auto& npc:npcArr) {
      add(uint32_t(npc->handle().id));
      point(npc->position());
      add(std::bit_cast<uint32_t>(npc->rotation()));
      add(std::bit_cast<uint32_t>(npc->rotationY()));
      add(uint32_t(npc->processPolicy()));
      add(uint32_t(npc->weaponState()));
      add(uint32_t(npc->attribute(ATR_HITPOINTS)));
      add(uint32_t(npc->attribute(ATR_MANA)));
      add(uint32_t(npc->bodyState()));
      add(uint32_t(npc->walkMode()));
      add(npc->stateTime());
      add(npc->target()==nullptr ? 0 : uint32_t(npc->target()->handle().id)+1u);
      const auto* wp = npc->currentWayPoint();
      add(wp!=nullptr);
      if(wp) {
        point(wp->pos);
        add(wp->name.size());
        for(char c:wp->name)
          add(uint8_t(c));
        }
      }
    Qa::current.actorState = state;
    }
#endif
  if(pl==nullptr)
    return;

#if defined(RGDS_QA)
  const auto perception = Qa::micros();
#endif
  for(auto& ptr:npcNear) {
    Npc& i = *ptr;
    if(i.isPlayer() || i.isDead())
      continue;

    const uint64_t percNextTime = i.percNextTime();
    if(percNextTime<=owner.tickCount()) {
#if defined(RGDS_QA)
      ++Qa::current.checks;
#endif
      i.perceptionProcess(*pl);
      }

    if(i.processPolicy()==NpcProcessPolicy::AiNormal) {
      for(auto& r:passive)
        passivePerceptionProcess(r, *ptr, *pl);
      }
    }
#if defined(RGDS_QA)
  Qa::current.perception += Qa::micros()-perception;
#endif
  }

uint32_t WorldObjects::npcId(const Npc *ptr) const {
  if(ptr==nullptr)
    return uint32_t(-1);
  for(size_t i=0;i<npcArr.size();++i)
    if(npcArr[i].get()==ptr)
      return uint32_t(i);
  return uint32_t(-1);
  }

uint32_t WorldObjects::itmId(const void *ptr) const {
  for(size_t i=0;i<itemArr.size();++i)
    if(&itemArr[i]->handle()==ptr)
      return uint32_t(i);
  return uint32_t(-1);
  }

uint32_t WorldObjects::mobsiId(const void* ptr) const {
  uint32_t ret=0;
  for(auto& i:interactiveObj) {
    if(i==ptr)
      return ret;
    ++ret;
    }
  return uint32_t(-1);
  }

Npc* WorldObjects::addNpc(size_t npcInstance, std::string_view at) {
  Npc* npc = new Npc(owner,npcInstance,at);
  if(auto pos = npc->currentTaPoint()) {
    if(pos->isLocked()) {
      auto p = owner.findNextPoint(*pos);
      if(p!=nullptr)
        pos = p;
      }
    npc->setPosition  (pos->position() );
    npc->setDirection (pos->direction());
    npc->attachToPoint(pos);
    npc->updateTransform();
    owner.script().invokeRefreshAtInsert(*npc);
    npcArr.emplace_back(npc);
    } else {
    const auto* sym = owner.script().findSymbol(npcInstance);
    Log::e("addNpc: ", npcInstance, " (", (sym!=nullptr ? sym->name() : "nullptr" ), ") has invalid spawnpoint (", at, ")");
    auto& point = owner.deadPoint();
    npc->attachToPoint(nullptr);
    npc->setPosition(point.position());
    npc->updateTransform();
    npcInvalid.emplace_back(npc);
    }

  return npc;
  }

Npc* WorldObjects::addNpc(size_t npcInstance, const Vec3& pos) {
  auto point = owner.findWayPoint(pos);
  if(point==nullptr) {
    point = owner.findFreePoint(pos, "");
    }

  auto pstr  = point==nullptr ? "" : point->name; // vanilla assign some point to all npc's
  Npc* npc   = new Npc(owner,npcInstance,pstr);
  npc->setPosition  (pos.x,pos.y,pos.z);
  npc->updateTransform();
  owner.script().invokeRefreshAtInsert(*npc);

  npcArr.emplace_back(npc);
  return npc;
  }

Npc* WorldObjects::insertPlayer(std::unique_ptr<Npc> &&npc, std::string_view at) {
  auto pos = owner.findPoint(at);
  if(pos==nullptr) {
    Log::e("insertPlayer: invalid waypoint, using fallback");
    // freemine.zen
    pos = &owner.startPoint();
    }

  if(pos->isLocked()) {
    auto p = owner.findNextPoint(*pos);
    if(p)
      pos=p;
    }
  npc->setPosition  (pos->groundPos  );
  npc->setDirection (pos->direction());
  npc->attachToPoint(pos);
  npc->updateTransform();
  npcArr.emplace_back(std::move(npc));
  return npcArr.back().get();
  }

std::unique_ptr<Npc> WorldObjects::takeNpc(const Npc* ptr) {
  for(size_t i=0; i<npcArr.size(); ++i){
    auto& npc=*npcArr[i];
    if(&npc==ptr){
      auto ret=std::move(npcArr[i]);
      npcArr.erase(npcArr.begin() + int32_t(i));
      return ret;
      }
    }
  return nullptr;
  }

void WorldObjects::removeNpc(Npc& npc) {
  auto ptr = takeNpc(&npc);
  if(ptr==nullptr)
    return;
  auto& point = owner.deadPoint();
  npc.attachToPoint(nullptr);
  npc.setPosition(point.position());
  npc.updateTransform();
  npcRemoved.emplace_back(std::move(ptr));
  }

void WorldObjects::tickNear(uint64_t /*dt*/) {
  for(Npc* i:npcNear) {
    // note collisionZn might be changed by callbacks - need to be careful
    for(size_t r=0; r<collisionZn.size(); ++r) {
      CollisionZone* z = collisionZn[r];
      if(z!=nullptr && z->checkPos(*i))
        z->onIntersect(*i);
      }
    }
  }

void WorldObjects::triggerEvent(const TriggerEvent &e) {
  triggerEvents.push_back(e);
  }

void WorldObjects::tickTriggers(uint64_t /*dt*/) {
  execDelayedEvents();

  auto evt = std::move(triggerEvents);
  triggerEvents.clear();

  for(auto& e:evt)
    owner.execTriggerEvent(e);
  }

void WorldObjects::execDelayedEvents() {
  auto def = std::move(triggersDef);
  triggersDef.clear();
  for(auto i:def) {
    i->processDelayedEvents();
    if(i->hasDelayedEvents())
      triggersDef.push_back(i);
    }
  }

bool WorldObjects::execTriggerEvent(const TriggerEvent& e) {
  bool emitted=false;

  for(auto& i:triggers) {
    auto& t = *i;
    if(t.name()!=e.target)
      continue; // NOTE: trigger name is not unique - more then one trigger can be activated
    t.processEvent(e);
    emitted = true;
    }

  return emitted;
  }

#if defined(RGDS)
bool WorldObjects::updateQueuedPoses(uint64_t dt) {
  // Check all addresses again. Loading and destruction also invalidate
  // pointers when an allocator reuses the address of a previous NPC.
  if(poseEpoch!=Npc::handleEpoch.load(std::memory_order_relaxed) || poseOwners.size()!=npcArr.size() ||
     !std::equal(poseOwners.begin(),poseOwners.end(),npcArr.begin(),
                 [](const Npc* p,const auto& item){ return p==item.get(); })) {
    return false;
    }
  static const bool check = Qa::enabled("check_posequeue");
  if(check) {
    size_t at = 0;
    for(const auto& item:npcArr)
      if(!item->deferredAnimation() && poseList.at(at++)!=item.get())
        throw std::logic_error("QA pose queue order changed");
    if(at!=poseList.size())
      throw std::logic_error("QA pose queue retained a deferred actor");
    }
  if(poseList.empty())
    return true;
  static const bool prep = Qa::enabled("prep");
  std::atomic<size_t> next{0};
  Workers::parallelTasks(std::min<size_t>(4,poseList.size()),[&](size_t) {
    for(;;) {
      const auto first = next.fetch_add(4,std::memory_order_relaxed);
      if(first>=poseList.size())
        break;
      const auto end = std::min(poseList.size(),first+4);
      for(auto i=first; i<end; ++i) {
        if(prep && i+8<poseList.size())
          poseList[i+8]->prefetchAnimation();
        if(prep && i+4<poseList.size())
          poseList[i+4]->prefetchPose();
        poseList[i]->updateAnimation(dt);
        }
      }
    });
  return true;
  }
#endif

void WorldObjects::updateAnimation(uint64_t dt) {
  static bool doAnim=true;
  if(!doAnim)
    return;
  if(dt==0)
    return;
#if defined(RGDS)
#if defined(RGDS_QA)
  const auto start = Qa::micros();
#endif
  static const bool prep = Qa::enabled("prep");
  static const bool gather = Qa::enabled("posequeue");
  if(!gather || !updateQueuedPoses(dt)) {
    Workers::parallelTasks(npcArr,[this,dt](std::unique_ptr<Npc>& i) {
      if(prep) {
        const size_t at = size_t(&i-npcArr.data());
        if(at+16<npcArr.size())
          npcArr[at+16]->prefetchAnimation();
        if(at+8<npcArr.size())
          npcArr[at+8]->prefetchPose();
        }
      i->updateAnimation(dt);
      });
    }
#else
  Workers::parallelTasks(npcArr,[dt](std::unique_ptr<Npc>& i){
    i->updateAnimation(dt);
    });
#endif
#if defined(RGDS)
#if defined(RGDS_QA)
  const auto interactive = Qa::micros();
  Qa::current.npcAnim += interactive-start;
#endif
  if(!quietPoses.empty()) {
    // Only a settled, silent pose without effects, items or overlays can
    // register here. Loading, motion, interaction and any animation request
    // clear the entry in wake(). Keep advancing the original pose clock.
    const auto now = owner.tickCount();
    static const bool check = Qa::enabled("check_pose");
    static const bool rest = Qa::enabled("rest");
#if defined(RGDS_QA)
    if(check && Qa::current.id%500==0) {
      size_t parked = 0, idle = 0;
      for(auto* pose:quietPoses) {
        if(pose && pose->quietMobsi(now,rest)) {
          ++parked;
          if(!pose->hasAnim())
            ++idle;
          }
        }
      Log::i("QA interactive=",quietPoses.size()," parked=",parked," unanimated=",idle);
      }
#endif
    Workers::parallelTasks(quietPoses,[this,now,dt](Pose*& entry) {
      const size_t i = size_t(&entry-quietPoses.data());
      Pose* cached = entry;
      const bool idle = cached && cached->quietMobsi(now,rest);
      if(idle && !check) {
        cached->advanceMobsi(now);
        return;
        }
      entry = nullptr;
      interactiveObj.begin()[i]->updateAnimation(dt);
      if(idle && entry!=cached)
        throw std::logic_error("QA invalid quiet pose");
      });
    } else
#endif
    interactiveObj.parallelFor([dt](Interactive& i){
      i.updateAnimation(dt);
      });
#if defined(RGDS_QA)
  Qa::current.mobAnim += Qa::micros()-interactive;
#endif
  }

bool WorldObjects::isTargeted(Npc& dst) {
  for(auto& i:npcNear) {
    if(isTargetedBy(*i,dst))
      return true;
    }
  return false;
  /*
  std::atomic_flag flg = ATOMIC_FLAG_INIT;
  Workers::parallelFor(npcArr,[&dst,&flg](std::unique_ptr<Npc>& i) {
    if(isTargetedBy(*i,dst))
      flg.test_and_set();
    });
  return flg.test_and_set();
  */
  }

bool WorldObjects::isTargetedBy(Npc& npc, Npc& dst) {
  if(npc.target()!=&dst)
    return false;
  if(npc.processPolicy()!=NpcProcessPolicy::AiNormal || npc.weaponState()==WeaponState::NoWeapon)
    return false;
  if(!npc.isAttack())
    return false;
  return true;
  }

Npc *WorldObjects::findHero() {
  for(auto& i:npcArr){
    if(i->processPolicy()==NpcProcessPolicy::Player)
      return i.get();
    }
  return nullptr;
  }

Npc *WorldObjects::findNpcByInstance(size_t instance, size_t n) {
  for(auto& i:npcArr) {
    if(i->handle().symbol_index()==instance) {
      if(n==0)
        return i.get();
      --n;
      }
    }
  return nullptr;
  }

Item* WorldObjects::findItemByInstance(size_t instance, size_t n) {
  for(auto& i:itemArr) {
    if(i->handle().symbol_index()==instance) {
      if(n==0)
        return i.get();
      --n;
      }
    }
  return nullptr;
  }

void WorldObjects::detectNpcNear(const std::function<void(Npc&)>& f) {
  for(auto& i:npcNear)
    f(*i);
  }

void WorldObjects::detectNpc(const float x, const float y, const float z,
                             const float r, const std::function<void(Npc&)>& f) {
  float maxDist=r*r;
  for(auto& i:npcArr) {
    auto qDist = (i->position()-Vec3(x,y,z)).quadLength();
    if(qDist<maxDist)
      f(*i);
    }
  }

void WorldObjects::detectItem(const float x, const float y, const float z,
                              const float r, const std::function<void(Item&)>& f) {
  float maxDist=r*r;
  for(auto& i:itemArr) {
    auto qDist = (i->position()-Vec3(x,y,z)).quadLength();
    if(qDist<maxDist)
      f(*i);
    }
  }

void WorldObjects::addTrigger(AbstractTrigger* tg) {
  triggers.emplace_back(tg);
  }

void WorldObjects::enableDefTrigger(AbstractTrigger& t) {
  for(auto& i:triggersDef)
    if(i==&t)
      return;
  triggersDef.push_back(&t);
  }

bool WorldObjects::triggerOnStart(bool firstTime) {
  bool ret = false;
  TriggerEvent evt("","",firstTime ? TriggerEvent::T_StartupFirstTime : TriggerEvent::T_Startup);
  for(auto& i:triggers) {
    if(auto ts = dynamic_cast<TriggerWorldStart*>(i)) {
      ts->processEvent(evt);
      ret = true;
      }
    }
  return ret;
  }

void WorldObjects::enableTicks(AbstractTrigger& t) {
  for(auto& i:triggersTk)
    if(i==&t)
      return;
  triggersTk.push_back(&t);
  }

void WorldObjects::disableTicks(AbstractTrigger& t) {
  for(auto& i:triggersTk)
    if(i==&t) {
      i = triggersTk.back();
      triggersTk.pop_back();
      return;
      }
  }

void WorldObjects::setCurrentCs(CsCamera* cs) {
  currentCsCamera = cs;
  }

CsCamera* WorldObjects::currentCs() const {
  return currentCsCamera;
  }

void WorldObjects::enableCollizionZone(CollisionZone& z) {
  collisionZn.push_back(&z);
  }

void WorldObjects::disableCollizionZone(CollisionZone& z) {
  for(auto& i:collisionZn)
    if(i==&z) {
      i = nullptr;
      return;
      }
  }

void WorldObjects::runEffect(Effect&& ex) {
  ex.setBullet(nullptr,owner);

  EffectState e;
  e.eff       = std::move(ex);
  e.timeUntil = owner.tickCount()+e.eff.effectPrefferedTime();
  effects.push_back(std::move(e));
  }

void WorldObjects::stopEffect(const VisualFx& vfx) {
  for(auto& i:npcArr)
    i->stopEffect(vfx);
  }

Item* WorldObjects::addItem(const zenkit::VItem& vob) {
  size_t inst = owner.script().findSymbolIndex(vob.instance);
  Item*  it   = addItem(inst,"");
  if(it==nullptr)
    return nullptr;
  auto m = Tempest::Matrix4x4(vob.rotation.columns[0].x, vob.rotation.columns[1].x, vob.rotation.columns[2].x, vob.position.x,
                              vob.rotation.columns[0].y, vob.rotation.columns[1].y, vob.rotation.columns[2].y, vob.position.y,
                              vob.rotation.columns[0].z, vob.rotation.columns[1].z, vob.rotation.columns[2].z, vob.position.z,
                              0, 0, 0, 1);
  it->setObjMatrix(m);
  return it;
  }

std::unique_ptr<Item> WorldObjects::takeItem(Item &it) {
  for(auto& i:itemArr)
    if(i.get()==&it){
      auto ret=std::move(i);
      i = std::move(itemArr.back());
      itemArr.pop_back();
      items.del(ret.get());
      ret->setPhysicsDisable();
      onItemRemoved(*ret);
      return ret;
      }
  return nullptr;
  }

void WorldObjects::removeItem(Item &it) {
  if(auto ptr=takeItem(it)){
    (void)ptr;
    }
  }

size_t WorldObjects::hasItems(std::string_view tag, size_t itemCls) {
  for(auto& i:interactiveObj)
    if(i->tag()==tag) {
      return i->inventory().itemCount(itemCls);
      }
  return 0;
  }

void WorldObjects::onItemRemoved(const Item& itm) {
  for(auto& i:npcArr)
    i->onWldItemRemoved(itm);
  owner.script().onWldItemRemoved(itm);
  }

Bullet& WorldObjects::shootBullet(const Item& itm, const Vec3& pos, const Vec3& dir, float tgRange, float speed) {
  return implShootBullet(itm, pos, dir, tgRange, speed);
  }

Bullet& WorldObjects::shootBullet(const VisualFx& vfx, const Vec3& pos, const Vec3& dir, float tgRange, float speed) {
  return implShootBullet(vfx, pos, dir, tgRange, speed);
  }

template<class T>
Bullet& WorldObjects::implShootBullet(const T& src, const Vec3& pos, const Vec3& dir, float tgRange, float speed) {
  bullets.emplace_back(owner,src,pos);
  auto& b = bullets.back();

  const float rgnBias = 0.f;
  const float l = dir.length();
  b.setDirection(dir*speed/l);
  b.setTargetRange(tgRange + rgnBias);
  return b;
  }

Item *WorldObjects::addItem(size_t itemInstance, std::string_view at) {
  Item* item = nullptr;
  Tempest::Vec3 pos;
  Tempest::Vec3 dir;
  const WayPoint* waypoint = owner.findPoint(at);

  if(waypoint != nullptr) {
    pos = waypoint->position();
    dir = waypoint->direction();
    }

  item = addItem(itemInstance, pos, dir);
  return item;
  }

Item* WorldObjects::addItem(size_t itemInstance, const Tempest::Vec3& pos) {
  return addItem(itemInstance, pos, {0,0,0});
  }

Item* WorldObjects::addItem(size_t itemInstance, const Tempest::Vec3& pos, const Tempest::Vec3& dir) {
  if(itemInstance==size_t(-1))
    return nullptr;

  std::unique_ptr<Item> ptr{new Item(owner,itemInstance,Item::T_World)};
  auto* it=ptr.get();
  itemArr.emplace_back(std::move(ptr));
  items.add(itemArr.back().get());

  it->setPosition (pos.x, pos.y, pos.z);
  it->setDirection(dir.x, dir.y, dir.z);

  return it;
  }

Item* WorldObjects::addItemDyn(size_t itemInstance, const Tempest::Matrix4x4& pos, size_t ownerNpc) {
  //size_t ItLsTorchburned  = owner.script().findSymbolIndex("ItLsTorchburned");
  size_t ItLsTorchburning = owner.script().findSymbolIndex("ItLsTorchburning");

  if(itemInstance==size_t(-1))
    return nullptr;

  std::unique_ptr<Item> ptr;
  if(itemInstance==ItLsTorchburning)
    ptr.reset(new ItemTorchBurning(owner,itemInstance,Item::T_WorldDyn)); else
    ptr.reset(new Item(owner,itemInstance,Item::T_WorldDyn));

  auto* it=ptr.get();
  it->handle().owner = ownerNpc==size_t(-1) ? 0 : int32_t(ownerNpc);
  itemArr.emplace_back(std::move(ptr));
  items.add(itemArr.back().get());

  it->setObjMatrix(pos);

  return it;
  }

void WorldObjects::addInteractive(Interactive* obj) {
  interactiveObj.add(obj);
#if defined(RGDS)
  static const bool cache = Qa::enabled("interactive");
  if(cache)
    obj->trackTick(activeMobs.emplace_back(1));
  static const bool park = Qa::enabled("park");
  if(park)
    obj->trackAnimation(quietPoses);
#endif
  }

void WorldObjects::addStatic(StaticObj* obj) {
  objStatic.push_back(obj);
  }

void WorldObjects::addRoot(const std::shared_ptr<zenkit::VirtualObject>& vob, bool startup) {
  auto p = Vob::load(nullptr,owner,*vob,(startup ? Vob::Startup : Vob::None) | Vob::Static);
  if(p==nullptr)
    return;
  rootVobs.emplace_back(std::move(p));
  }

void WorldObjects::invalidateVobIndex() {
  items.invalidate();
  interactiveObj.invalidate();
  }

Interactive* WorldObjects::validateInteractive(Interactive *def) {
  return interactiveObj.hasObject(def) ? def : nullptr;
  }

Npc *WorldObjects::validateNpc(Npc *def) {
  if(def==nullptr)
    return nullptr;
  for(auto& i:npcArr)
    if(i.get()==def)
      return def;
  return nullptr;
  }

Item *WorldObjects::validateItem(Item *def) {
  return items.hasObject(def) ? def : nullptr;
  }

bool WorldObjects::testFocusNpc(const Npc &pl, Npc* def, const SearchOpt& opt) {
  if(def && testObj(*def,pl,opt))
    return true;
  return false;
  }

Interactive* WorldObjects::findInteractive(const Npc &pl, Interactive* def, const SearchOpt& opt) {
  def = validateInteractive(def);
  if(def && testObj(*def,pl,opt))
    return def;
  if(owner.view()==nullptr)
    return nullptr;
  if(!bool(opt.collectType&TARGET_TYPE_ALL))
    return nullptr;

  Interactive* ret  = nullptr;
  float        rlen = opt.rangeMax*opt.rangeMax;
  interactiveObj.find(pl.position(),opt.rangeMax,[&](Interactive& n){
    float nlen = rlen;
    if(testObj(n,pl,opt,nlen)){
      rlen = nlen;
      ret  = &n;
      }
    return false;
    });
  return ret;
  }

Npc* WorldObjects::findNpcNear(const Npc& pl, Npc* def, const SearchOpt& opt) {
  def = validateNpc(def);
  if(def) {
    auto xopt  = opt;
    xopt.flags = SearchFlg(xopt.flags | SearchFlg::NoAngle | SearchFlg::NoRay);
    if(def && testObj(*def,pl,xopt))
      return def;
    }
  auto r = findObj(npcNear,pl,opt);
  if(r!=nullptr && (!Gothic::options().hideFocus || !r->isDead() ||
                     r->inventory().iterator(Inventory::T_Ransack).isValid()))
    return r;
  return nullptr;
  }

Item *WorldObjects::findItem(const Npc &pl, Item *def, const SearchOpt& opt) {
  def = validateItem(def);
  if(def && testObj(*def,pl,opt))
    return def;
  if(owner.view()==nullptr)
    return nullptr;
  if(!bool(opt.collectType&(TARGET_TYPE_ALL|TARGET_TYPE_ITEMS)))
    return nullptr;

  Item* ret  = nullptr;
  float rlen = opt.rangeMax*opt.rangeMax;
  items.find(pl.position(),opt.rangeMax,[&](Item& n){
    float nlen = rlen;
    if(testObj(n,pl,opt,nlen)){
      rlen = nlen;
      ret  = &n;
      }
    return false;
    });
  return ret;
  }

void WorldObjects::marchInteractives(DbgPainter &p) const {
  static bool ddraw=false;
  if(!ddraw)
    return;
  for(auto& i:interactiveObj) {
    auto m = p.mvp;
    m.mul(i->transform());

    float x=0,y=0,z=0;
    m.project(x,y,z);

    if(z<0.f || z>1.f)
      continue;

    x = (0.5f*x+0.5f)*float(p.w);
    y = (0.5f*y+0.5f)*float(p.h);

    p.setBrush(Tempest::Color(1,1,1,1));
    p.painter.drawRect(int(x),int(y),1,1);

    i->marchInteractives(p);
    }
  }

void WorldObjects::marchCsCameras(DbgPainter& p) const {
  for(auto& i:triggers)
    if(auto c = dynamic_cast<CsCamera*>(i)) {
      c->debugDraw(p);
      }
  }

void WorldObjects::drawVobBoxNpcNear(DbgPainter& p) const {
  for(auto& i:npcNear)
    i->drawVobBox(p);

  auto camera = Gothic::inst().camera();
  const float nearDist = 3000*3000;
  for(auto& i:interactiveObj) {
    auto bbox = i->bBox();
    auto pos  = (bbox[0]+bbox[1])*0.5f;
    if((pos-camera->originLwc()).quadLength() > nearDist)
      continue;
    i->drawVobBox(p);
    }

  for(auto& i:items) {
    auto pos = i->midPosition();
    if((pos-camera->originLwc()).quadLength() > nearDist)
      continue;
    i->drawVobBox(p);
    }

  for(auto& i:collisionZn) {
    if(i==nullptr)
      continue;
    auto pos = i->position();
    if((pos-camera->originLwc()).quadLength() > nearDist)
      continue;
    i->drawVobBox(p);
    }
  }

Interactive *WorldObjects::availableMob(const Npc &pl, std::string_view dest) {
  const float  dist = MOBSI_SEARCH_DISTANCE;
  Interactive* ret  = nullptr;

  if(auto i = pl.interactive()){
    if(i->checkMobName(dest))
      return i;
    }

  float curDist=dist*dist;
  interactiveObj.find(pl.position(),dist,[&](Interactive& i){
    if(i.isAvailable() && i.checkMobName(dest)) {
      float d = pl.qDistTo(i);
      if(d<curDist){
        ret    = &i;
        curDist = d;
        }
      }
    return false;
    });

  if(ret==nullptr)
    return nullptr;
  return ret;
  }

void WorldObjects::setMobRoutine(gtime time, std::string_view scheme, int32_t state) {
  MobRoutine r;
  r.time  = time;
  r.state = state;

  for(auto& i:routines) {
    if(i.scheme==scheme) {
      i.routines.push_back(r);
      std::sort(i.routines.begin(),i.routines.end(),[](const MobRoutine& l, const MobRoutine& r){
        return l.time<r.time;
        });
      return;
      }
    }
  MobStates st;
  st.scheme = scheme;
  st.routines.push_back(r);
  routines.emplace_back(std::move(st));
  }

void WorldObjects::sendPassivePerc(Npc &self, Npc &other, Npc* victim, Item* itm, int32_t perc) {
  PerceptionMsg m;
  m.what   = perc;
  m.pos    = self.position();
  m.self   = &self;
  m.other  = &other;
  m.victim = victim;
  if(itm!=nullptr)
    m.item   = itm->handle().symbol_index();
  sndPerc.push_back(m);
  }

void WorldObjects::sendImmediatePerc(Npc& self, Npc& other, Npc& victim, Item* itm, int32_t perc) {
  const auto pl = owner.player();
  if(pl==nullptr)
    return;

  PerceptionMsg r;
  r.what   = perc;
  r.pos    = self.position();
  r.self   = &self;
  r.other  = &other;
  r.victim = &victim;
  if(itm!=nullptr)
    r.item   = itm->handle().symbol_index();

  for(auto& ptr:npcNear) {
    passivePerceptionProcess(r, *ptr, *pl);
    }
  }

void WorldObjects::passivePerceptionProcess(PerceptionMsg& msg, Npc& npc, Npc& pl) {
  if(npc.isPlayer() || npc.isDown())
    return;

  if(npc.processPolicy()!=NpcProcessPolicy::AiNormal)
    return;

  if(msg.self==&npc)
    return;

  const float distance = npc.qDistTo(msg.pos);
  const float range    = float(owner.script().percRanges().at(PercType(msg.what), npc.handle().senses_range));

  if(distance > range*range)
    return;

  if(msg.other==nullptr)
    return;

  //NOTE: in vanilla "passive perceptions" are ignoring INpc::senses
  if((msg.what==PERC_ASSESSENTERROOM || msg.what==PERC_ASSESSQUIETSOUND) &&
     ((SensesBit(npc.handle().senses) & SensesBit::SENSE_HEAR)==SensesBit::SENSE_NONE)) {
    //return;
    }

  if(msg.item!=size_t(-1) && msg.other!=nullptr)
    owner.script().setInstanceItem(*msg.other,msg.item);
  npc.perceptionProcess(*msg.other,msg.victim,distance,PercType(msg.what));
  }

void WorldObjects::resetPositionToTA() {
  for(auto& r:routines)
    r.curState = 0;

  for(auto& i:npcInvalid)
    if(i->handlePtr().use_count()>1)
      npcArr.push_back(std::move(i)); else
      npcRemoved.push_back(std::move(i));
  npcInvalid.clear();

  for(auto& i : npcArr) {
    i->attachToPoint(nullptr);
    }

  for(size_t i=0;i<npcArr.size();) {
    auto& n = *npcArr[i];
    if(n.resetPositionToTA()){
      ++i;
      } else {
      npcInvalid.emplace_back(std::move(npcArr[i]));
      npcArr.erase(npcArr.begin()+int(i));

      auto& point = owner.deadPoint();
      auto& npc   = *npcInvalid.back();
      npc.attachToPoint(nullptr);
      npc.setPosition(point.position());
      npc.updateTransform();
      }
    }
  for(auto& i:routines) {
    auto s = i.stateByTime(owner.time());
    i.curState = s;
    }
  for(auto& i:interactiveObj) {
    int32_t state = -1;
    for(auto& r:routines) {
      if(i->schemeName()==r.scheme)
        state = r.curState;
      }
    i->resetPositionToTA(state);
    }
  }

void WorldObjects::setMobState(std::string_view scheme, int32_t st) {
  for(auto& i:rootVobs)
    i->setMobState(scheme,st);
  }

template<class T>
static T& deref(std::unique_ptr<T>& x){ return *x; }

template<class T>
static T& deref(T* x){ return *x; }

template<class T>
static T& deref(T& x){ return x; }

template<class T>
static bool checkFlag(T&,WorldObjects::SearchFlg){ return true; }

static bool checkFlag(Npc& n,WorldObjects::SearchFlg f){
  if(n.handle().no_focus)
    return false;
  if(bool(f&WorldObjects::NoDeath) && n.isDead())
    return false;
  if(bool(f&WorldObjects::NoUnconscious) && n.isUnconscious())
    return false;
  return true;
  }

static bool checkFlag(Interactive& i,WorldObjects::SearchFlg f){
  if(bool(f&WorldObjects::FcOverride) && !i.overrideFocus())
    return false;
  return true;
  }

template<class T>
static bool checkTargetType(T&, TargetType) { return true; }

static bool checkTargetType(Npc& n, TargetType t) {
  return n.isTargetableBySpell(t);
  }

template<class T>
static bool canSee(const Npc&,const T&){ return true; }

static bool canSee(const Npc& pl, const Npc& n){
  return pl.canSeeNpc(n,true);
  }

static bool canSee(const Npc& pl, const Interactive& n){
  return n.canSeeNpc(pl,true);
  }

static bool canSee(const Npc& pl, const Item& n){
  return pl.canSeeItem(n,true);
  }

static Tempest::Vec3 focusPoint(const Npc& n, const Npc&) {
  return n.centerPosition();
  }

static Tempest::Vec3 focusPoint(const Interactive& n, const Npc& pl) {
  return n.nearestPoint(pl);
  }

static Tempest::Vec3 focusPoint(const Item& n, const Npc&) {
  return n.midPosition();
  }

template<class T>
auto WorldObjects::findObj(T &src,const Npc &pl, const SearchOpt& opt) -> typename std::remove_reference<decltype(src[0])>::type {
  typename std::remove_reference<decltype(src[0])>::type ret=nullptr;
  float rlen = opt.rangeMax*opt.rangeMax;
  if(owner.view()==nullptr)
    return nullptr;

  if(opt.collectAlgo==TARGET_COLLECT_NONE || opt.collectAlgo==TARGET_COLLECT_CASTER)
    return nullptr;

  for(auto& n:src){
    float nlen = rlen;
    if(testObj(n,pl,opt,nlen)){
      rlen = nlen;
      ret = n;
      }
    }
  return ret;
  }

template<class T>
bool WorldObjects::testObj(T &src, const Npc &pl, const WorldObjects::SearchOpt &opt) {
  float rlen = opt.rangeMax*opt.rangeMax;
  return testObj(src,pl,opt,rlen);
  }

template<class T>
bool WorldObjects::testObj(T &src, const Npc &pl, const WorldObjects::SearchOpt &opt,float& rlen){
  const float qmax = opt.rangeMax*opt.rangeMax;
  const float qmin = opt.rangeMin*opt.rangeMin;

  auto& npc=deref(src);
  if(reinterpret_cast<void*>(&npc)==reinterpret_cast<const void*>(&pl))
    return false;

  if(!checkFlag(npc,opt.flags))
    return false;
  if(!checkTargetType(npc,opt.collectType))
    return false;

  float l = pl.qDistTo(npc);
  if(l>qmax || l<qmin)
    return false;

  if(!bool(opt.flags&SearchFlg::NoAngle)) {
    const float plAng = pl.rotationRad();
    const float ang   = float(std::cos(double(opt.azi)*M_PI/180.0));
    const auto  pos   = npc.position();
    const auto  dpos  = pos - pl.position();
    const auto  angle = std::atan2(dpos.z,dpos.x);
    if(std::cos(plAng-angle)<ang)
      return false;

    const auto  epos = focusPoint(npc,pl) - pl.centerPosition();
    const float elev = std::atan2(epos.y,std::hypot(epos.x,epos.z))*180.f/float(M_PI);
    if(elev<opt.elevDo || elev>opt.elevUp)
      return false;
    }

  l = std::sqrt(l);
  if(l<rlen && (bool(opt.flags&SearchFlg::NoRay) || canSee(pl,npc))){
    rlen=l;
    return true;
    }
  return false;
  }
