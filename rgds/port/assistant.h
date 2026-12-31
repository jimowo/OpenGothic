#pragma once

#include "glyphs.h"
#include <string>

namespace Rgds {
std::string_view worldName(std::string_view world);

struct Status {
  enum Mode { Menu, Loading, Saving, Game, Dialog, Items, Document } mode = Menu;
  std::string location, focus, clock;
  int health=0, maxHealth=0, mana=0, maxMana=0, xp=0, nextXp=0;
  int level=0, strength=0, dexterity=0, learning=0;
  size_t gold=0;
  struct Entry {
    std::string name, detail;
    bool operator==(const Entry&) const = default;
  };
  std::vector<Entry> quests, items;
  std::string speech;
  std::vector<std::string> choices;
  size_t choice=0;
  bool operator==(const Status&) const = default;
};

class Assistant {
  public:
    enum Action { None, Up, Down, Confirm, Back, Map, Journal, Inventory, QuickSave, SaveName };
    bool init(std::vector<uint8_t> font, std::vector<uint8_t> art);
    bool due(uint32_t ms);
    void update(Status status);
    void beginName(std::string& name);
    void endName();
    void press(int x, int y);
    void move(int x, int y);
    void cancelTouch();
    Action release(int x, int y, uint32_t ms);
    const uint32_t* redraw(uint32_t ms);
    void blit(uint8_t* framebuffer, size_t pitch) const;
    std::pair<int,std::string> takeChoice();

  private:
    static constexpr int width=640, height=480;
    static constexpr int rows=7;
    enum Page { Character, Quests, Bag } page = Character;
    Status state;
    Glyphs glyphs;
    std::vector<uint8_t> theme;
    std::vector<uint32_t> pixels;
    uint32_t nextUpdate=0;
    bool dirty=true;
    int touchX=0, touchY=0;
    int offset=0, selected=-1, clickedChoice=-1;
    std::vector<std::string_view> lines;
    struct Rect {
      int x, y, w, h;
      bool contains(int px,int py) const { return px>=x && py>=y && px<x+w && py<y+h; }
      bool operator==(const Rect&) const = default;
    };
    static constexpr Rect clockRect{0,94,240,32}, focusRect{240,404,400,40};
    bool pendingFields=false, changedFields=false;
    bool fitsClock(std::string_view s) const;
    void repaintFields();
    enum Control { Shortcut, Tab, Quest, Choice, ReturnList, Previous, Next, Letter,
                   ToggleLanguage, Shift, Space, Erase, Clear, Candidate, More, Less };
    struct Button {
      Rect rect;
      Control control;
      int value;
    };
    std::vector<Button> buttons;
    Rect pressed{}, flash{};
    bool inside=false, touching=false;
    uint32_t flashUntil=0;
    std::string* name=nullptr;
    std::string pinyin;
    std::vector<std::string> candidates;
    size_t candidatePage=0;
    bool chinese=false, upper=false;

    void button(Rect rect, Control control, int value, std::string_view label, int size=20,
                uint32_t color=0xffffedce);
    void keyboard();
    void updateCandidates();
    void type(std::string_view text);
    Action activate(const Button& button);

    void text(int x, int y, std::string_view value, uint32_t color, int size=20, int limit=0);
    void center(int x, int y, std::string_view value, uint32_t color, int size=20);
    void bar(int y, int kind, int current, int maximum);
    void character();
    void list();
    void wrap(std::string_view text);
    int pageCount() const;
};
}
