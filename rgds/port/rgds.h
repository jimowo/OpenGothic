#pragma once

#include <Tempest/SystemApi>

namespace Rgds { class Assistant; }

namespace Tempest {

class RgdsApi final: SystemApi {
  public:
    static bool prepareDisplay();
    static Rgds::Assistant* assistant();
    static void present(const void* pixels, bool gameplay);
    static bool     pacedByDisplay();
    static void     inputMode(bool gameplay, bool inventory);
    static unsigned surfaceCount();
    static int      primeFd(unsigned index, uint32_t& pitch, uint64_t& bytes);
    static int      reserveSurface();

  private:
    struct Private;

    RgdsApi();
    ~RgdsApi();

    Window*  implCreateWindow(Tempest::Window *owner, uint32_t width, uint32_t height) override;
    Window*  implCreateWindow(Tempest::Window *owner, ShowMode sm) override;
    void     implDestroyWindow(Window* w) override;
    void     implExit() override;

    Rect     implWindowClientRect(SystemApi::Window *w) override;

    bool     implSetAsFullscreen(SystemApi::Window *w, bool fullScreen) override;
    bool     implIsFullscreen(SystemApi::Window *w) override;
    float    implUiScale(SystemApi::Window* w) override;

    void     implSetWindowTitle(SystemApi::Window *w, const char* utf8) override;

    void     implSetCursorPosition(SystemApi::Window *w, int x, int y) override;
    void     implShowCursor(SystemApi::Window *w, CursorShape show) override;

    int      implExec(AppCallBack& cb) override;
    void     implProcessEvents(AppCallBack& cb) override;
    bool     implIsRunning() override;

    std::unique_ptr<Private> impl;

  friend class SystemApi;
  };

}
