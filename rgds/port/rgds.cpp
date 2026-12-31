#include "rgds.h"
#include "qa.h"
namespace Qa = Rgds::Qa;
#include "assistant.h"
#include <Tempest/Window>
#include <Tempest/Event>
#include <Tempest/Log>
#include <SDL.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <drm_fourcc.h>
#include <linux/dma-buf.h>
#include <arm_neon.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <system_error>

using namespace Tempest;

namespace {
constexpr unsigned width = 640, height = 480;
bool running = true;
struct Panel {
  int fd = -1;
  uint32_t connector = 0, fb = 0;
  drmModeCrtc* previous = nullptr;
  drm_mode_create_dumb buffer{};
  void* map = MAP_FAILED;
  double refresh = 0;
  bool active = false;
  bool rgba = false;
  bool reserved = false;

  int exportFd() const {
    int dma = -1;
    if(!rgba || drmPrimeHandleToFD(fd,buffer.handle,DRM_CLOEXEC|DRM_RDWR,&dma))
      return -1;
    return dma;
  }

#if defined(RGDS_QA)
  bool matches(const uint8_t* pixels) const {
    const int dma = exportFd();
    if(dma<0)
      return false;
    dma_buf_sync sync{DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ};
    bool same = ioctl(dma,DMA_BUF_IOCTL_SYNC,&sync)==0;
    if(same) {
      for(unsigned y=0; y<height && same; ++y)
        same = std::memcmp(row(y),pixels+y*width*4,width*4)==0;
      sync.flags = DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ;
      same &= ioctl(dma,DMA_BUF_IOCTL_SYNC,&sync)==0;
    }
    close(dma);
    return same;
  }
#endif
  void openPanel(int card, const char* path, bool scan=true) {
    fd = card;
    std::ifstream(path) >> connector;
    auto* conn = drmModeGetConnector(fd, connector);
    if(!conn || conn->connection != DRM_MODE_CONNECTED) {
      if(conn) drmModeFreeConnector(conn);
      throw std::runtime_error("DSI connector unavailable");
    }
    drmModeModeInfo mode{};
    for(int i=0; i<conn->count_modes; ++i) {
      const auto& m = conn->modes[i];
      if(m.hdisplay!=width || m.vdisplay!=height || !m.htotal || !m.vtotal || !m.clock)
        continue;
      const double hz = double(m.clock)*1000/(double(m.htotal)*m.vtotal);
      if(!refresh || std::abs(hz-Qa::panelFps)<std::abs(refresh-Qa::panelFps)) {
        mode = m;
        refresh = hz;
      }
    }
    auto* enc = drmModeGetEncoder(fd, conn->encoder_id);
    drmModeFreeConnector(conn);
    if(enc) {
      previous = drmModeGetCrtc(fd,enc->crtc_id);
      drmModeFreeEncoder(enc);
    }
    if(!previous || !mode.hdisplay) throw std::runtime_error("DSI mode unavailable");
    buffer.width=width;
    buffer.height=height;
    buffer.bpp=32;
    if(ioctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&buffer))
      throw std::runtime_error("DRM buffer allocation failed");
    if(rgba) {
      const uint32_t handles[4] = {buffer.handle}, pitches[4] = {buffer.pitch}, offsets[4] = {};
      if(drmModeAddFB2(fd,width,height,DRM_FORMAT_XBGR8888,handles,pitches,offsets,&fb,0)!=0) {
        if(!scan)
          throw std::runtime_error("DRM XB24 unavailable");
        rgba = false;
      }
    }
    if(!fb && drmModeAddFB(fd,width,height,24,32,buffer.pitch,buffer.handle,&fb))
      throw std::runtime_error("DRM framebuffer allocation failed");
    drm_mode_map_dumb mapping{};
    mapping.handle=buffer.handle;
    if(ioctl(fd,DRM_IOCTL_MODE_MAP_DUMB,&mapping))
      throw std::runtime_error("DRM map failed");
    map=mmap(nullptr,buffer.size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,mapping.offset);
    if(map==MAP_FAILED)
      throw std::runtime_error("DRM mapping failed");
    if(scan && drmModeSetCrtc(fd,previous->crtc_id,fb,0,0,&connector,1,&mode)) {
      if(!rgba || drmModeRmFB(fd,fb) ||
         drmModeAddFB(fd,width,height,24,32,buffer.pitch,buffer.handle,&fb) ||
         drmModeSetCrtc(fd,previous->crtc_id,fb,0,0,&connector,1,&mode))
        throw std::runtime_error("DRM scanout failed");
      rgba = false;
    }
    active=scan;
#if defined(RGDS_QA)
    Log::i("QA drm pitch=",buffer.pitch," refresh=",double(mode.clock)*1000/(mode.htotal*mode.vtotal)," scan=",int(scan)," vtotal=",mode.vtotal," clock=",mode.clock," htotal=",mode.htotal);
#endif
    Log::i("RGDS connector ",connector," CRTC ",previous->crtc_id);
  }
  ~Panel() {
    if(active && (!previous->buffer_id || !previous->mode_valid ||
        drmModeSetCrtc(fd,previous->crtc_id,previous->buffer_id,previous->x,previous->y,&connector,1,&previous->mode)))
      drmModeSetCrtc(fd,previous->crtc_id,0,0,0,nullptr,0,nullptr);
    if(previous) drmModeFreeCrtc(previous);
    if(map!=MAP_FAILED) munmap(map,buffer.size);
    if(fb) drmModeRmFB(fd,fb);
    if(buffer.handle) {
      drm_mode_destroy_dumb release{buffer.handle};
      ioctl(fd,DRM_IOCTL_MODE_DESTROY_DUMB,&release);
    }
  }
  uint8_t* row(unsigned y) const {
    return static_cast<uint8_t*>(map)+y*buffer.pitch;
  }
};
struct Display {
  struct Card {
    int fd=-1;
    ~Card() { if(fd>=0) close(fd); }
  } card;
  // Restore the old CRTC before releasing any framebuffer it could still scan.
  std::array<std::unique_ptr<Panel>,4> spare;
  Panel top;
  std::unique_ptr<Panel> bottom;
  Rgds::Assistant assistant;
  std::array<Panel*,5> surfaces{};
  unsigned count = 0;
  Panel* front = nullptr;
  Panel* queued = nullptr;
  bool pending = false;
  bool sync = false;
  // Optional capture of actual KMS completions, independent of the render clock.
  std::ofstream flipLog;
  uint64_t submitted = 0;
  bool queuedGame = false, queuedPrime = false;
#if defined(RGDS_QA)
  Qa::Us queuedId = 0;
#endif

  static void flipped(int, unsigned seq, unsigned sec, unsigned usec, void* ptr) {
    auto& d = *static_cast<Display*>(ptr);
#if defined(RGDS_QA)
    Qa::flipped(seq, Qa::Us(sec)*1000000+usec, d.queuedId);
#endif
    if(d.flipLog.is_open()) {
      const auto time = uint64_t(sec)*1000000+usec;
      d.flipLog << d.submitted << ',' << seq << ',' << time << ',' << d.queued->fb << ','
                << d.front->fb << ',' << d.queuedGame << ',' << d.queuedPrime << '\n';
    }
    d.front = d.queued;
    d.queued = nullptr;
    d.pending = false;
  }

  int freeSurface() {
    pump(0);
    for(unsigned i=0; i<count; ++i) {
      auto* p=surfaces[i];
      if(p!=front && p!=queued && !p->reserved)
        return int(i);
    }
    return -1;
  }

  void pump(int timeout) {
    if(!pending)
      return;
    pollfd p{card.fd,POLLIN,0};
    drmEventContext ctx{};
    ctx.version=2;
    ctx.page_flip_handler=flipped;
    int result;
    do {
      result = poll(&p,1,timeout);
    } while(result<0 && errno==EINTR);
    if(result>0 && (p.revents&POLLIN) && drmHandleEvent(card.fd,&ctx)==0)
      return;
    if(result!=0)
      Log::e(Qa::logPrefix,"DRM event error=",errno," poll=",p.revents);
  }

  void draw(const uint8_t* rgba, bool gameplay) {
    Panel* target=&top;
    const auto index = Qa::ready.prime;
    if(count) {
      // Let rendering overlap the outstanding flip. Only the completion
      // event releases the old front buffer, including on CPU fallback.
      if(sync && pending) {
        pump(250);
        if(pending) {
          if(index>=0)
            surfaces[unsigned(index)]->reserved = false;
          Log::e(Qa::logPrefix,"timed out waiting for page flip");
          return;
        }
      }
      const auto id = index>=0 ? index : freeSurface();
      if(id<0)
        return;
      target = surfaces[unsigned(id)];
      if(index>=0) {
        target->reserved = false;
#if defined(RGDS_QA)
        static const bool compare=Qa::enabled("mirror");
        if(compare && Qa::ready.capture) {
          bool same = target->matches(rgba);
          Log::i("QA PRIME mirror id=",Qa::ready.id," match=",int(same));
          if(!same)
            running = false;
        }
#endif
      }
      pump(0);
      if(pending)
        return;
    }
#if defined(RGDS_QA)
    static const bool scan = Qa::enabled("scan");
    if(!count && scan) {
      drmCrtcGetSequence(card.fd,top.previous->crtc_id,&Qa::ready.seq0,&Qa::ready.ns0);
      Qa::ready.scanBegin = Qa::micros();
    }
#endif
    if(index<0 && target->rgba) {
      for(unsigned y=0; y<height; ++y)
        std::memcpy(target->row(y),rgba+y*width*4,width*4);
    } else if(index<0) {
    // Convert RGBA8 to XRGB8888 for the upper panel.
    constexpr uint8_t order[] = {2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15};
    const auto shuffle = vld1q_u8(order);
    for(unsigned y=0; y<height; ++y) {
      auto* a = target->row(y);
      for(unsigned x=0; x<width*4; x+=16) {
        const auto bgra = vqtbl1q_u8(vld1q_u8(rgba+x), shuffle);
        vst1q_u8(a+x, bgra);
      }
      rgba += width*4;
    }
    }
#if defined(RGDS_QA)
    if(!count && scan) {
      Qa::ready.scanEnd = Qa::micros();
      drmCrtcGetSequence(card.fd,top.previous->crtc_id,&Qa::ready.seq1,&Qa::ready.ns1);
    }
#endif
    if(count) {
#if defined(RGDS_QA)
      queuedId = Qa::ready.id;
#endif
      if(target==front || target==queued || target->reserved) {
        Log::e(Qa::logPrefix,"invalid scanout target");
        running = false;
        return;
      }
      // No ASYNC flag. KMS latches the complete framebuffer at vblank.
      if(drmModePageFlip(card.fd,top.previous->crtc_id,target->fb,DRM_MODE_PAGE_FLIP_EVENT,this)==0) {
        ++submitted;
        queuedGame = gameplay;
        queuedPrime = index>=0;
        queued = target;
        pending = true;
      } else {
        Log::e(Qa::logPrefix,"page flip error=",errno);
        running = false;
      }
    }
  }
  void init() {
    card.fd=open("/dev/dri/card0",O_RDWR|O_CLOEXEC);
    if(card.fd<0 || (!drmIsMaster(card.fd) && drmSetMaster(card.fd)))
      throw std::system_error(errno,std::generic_category(),"DRM master");
    Log::i("RGDS DRM master acquired");
    const bool direct = Qa::usePrime();
    top.rgba = direct || Qa::enabled("xbgr");
    top.openPanel(card.fd,"/sys/class/drm/card0-DSI-2/connector_id");
    if(Qa::config().flip) {
      sync = Qa::config().fpsLimit==Qa::panelFps && !std::getenv("RGDS_UNCAPPED");
#if defined(RGDS_QA)
      uint64_t monotonic = 0;
      drmGetCap(card.fd, DRM_CAP_TIMESTAMP_MONOTONIC, &monotonic);
      Log::i("QA drm monotonic=",monotonic);
#endif
      front = &top;
      surfaces[0] = &top;
      count = 1;
      // At most one outstanding flip. Extra surfaces belong to the existing
      // command slots and are never used to queue more completed frames.
      const auto needed = direct && top.rgba ? Qa::config().slots+2 : 2;
      while(count<needed) {
        auto& p = spare[count-1];
        try {
          p = std::make_unique<Panel>();
          p->rgba = top.rgba;
          p->openPanel(card.fd,"/sys/class/drm/card0-DSI-2/connector_id",false);
        } catch(const std::exception& e) {
          p.reset();
          if(count<2) {
            if(sync)
              throw std::runtime_error("VSync requires a second scanout buffer");
            count = 0;
          }
          Log::i(Qa::logPrefix,"scanout allocation fallback ", e.what());
          break;
        }
        surfaces[count++] = p.get();
      }
      Log::i(Qa::logPrefix,"scanout ",top.rgba ? "XB24" : "XR24"," buffers=",count);
      if(sync)
        Log::i(Qa::logPrefix,"limit=",Qa::panelFps," vsync=on refresh=",top.refresh," Hz");
      if(auto path=std::getenv("RGDS_FLIP_LOG")) {
        flipLog.open(path);
        flipLog << "id,sequence,time_us,fb,previous,game,prime\n";
      }
    }
    if(!std::getenv("RGDS_ZH") || std::getenv("RGDS_SINGLE_SCREEN"))
      return;
    try {
      bottom=std::make_unique<Panel>();
      bottom->openPanel(card.fd,"/sys/class/drm/card0-DSI-1/connector_id");
    } catch(const std::exception& e) {
      Log::e("RGDS assistant: ",e.what());
      bottom.reset();
    }
  }
};
using Key=Event::KeyType;
constexpr Key gameButtons[] = {
  Event::K_LAlt, Event::K_LControl, Event::K_Tab, Event::K_Space,
  Event::K_R, Event::K_F, Event::K_X, Event::K_LShift,
  Event::K_NoKey, Event::K_ESCAPE, Event::K_NoKey, Event::K_B, Event::K_M,
  Event::K_3, Event::K_4, Event::K_1, Event::K_2
};
constexpr Key buttons[] = {
  Event::K_ESCAPE, Event::K_LControl, Event::K_Tab, Event::K_Space,
  Event::K_NoKey, Event::K_NoKey, Event::K_NoKey, Event::K_NoKey,
  Event::K_NoKey, Event::K_ESCAPE, Event::K_NoKey, Event::K_B, Event::K_M,
  Event::K_Up, Event::K_Down, Event::K_Left, Event::K_Right
};
}

struct RgdsApi::Private {
  Tempest::Window* owner=nullptr;
  std::unique_ptr<Display> display;
  SDL_Joystick* pad=nullptr;
  std::array<bool,256> held{};
  int touch=-1, x=0, y=0, slot=0;
  input_absinfo ax{}, ay{};
  bool touching=false, pressed=false;
  bool selectHeld=false, selectCombo=false;
  bool gameplay=false, inventory=false;
  std::array<Key,std::size(buttons)> pressedKey{};
  std::array<bool,std::size(buttons)> pressedPad{};
  std::ifstream replay;
  unsigned nextTime=0, holdMs=0;
  std::string action;
  uint32_t start=0, last=0, frames=0;
  uint32_t replayStart=0;
  std::atomic<bool> waitForGame{false};
  ~Private() {
    if(touch>=0) close(touch);
    if(pad) SDL_JoystickClose(pad);
    SDL_QuitSubSystem(SDL_INIT_JOYSTICK);
  }
};

RgdsApi::RgdsApi():impl(new Private) {}
RgdsApi::~RgdsApi()=default;
Rgds::Assistant* RgdsApi::assistant() {
  auto& display=static_cast<RgdsApi&>(inst()).impl->display;
  return display && display->bottom ? &display->assistant : nullptr;
}
bool RgdsApi::prepareDisplay() {
  if(std::getenv("RGDS_HEADLESS")) return true;
  auto& p=*static_cast<RgdsApi&>(inst()).impl;
  try {
    p.display=std::make_unique<Display>();
    p.display->init();
    return true;
  } catch(const std::exception& e) {
    Log::e("RGDS display: ",e.what());
    p.display.reset();
    return false;
  }
}
SystemApi::Window* RgdsApi::implCreateWindow(Tempest::Window* owner,uint32_t,uint32_t) {
  auto& p=*impl;
  p.owner=owner;
  if(p.display) {
    if(auto path=p.display->bottom ? std::getenv("RGDS_TOUCH") : nullptr) {
      p.touch=open(path,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
      if(p.touch>=0 && (ioctl(p.touch,EVIOCGABS(ABS_MT_POSITION_X),&p.ax) ||
                        ioctl(p.touch,EVIOCGABS(ABS_MT_POSITION_Y),&p.ay) ||
                        p.ax.maximum<=p.ax.minimum || p.ay.maximum<=p.ay.minimum)) {
        close(p.touch);
        p.touch=-1;
      }
    }
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS,"1");
    if(SDL_InitSubSystem(SDL_INIT_JOYSTICK)==0)
      for(int i=0; i<SDL_NumJoysticks(); ++i)
        if(const char* name=SDL_JoystickNameForIndex(i); name && std::string_view(name)=="retrogame_joypad")
          p.pad=SDL_JoystickOpen(i);
    if(!p.pad) Log::e("RGDS joystick unavailable");
    else Log::i("RGDS joystick ",SDL_JoystickName(p.pad));
    if(p.touch>=0) Log::i("RGDS touch ",std::getenv("RGDS_TOUCH")," ",p.ax.maximum,"x",p.ay.maximum);
  }
#if defined(RGDS_QA)
  Qa::start();
  {
#else
  if(!p.display) {
#endif
    p.replay.open("input.txt");
    p.waitForGame=std::getenv("RGDS_REPLAY_GAME_CLOCK")!=nullptr;
  }
  p.start=p.last=p.replayStart=SDL_GetTicks();
  return reinterpret_cast<Window*>(owner);
}
SystemApi::Window* RgdsApi::implCreateWindow(Tempest::Window* owner,ShowMode) {
  return implCreateWindow(owner,width,height);
}
void RgdsApi::implDestroyWindow(Window*) {
  impl->owner=nullptr;
  if(impl->display)
    impl->display->pump(250);
  impl->display.reset();
#if defined(RGDS_QA)
  Qa::stop();
#endif
}
Rect RgdsApi::implWindowClientRect(Window*) { return {0,0,width,height}; }
void RgdsApi::implExit() { running=false; }
bool RgdsApi::implIsRunning() { return running; }
bool RgdsApi::implSetAsFullscreen(Window*,bool) { return true; }
bool RgdsApi::implIsFullscreen(Window*) { return true; }
float RgdsApi::implUiScale(Window*) { return 1.f; }
void RgdsApi::implSetWindowTitle(Window*,const char*) {}
void RgdsApi::implSetCursorPosition(Window*,int,int) {}
void RgdsApi::implShowCursor(Window*,CursorShape) {}
int RgdsApi::implExec(AppCallBack& cb) {
  while(running) implProcessEvents(cb);
  return 0;
}
void RgdsApi::inputMode(bool gameplay, bool inventory) {
  auto& p=*static_cast<RgdsApi&>(inst()).impl;
  p.gameplay=gameplay;
  p.inventory=inventory;
}

bool RgdsApi::pacedByDisplay() {
  const auto& d = static_cast<RgdsApi&>(inst()).impl->display;
  return d && d->sync && d->top.refresh<=Qa::panelFps+0.1;
}

unsigned RgdsApi::surfaceCount() {
  auto& d = static_cast<RgdsApi&>(inst()).impl->display;
  return d && d->top.rgba ? d->count : 0;
}

int RgdsApi::primeFd(unsigned index, uint32_t& pitch, uint64_t& bytes) {
  auto& d = static_cast<RgdsApi&>(inst()).impl->display;
  if(!d || index>=d->count)
    return -1;
  const auto* surface = d->surfaces[index];
  pitch = surface->buffer.pitch;
  bytes = surface->buffer.size;
  return surface->exportFd();
}

int RgdsApi::reserveSurface() {
  auto& d = static_cast<RgdsApi&>(inst()).impl->display;
  const int i = d ? d->freeSurface() : -1;
  if(i>=0)
    d->surfaces[unsigned(i)]->reserved=true;
  return i;
}

void RgdsApi::present(const void* pixels, bool gameplay) {
  auto& p=*static_cast<RgdsApi&>(inst()).impl;
#if defined(RGDS_QA)
  if(p.display && pixels) {
#else
  if(p.display) {
#endif
    p.display->draw(static_cast<const uint8_t*>(pixels),gameplay);
  }
  ++p.frames;
  uint32_t now=SDL_GetTicks();
  if(gameplay && p.waitForGame) {
    p.replayStart=now;
    p.waitForGame=false;
    Log::i("RGDS replay clock started");
  }
  if(now-p.last>=5000) {
    Log::i("RGDS fps ",float(p.frames)*1000.f/float(now-p.last));
    p.last=now;
    p.frames=0;
#if defined(RGDS_QA)
    if(auto path=std::getenv("RGDS_CAPTURE"); path && pixels) {
#else
    if(auto path=std::getenv("RGDS_CAPTURE")) {
#endif
      const auto tmp=std::string(path)+".tmp";
      std::ofstream out(tmp,std::ios::binary);
      out.write(static_cast<const char*>(pixels),width*height*4);
      out.close();
      if(out) std::rename(tmp.c_str(),path);
    }
  }
}
void RgdsApi::implProcessEvents(AppCallBack& cb) {
  auto& p=*impl;
  cb.onTimer();
  if(!p.owner) return;
  auto& owner=*p.owner;
#if defined(RGDS_QA)
  Qa::input(Qa::micros());
#endif
  std::array<bool,256> keys{};
  if(p.pad) {
    // A press and release can both arrive during a single slow frame.
    std::array<bool,std::size(buttons)> tapped{};
    SDL_Event event;
    while(SDL_PollEvent(&event)) {
      if(event.type==SDL_JOYBUTTONDOWN && event.jbutton.which==SDL_JoystickInstanceID(p.pad)
         && event.jbutton.button<tapped.size())
        tapped[event.jbutton.button]=true;
    }
    auto down=[&](int i){return tapped[i] || SDL_JoystickGetButton(p.pad,i)!=0;};
    static_assert(std::size(gameButtons)==std::size(buttons));
    const bool select=down(8);
    if(select && down(9)) {
      p.selectCombo=true;
      implExit();
      return;
    }
    if(select && (down(4) || down(5))) {
      p.selectCombo=true;
      keys[Event::K_F5]=down(4);
      keys[Event::K_F9]=down(5) && !down(4);
    }
    if(!select && p.selectHeld && !p.selectCombo)
      keys[Event::K_L]=true;
    if(!select && !down(4) && !down(5))
      p.selectCombo=false;
    p.selectHeld=select;
    // Keep the original binding until release, even when B closes a menu.
    for(int i=0; i<int(std::size(buttons)); ++i) {
      const bool held=down(i);
      if(held && !p.pressedPad[i]) {
        p.pressedKey[i]=p.gameplay ? gameButtons[i] : buttons[i];
        if(p.inventory && (i==4 || i==5))
          p.pressedKey[i]=i==4 ? Event::K_3 : Event::K_4;
      }
      p.pressedPad[i]=held;
      if(held && !(p.selectCombo && (i==4 || i==5)))
        keys[p.pressedKey[i]]=true;
    }
    int lx=SDL_JoystickGetAxis(p.pad,0), ly=SDL_JoystickGetAxis(p.pad,1);
    keys[Event::K_Up] |= ly < -10000;
    keys[Event::K_Down] |= ly > 10000;
    keys[Event::K_A] = lx < -10000;
    keys[Event::K_D] = lx > 10000;
    int rx=SDL_JoystickGetAxis(p.pad,2), ry=SDL_JoystickGetAxis(p.pad,3);
    if(std::abs(rx)>6000 || std::abs(ry)>6000) {
      MouseEvent move(320+rx/1300,240+ry/1300);
      dispatchMouseMove(owner,move);
    }
  }
  input_event ev{};
  while(p.touch>=0 && read(p.touch,&ev,sizeof(ev))==sizeof(ev)) {
    if(ev.type==EV_ABS) {
      if(ev.code==ABS_MT_SLOT) p.slot=ev.value;
      if(p.slot!=0) continue;
      if(ev.code==ABS_MT_TRACKING_ID) p.touching=ev.value>=0;
      if(ev.code==ABS_MT_POSITION_X) p.x=ev.value;
      if(ev.code==ABS_MT_POSITION_Y) p.y=ev.value;
    }
    if(ev.type==EV_SYN && ev.code==SYN_DROPPED) {
      p.touching=p.pressed=false;
      p.display->assistant.cancelTouch();
    }
    if(ev.type==EV_SYN && ev.code==SYN_REPORT && (p.pressed || p.touching)) {
      int x=std::clamp((p.x-p.ax.minimum)*639/(p.ax.maximum-p.ax.minimum),0,639);
      int y=std::clamp((p.y-p.ay.minimum)*479/(p.ay.maximum-p.ay.minimum),0,479);
      auto& helper=p.display->assistant;
      if(p.touching) {
        if(p.pressed) helper.move(x,y);
        else helper.press(x,y);
      } else {
        using A=Rgds::Assistant;
        switch(helper.release(x,y,SDL_GetTicks())) {
          case A::SaveName: keys[Event::K_Return]=true; break;
          case A::Up: keys[Event::K_Up]=true; break;
          case A::Down: keys[Event::K_Down]=true; break;
          case A::Confirm: keys[Event::K_LControl]=true; break;
          case A::Back: keys[Event::K_ESCAPE]=true; break;
          case A::Map: keys[Event::K_M]=true; break;
          case A::Journal: keys[Event::K_L]=true; break;
          case A::Inventory: keys[Event::K_Tab]=true; break;
          case A::QuickSave:
            if(p.gameplay && !keys[Event::K_F5] && !keys[Event::K_F9])
              keys[Event::K_F12]=true;
            break;
          case A::None: break;
        }
      }
      p.pressed=p.touching;
    }
  }
#if defined(RGDS_QA)
  {
    static const bool menus=Qa::enabled("menus");
    const bool ready=Qa::current.state==Qa::State::Play || (menus && Qa::current.state==Qa::State::Paused);
    const uint32_t now=SDL_GetTicks();
    const uint32_t elapsed=Qa::replayMs();
    if(Qa::finished())
      implExit();
#else
  if(!p.display) {
    // The presenter publishes replayStart before releasing the replay clock.
    const bool ready=!p.waitForGame.load();
    const uint32_t now=SDL_GetTicks();
    const uint32_t elapsed=ready ? now-p.replayStart : 0;
#endif
    if(p.action.empty() && p.replay >> p.nextTime >> p.action) {
      p.holdMs=0;
      auto separator=p.action.find(':');
      if(separator!=std::string::npos) {
        p.holdMs=std::strtoul(p.action.c_str()+separator+1,nullptr,10);
        p.action.resize(separator);
      }
    }
    if(ready && !p.action.empty() && elapsed>=p.nextTime) {
      const std::pair<const char*,Key> controls[] = {
        {"A",Event::K_LControl},{"B",Event::K_ESCAPE},{"up",Event::K_Up},{"down",Event::K_Down},
        {"left",Event::K_Left},{"right",Event::K_Right},{"save",Event::K_F5},{"load",Event::K_F9},
        {"inventory",Event::K_Tab},{"map",Event::K_M},{"weapon",Event::K_Space}
      };
      for(auto [name,key]:controls) if(p.action==name) keys[key]=true;
      if(elapsed-p.nextTime>=p.holdMs) {
        Log::i("RGDS replay ",p.action.c_str());
        p.action.clear();
      }
    }
    if(auto seconds=std::getenv("RGDS_SECONDS"))
      if(now-p.start>=std::strtoul(seconds,nullptr,10)*1000) implExit();
  }
  for(unsigned i=1; i<keys.size(); ++i) {
    if(keys[i]==p.held[i]) continue;
    p.held[i]=keys[i];
    KeyEvent key(Key(i),Event::M_NoModifier,keys[i]?Event::KeyDown:Event::KeyUp);
    if(keys[i]) dispatchKeyDown(owner,key,i);
    else dispatchKeyUp(owner,key,i);
  }
  if(running) dispatchRender(owner);
  if(p.display && p.display->bottom) {
#if defined(RGDS_QA)
    const auto started=Qa::micros();
#endif
    if(p.display->assistant.redraw(SDL_GetTicks()))
      p.display->assistant.blit(p.display->bottom->row(0),p.display->bottom->buffer.pitch);
#if defined(RGDS_QA)
    Qa::bottom(Qa::micros()-started);
#endif
  }
}
