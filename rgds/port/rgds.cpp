#include "rgds.h"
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
#include <arm_neon.h>
#include <algorithm>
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
  bool active = false;

  void openPanel(int card, const char* path) {
    fd = card;
    std::ifstream(path) >> connector;
    auto* conn = drmModeGetConnector(fd, connector);
    if(!conn || conn->connection != DRM_MODE_CONNECTED) {
      if(conn) drmModeFreeConnector(conn);
      throw std::runtime_error("DSI connector unavailable");
    }
    drmModeModeInfo mode{};
    for(int i=0; i<conn->count_modes; ++i)
      if(conn->modes[i].hdisplay==width && conn->modes[i].vdisplay==height)
        mode = conn->modes[i];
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
    if(ioctl(fd,DRM_IOCTL_MODE_CREATE_DUMB,&buffer) ||
       drmModeAddFB(fd,width,height,24,32,buffer.pitch,buffer.handle,&fb))
      throw std::runtime_error("DRM framebuffer allocation failed");
    drm_mode_map_dumb mapping{};
    mapping.handle=buffer.handle;
    if(ioctl(fd,DRM_IOCTL_MODE_MAP_DUMB,&mapping))
      throw std::runtime_error("DRM map failed");
    map=mmap(nullptr,buffer.size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,mapping.offset);
    if(map==MAP_FAILED || drmModeSetCrtc(fd,previous->crtc_id,fb,0,0,&connector,1,&mode))
      throw std::runtime_error("DRM scanout failed");
    active=true;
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
  Panel top;
  std::unique_ptr<Panel> bottom;
  Rgds::Assistant assistant;
  void draw(const uint8_t* rgba) {
    // Convert RGBA8 to XRGB8888 for the upper panel.
    constexpr uint8_t order[] = {2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15};
    const auto shuffle = vld1q_u8(order);
    for(unsigned y=0; y<height; ++y) {
      auto* a = top.row(y);
      for(unsigned x=0; x<width*4; x+=16) {
        const auto bgra = vqtbl1q_u8(vld1q_u8(rgba+x), shuffle);
        vst1q_u8(a+x, bgra);
      }
      rgba += width*4;
    }
  }
  void init() {
    card.fd=open("/dev/dri/card0",O_RDWR|O_CLOEXEC);
    if(card.fd<0 || (!drmIsMaster(card.fd) && drmSetMaster(card.fd)))
      throw std::system_error(errno,std::generic_category(),"DRM master");
    Log::i("RGDS DRM master acquired");
    top.openPanel(card.fd,"/sys/class/drm/card0-DSI-2/connector_id");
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
constexpr Key buttons[] = {
  Event::K_ESCAPE, Event::K_LControl, Event::K_Tab, Event::K_Space,
  Event::K_Q, Event::K_E, Event::K_LAlt, Event::K_LShift,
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
  if(!p.display) {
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
  impl->display.reset();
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
void RgdsApi::present(const void* pixels, bool gameplay) {
  auto& p=*static_cast<RgdsApi&>(inst()).impl;
  if(p.display) {
    p.display->draw(static_cast<const uint8_t*>(pixels));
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
    if(auto path=std::getenv("RGDS_CAPTURE")) {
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
    for(int i=0; i<int(std::size(buttons)); ++i)
      if(down(i)) keys[buttons[i]]=true;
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
    // A tap opens the journal. A chord consumes Select until both keys are released.
    const bool select=down(8);
    if(select && down(9)) implExit();
    if(select && (down(4)||down(5))) {
      p.selectCombo=true;
      keys[Event::K_Q]=keys[Event::K_E]=false;
      keys[Event::K_F5]=down(4);
      keys[Event::K_F9]=down(5) && !down(4);
    }
    if(!select && p.selectHeld && !p.selectCombo) keys[Event::K_L]=true;
    if(!select && !down(4) && !down(5)) p.selectCombo=false;
    if(p.selectCombo) keys[Event::K_Q]=keys[Event::K_E]=false;
    p.selectHeld=select;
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
          case A::None: break;
        }
      }
      p.pressed=p.touching;
    }
  }
  if(!p.display) {
    // The presenter publishes replayStart before releasing the replay clock.
    const bool ready=!p.waitForGame.load();
    const uint32_t now=SDL_GetTicks();
    const uint32_t elapsed=ready ? now-p.replayStart : 0;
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
    if(auto pixels=p.display->assistant.redraw(SDL_GetTicks())) {
      for(unsigned y=0; y<height; ++y)
        std::memcpy(p.display->bottom->row(y),pixels+y*width,width*4);
    }
  }
}
