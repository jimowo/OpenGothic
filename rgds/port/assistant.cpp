#include "assistant.h"
#include "qa.h"
#include <stdexcept>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>

namespace Rgds {
namespace {
constexpr uint32_t gold=0xffe9ba72, ivory=0xffffedce, selectedColor=0xfffff4a1, muted=0xffcfb694;
constexpr int panelBytes=640*480*4;
constexpr int left=260, right=606;
constexpr int tabEdges[] = {132,194,252,310};
std::string value(int n, int maximum) {
  return std::to_string(n)+" / "+std::to_string(maximum);
}
uint32_t blend(uint32_t dst,uint32_t src,unsigned alpha) {
  const auto mix = [&](unsigned shift) {
    return (((dst>>shift)&255)*(255-alpha)+((src>>shift)&255)*alpha+127)/255;
  };
  return 0xff000000 | (mix(16)<<16) | (mix(8)<<8) | mix(0);
}
}

std::string_view worldName(std::string_view world) {
  if(world.find("OLDWORLD")!=world.npos || world.find("oldworld")!=world.npos) return "矿坑谷";
  if(world.find("ADDONWORLD")!=world.npos || world.find("addonworld")!=world.npos) return "雅尔肯达";
  if(world.find("DRAGONISLAND")!=world.npos || world.find("dragonisland")!=world.npos) return "伊多拉斯";
  if(world.find("NEWWORLD")!=world.npos || world.find("newworld")!=world.npos) return "科瑞尼斯";
  return world;
}

bool Assistant::init(std::vector<uint8_t> font,std::vector<uint8_t> art) {
  if(art.size()!=2*panelBytes+256*4*(32+3*16) || !glyphs.load(std::move(font)))
    return false;
  theme=std::move(art);
  pixels.resize(width*height);
  return true;
}

bool Assistant::due(uint32_t ms) {
  if(name || pixels.empty() || int32_t(ms-nextUpdate)<0)
    return false;
  nextUpdate=ms+250;
  return true;
}

void Assistant::update(Status status) {
  if(status==state)
    return;
  static const bool panel=Qa::enabled("panel");
  if(panel && !dirty && !name && !touching && !flash.w && page==Character &&
     state.mode==Status::Game && status.mode==Status::Game && fitsClock(state.clock) && fitsClock(status.clock)) {
    // The two strings have no effect on layout, button hit testing or
    // the quest selection. A change to any other field takes the full path.
    state.clock=status.clock;
    state.focus=status.focus;
    if(status==state) {
      pendingFields=true;
      return;
    }
  }
  if(status.mode!=state.mode || status.choices!=state.choices)
    cancelTouch();
  if(status.location!=state.location || status.mode==Status::Loading) {
    page=Character;
    offset=0;
    selected=-1;
  }
  if(selected>=0 && (size_t(selected)>=status.quests.size() ||
                      state.quests[selected].name!=status.quests[selected].name)) {
    selected=-1;
    offset=0;
  }
  state=std::move(status);
  if(state.mode==Status::Dialog)
    wrap(state.speech);
  else if(selected>=0)
    wrap(state.quests[selected].detail);
  offset=std::clamp(offset,0,pageCount()-1);
  dirty=true;
}

void Assistant::beginName(std::string& text) {
  cancelTouch();
  name=&text;
  upper=chinese=false;
  pinyin.clear();
  candidates.clear();
  buttons.clear();
  dirty=true;
}

void Assistant::endName() {
  cancelTouch();
  name=nullptr;
  buttons.clear();
  nextUpdate=0;
  dirty=true;
}

void Assistant::press(int x,int y) {
  if(pixels.empty())
    return;
  touching=true;
  touchX=x;
  touchY=y;
  pressed=flash={};
  for(const auto& b:buttons)
    if(b.rect.contains(x,y)) {
      pressed=b.rect;
      break;
    }
  inside=pressed.w!=0;
  dirty=true;
}

void Assistant::move(int x,int y) {
  if(touching && inside!=pressed.contains(x,y)) {
    inside=!inside;
    dirty=true;
  }
}

void Assistant::cancelTouch() {
  touching=inside=false;
  pressed=flash={};
  dirty=true;
}

Assistant::Action Assistant::release(int x,int y,uint32_t ms) {
  if(!touching)
    return None;
  touching=inside=false;
  dirty=true;
  if(!name && state.mode==Status::Game && page!=Character &&
     x>=230 && touchX>=230 && std::abs(y-touchY)>35) {
    offset=std::clamp(offset+(y<touchY ? 1 : -1),0,pageCount()-1);
    return None;
  }
  for(const auto& b:buttons) {
    if(b.rect==pressed && b.rect.contains(x,y)) {
      flash=pressed;
      flashUntil=ms+120;
      return activate(b);
    }
  }
  return None;
}

Assistant::Action Assistant::activate(const Button& b) {
  switch(b.control) {
    case Shortcut: return Action(b.value);
    case Tab:
      page=Page(b.value);
      offset=0;
      selected=-1;
      break;
    case Quest:
      selected=b.value;
      offset=0;
      wrap(state.quests[size_t(selected)].detail);
      break;
    case Choice: clickedChoice=b.value; break;
    case ReturnList:
      offset=selected/rows;
      selected=-1;
      break;
    case Previous: --offset; break;
    case Next: ++offset; break;
    case ToggleLanguage:
      chinese=!chinese;
      upper=false;
      pinyin.clear();
      updateCandidates();
      break;
    case Shift: upper=!upper; break;
    case Letter: {
      const char ch=char(b.value);
      if(chinese && ch>='a' && ch<='z') {
        if(pinyin.size()<16)
          pinyin+=ch;
        updateCandidates();
      } else if(pinyin.empty()) {
        type(std::string_view(&ch,1));
      }
      break;
    }
    case Space:
      if(pinyin.empty())
        type(" ");
      else if(!candidates.empty())
        type(candidates[candidatePage*6]);
      break;
    case Erase:
      if(!pinyin.empty()) {
        pinyin.pop_back();
        updateCandidates();
      } else if(!name->empty()) {
        size_t start=name->size()-1;
        while(start>0 && (uint8_t((*name)[start])&0xc0)==0x80)
          --start;
        name->resize(start);
      }
      break;
    case Clear:
      name->clear();
      pinyin.clear();
      updateCandidates();
      break;
    case Candidate: type(candidates[size_t(b.value)]); break;
    case More: ++candidatePage; break;
    case Less: --candidatePage; break;
  }
  return None;
}

void Assistant::type(std::string_view value) {
  // Keep the entire name visible in the upper screen's save slot.
  int w=0;
  for(auto text:{std::string_view(*name),value})
    while(!text.empty())
      w+=glyphs.advance(glyphs.next(text),16);
  if(w>256)
    return;
  name->append(value);
  pinyin.clear();
  candidates.clear();
  candidatePage=0;
}

void Assistant::updateCandidates() {
  candidates.clear();
  candidatePage=0;
  if(pinyin.empty())
    return;
  std::ifstream dict("/usr/share/banana/ime.dict");
  std::string line;
  while(std::getline(dict,line)) {
    const auto sep=line.find('|');
    const auto tab=line.find('\t');
    if(sep==line.npos || tab==line.npos || sep>=tab || line.compare(sep+1,tab-sep-1,pinyin)!=0)
      continue;
    const auto end=line.find('\t',tab+1);
    auto word=line.substr(tab+1,end-tab-1);
    if(!word.empty() && glyphs.supports(word) &&
       std::find(candidates.begin(),candidates.end(),word)==candidates.end())
      candidates.push_back(std::move(word));
  }
}

std::pair<int,std::string> Assistant::takeChoice() {
  int index=clickedChoice;
  clickedChoice=-1;
  if(index<0 || size_t(index)>=state.choices.size())
    return {-1,{}};
  return {index,state.choices[index]};
}

void Assistant::text(int x,int y,std::string_view s,uint32_t color,int size,int limit) {
  const int cell=(size*Glyphs::cell+Glyphs::em/2)/Glyphs::em;
  const int pad=(cell-size)/2;
  const int end=limit ? x+limit : width;
  while(!s.empty()) {
    int index=glyphs.next(s);
    int advance=glyphs.advance(index,size);
    if(x+advance>end)
      break;
    const auto* src=glyphs.bitmap()+glyphs.y(index)*Glyphs::side+glyphs.x(index);
    for(int dy=0;dy<cell;++dy) {
      int py=y+dy-pad;
      if(py<0 || py>=height)
        continue;
      auto* row=pixels.data()+py*width;
      for(int dx=0;dx<cell;++dx) {
        int px=x+dx-pad;
        if(px<0 || px>=width)
          continue;
        unsigned alpha=src[(dy*32/cell)*Glyphs::side+dx*32/cell];
        if(alpha)
          row[px]=blend(row[px],color,alpha);
      }
    }
    x+=advance;
  }
}

void Assistant::center(int x,int y,std::string_view value,uint32_t color,int size) {
  int w=0;
  auto s=value;
  while(!s.empty())
    w+=glyphs.advance(glyphs.next(s),size);
  text(x-w/2,y,value,color,size);
}

void Assistant::bar(int y,int kind,int current,int maximum) {
  const auto* base=theme.data()+2*panelBytes;
  const auto* fill=base+256*32*4+kind*256*16*4;
  const int length=maximum>0 ? int(248*std::clamp(double(current)/maximum,0.,1.)) : 0;
  for(int dy=0;dy<32;++dy) {
    auto* row=pixels.data()+(y+dy)*width+left;
    for(int x=0;x<256;++x) {
      const auto* p=base+(dy*256+x)*4;
      if(dy>=8 && dy<24 && x>=4 && x<4+length)
        p=fill+((dy-8)*256+x)*4;
      uint32_t c;
      std::memcpy(&c,p,4);
      row[x]=blend(row[x],c,p[3]);
    }
  }
}

void Assistant::button(Rect rect,Control control,int value,std::string_view label,int size,uint32_t color) {
  buttons.push_back({rect,control,value});
  const bool lit=(inside && pressed==rect) || flash==rect;
  const bool save=control==Shortcut && value==QuickSave;
  if(name || lit || save) {
    for(int y=0;y<rect.h;++y) {
      auto* row=pixels.data()+(rect.y+y)*width+rect.x;
      for(int x=0;x<rect.w;++x) {
        const bool edge=x==0 || y==0 || x==rect.w-1 || y==rect.h-1;
        row[x]=edge ? (lit ? selectedColor : 0xffa67138) :
               blend(row[x],lit ? 0xffd78228 : 0xff271c12,lit ? 190 : 155);
      }
    }
  }
  const int y=rect.y+(rect.h-size)/2+(lit ? 2 : 0);
  if(save) {
    center(rect.x+rect.w/2,y-10,label,lit ? 0xffffffff : color,size);
    center(rect.x+rect.w/2,y+14,"1 号槽",lit ? ivory : gold,15);
  } else if(control==Quest || control==Choice)
    text(left,y,label,lit ? 0xffffffff : color,size,right-left);
  else
    center(rect.x+rect.w/2,y,label,lit ? 0xffffffff : color,size);
}

void Assistant::keyboard() {
  text(25,21,"存档名称",gold,22);
  text(150,21,*name+"_",ivory,22,468);
  if(chinese) {
    text(25,75,pinyin.empty() ? "输入拼音" : pinyin,gold,19,149);
    const size_t start=candidatePage*6;
    for(size_t i=0;i<6 && start+i<candidates.size();++i) {
      const auto& word=candidates[start+i];
      button({177+int(i)*60,60,56,48},Candidate,int(start+i),word,word.size()>3 ? 15 : 22);
    }
    if(candidatePage>0)
      button({541,60,35,48},Less,0,"<",23);
    if(start+6<candidates.size())
      button({581,60,35,48},More,0,">",23);
  } else {
    text(25,76,"输入名称后点保存",muted,18);
  }
  constexpr std::array keys{"1234567890","qwertyuiop","asdfghjkl","zxcvbnm.-_"};
  for(int row=0;row<4;++row) {
    std::string_view letters=keys[row];
    int x=23+(10-int(letters.size()))*30;
    for(char ch:letters) {
      if(upper && ch>='a' && ch<='z')
        ch=char(ch-'a'+'A');
      button({x,122+row*62,54,54},Letter,ch,std::string_view(&ch,1),25);
      x+=60;
    }
  }
  button({23,377,91,74},ToggleLanguage,0,chinese ? "英文" : "拼音");
  button({120,377,91,74},chinese ? Space : Shift,0,chinese ? "选词" : "大写",20,upper ? selectedColor : ivory);
  button({217,377,91,74},Space,0,"空格");
  button({314,377,91,74},Erase,0,"退格");
  button({411,377,91,74},Clear,0,"清空");
  button({508,377,108,34},Shortcut,Back,"取消",18);
  if(name->find_first_not_of(' ')!=name->npos && pinyin.empty())
    button({508,417,108,34},Shortcut,SaveName,"保存",19,selectedColor);
  else
    center(562,424,"保存",muted,19);
}

void Assistant::character() {
  text(left,30,state.location,gold,26,238);
  text(520,33,"等级 "+std::to_string(state.level),ivory,21,94);
  constexpr std::array labels{"生命","法力","经验"};
  const int current[]={state.health,state.mana,state.xp};
  const int maximum[]={state.maxHealth,state.maxMana,state.nextXp};
  for(int i=0;i<3;++i) {
    const int y=83+i*69;
    text(left,y,labels[i],ivory);
    text(421,y,value(current[i],maximum[i]),ivory,19,185);
    bar(y+24,i,current[i],maximum[i]);
  }
  text(left,302,"力量",gold);
  text(331,302,std::to_string(state.strength),ivory);
  text(441,302,"敏捷",gold);
  text(512,302,std::to_string(state.dexterity),ivory);
  text(left,349,"学习点",gold);
  text(334,349,std::to_string(state.learning),ivory);
  text(441,349,"金币",gold);
  text(512,349,std::to_string(state.gold),ivory);
  text(left,412,"目标",gold);
  text(331,412,state.focus.empty() ? "无" : state.focus,ivory,20,right-331);
}

int Assistant::pageCount() const {
  const auto count=selected>=0 ? lines.size() : page==Quests ? state.quests.size() : state.items.size();
  const int perPage=selected>=0 ? 11 : rows;
  return std::max(1,int((count+perPage-1)/perPage));
}

void Assistant::wrap(std::string_view text) {
  lines.clear();
  while(!text.empty()) {
    auto start=text;
    int w=0;
    while(!text.empty() && text.front()!='\n') {
      auto tail=text;
      int step=glyphs.advance(glyphs.next(tail),19);
      if(w+step>right-left)
        break;
      w+=step;
      text=tail;
    }
    lines.push_back(start.substr(0,start.size()-text.size()));
    if(!text.empty() && text.front()=='\n')
      text.remove_prefix(1);
  }
}

void Assistant::list() {
  if(selected>=0) {
    text(left,30,state.quests[selected].name,gold,23,right-left);
    for(size_t i=0;i<11 && offset*11+i<lines.size();++i)
      text(left,79+int(i)*28,lines[offset*11+i],ivory,19);
    button({244,401,92,62},ReturnList,0,"返回",20,gold);
  } else {
    const bool quest=page==Quests;
    const auto& entries=quest ? state.quests : state.items;
    text(left,30,quest ? "当前任务" : "随身物品",gold,25);
    if(entries.empty())
      center(432,203,quest ? "暂无进行中的任务" : "背包为空",muted,20);
    for(int i=0;i<rows && size_t(offset*rows+i)<entries.size();++i) {
      const auto& entry=entries[offset*rows+i];
      if(quest) {
        button({242,77+i*44,380,44},Quest,offset*rows+i,entry.name);
      } else {
        text(left,86+i*44,entry.name,ivory,20,245);
        text(519,86+i*44,entry.detail,gold,18,90);
      }
    }
  }
  if(pageCount()>1) {
    if(offset>0)
      button({340,401,89,62},Previous,0,"上页",20,gold);
    else
      center(384,422,"上页",muted);
    center(459,422,value(offset+1,pageCount()),ivory,17);
    if(offset+1<pageCount())
      button({502,401,98,62},Next,0,"下页",20,gold);
    else
      center(551,422,"下页",muted);
  }
}

bool Assistant::fitsClock(std::string_view s) const {
  int w=0;
  while(!s.empty()) {
    w+=glyphs.advance(glyphs.next(s),18);
    // Centered at x=116. Allow for a full last glyph past its advance.
    if(w>206)
      return false;
  }
  return true;
}

void Assistant::repaintFields() {
  for(const auto r:{clockRect,focusRect}) {
    for(int y=r.y; y<r.y+r.h; ++y) {
      const auto at=size_t(y*width+r.x);
      std::memcpy(pixels.data()+at,theme.data()+at*4,size_t(r.w)*4);
    }
  }
  center(116,100,state.clock,ivory,18);
  text(left,412,"目标",gold);
  text(331,412,state.focus.empty() ? "无" : state.focus,ivory,20,right-331);
}

void Assistant::blit(uint8_t* framebuffer, size_t pitch) const {
  const auto copy=[&](Rect r) {
    for(int y=r.y; y<r.y+r.h; ++y) {
      auto* dst=framebuffer+size_t(y)*pitch+size_t(r.x)*4;
      std::memcpy(dst,pixels.data()+y*width+r.x,size_t(r.w)*4);
    }
  };
  if(changedFields) {
    copy(clockRect);
    copy(focusRect);
  } else {
    copy({0,0,width,height});
  }
}

const uint32_t* Assistant::redraw(uint32_t ms) {
  if(flash.w && int32_t(ms-flashUntil)>=0) {
    flash={};
    dirty=true;
  }
  changedFields=false;
  if(pendingFields) {
    pendingFields=false;
    if(!dirty && !pixels.empty()) {
      repaintFields();
      static const bool check=Qa::enabled("check_panel");
      if(check) {
        const auto partial=pixels;
        dirty=true;
        redraw(ms);
        if(partial!=pixels)
          throw std::logic_error("QA lower display differs from a full redraw");
      }
      changedFields=true;
      return pixels.data();
    }
  }
  if(!dirty || pixels.empty())
    return nullptr;
  buttons.clear();
  if(name) {
    std::memcpy(pixels.data(),theme.data()+panelBytes,panelBytes);
    for(auto& pixel:pixels)
      pixel=blend(pixel,0xff070606,180);
    keyboard();
    dirty=false;
    return pixels.data();
  }
  const bool game=state.mode==Status::Game;
  std::memcpy(pixels.data(),theme.data()+(game ? 0 : panelBytes),panelBytes);
  dirty=false;
  if(state.mode==Status::Loading || state.mode==Status::Saving) {
    center(432,212,state.mode==Status::Saving ? "正在保存" : "正在读取世界",gold,27);
    return pixels.data();
  }
  center(116,100,game ? state.clock : "乌鸦之夜",ivory,18);
  const std::array tabs=game ? std::array{"角色","任务","背包"} : std::array{"向上","向下","确认"};
  for(int i=0;i<3;++i) {
    const bool active=game && page==i;
    const int y=(tabEdges[i]+tabEdges[i+1])/2-11;
    constexpr std::array actions{Up,Down,Confirm};
    button({9,tabEdges[i]+3,219,tabEdges[i+1]-tabEdges[i]-6},game ? Tab : Shortcut,
           game ? i : int(actions[i]),tabs[i],22,active ? selectedColor : ivory);
    if(active)
      text(52,y,"▶",gold,18);
  }
  if(game) {
    button({10,320,105,68},Shortcut,Map,"打开地图",19,gold);
    button({122,320,105,68},Shortcut,Journal,"游戏日志",19,gold);
    button({10,396,105,68},Shortcut,Inventory,"物品栏",19,gold);
    button({122,396,105,68},Shortcut,QuickSave,"快速存档",19,selectedColor);
    if(page==Character)
      character();
    else
      list();
  } else {
    button({9,320,219,146},Shortcut,Back,"返回",22,gold);
    if(state.mode==Status::Dialog) {
      text(left,30,state.focus.empty() ? "对话" : state.focus,gold,23,right-left);
      for(size_t i=0;i<lines.size() && i<12;++i)
        text(left,85+int(i)*28,lines[i],ivory,19);
      for(size_t i=0;i<8 && state.choice/8*8+i<state.choices.size();++i) {
        size_t index=state.choice/8*8+i;
        button({242,76+int(i)*45,380,45},Choice,int(index),state.choices[index],19,
               index==state.choice ? selectedColor : ivory);
      }
    } else {
      const char* title=state.mode==Status::Items ? "物品栏" : state.mode==Status::Document ? "文书" : "哥特王朝 II";
      center(431,43,title,ivory,29);
      center(431,101,"方向键选择    A 确认    B 返回",gold,18);
    }
  }
  return pixels.data();
}
}
