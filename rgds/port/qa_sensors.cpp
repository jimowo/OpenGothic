#include "qa.h"

#include <Tempest/Log>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <linux/perf_event.h>
#include <sstream>
#include <string>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>

namespace Rgds::Qa {
extern std::atomic_uint alsaPolls, alsaXruns, alsaSuspends, alsaCommitErrors;
namespace {
std::thread sensor;
std::atomic<bool> running{false};

std::string readFile(const std::string& path) {
  std::ifstream in(path);
  return {std::istreambuf_iterator<char>(in), {}};
  }

long field(const std::string& text, const char* tag = "") {
  auto pos = text.find(tag);
  if(pos==std::string::npos)
    return -1;
  auto p = text.c_str()+pos+std::char_traits<char>::length(tag);
  char* end = nullptr;
  auto v = std::strtol(p,&end,0);
  return end==p ? -1 : v;
  }

struct Counter {
  int fd = -1;
  explicit Counter(const char* event) {
    const std::string root = "/sys/bus/event_source/devices/rockchip_ddr/";
    auto type = field(readFile(root+"type"));
    auto code = field(readFile(root+"events/"+event),"event=");
    auto cpu  = field(readFile(root+"cpumask"));
    if(type<0 || code<0 || cpu<0)
      return;
    perf_event_attr attr{};
    attr.type = uint32_t(type);
    attr.size = sizeof(attr);
    attr.config = uint64_t(code);
    fd = int(syscall(SYS_perf_event_open,&attr,-1,cpu,-1,PERF_FLAG_FD_CLOEXEC));
    if(fd<0)
      Tempest::Log::i("QA DDR unavailable ",event," errno=",errno);
    }
  ~Counter() {
    if(fd>=0)
      close(fd);
    }
  int64_t value() const {
    int64_t v = -1;
    return fd>=0 && read(fd,&v,sizeof(v))==sizeof(v) ? v : -1;
    }
  };

void run() {
  Counter reads("read-bytes"), writes("write-bytes"), cycles("cycles");
  const bool caps = enabled("caps");
  std::ostringstream out;
  out << "time,temp0_mc,temp1_mc,cpu_khz,gpu_hz,rss_kb,hwm_kb,available_kb,cma_kb,swap_kb,"
         "psi_some_us,psi_full_us,swapin,swapout,allocstall,compact_fail,oom,ddr_read,ddr_write,ddr_cycles,alsa_polls,alsa_xruns,alsa_suspends,alsa_commit_errors,"
         "vk_reserved_kb,vk_alloc_calls,vk_alloc_fail,texture_kb,mip_kb\n";
  while(running) {
    auto mem = readFile("/proc/meminfo");
    auto vm = readFile("/proc/vmstat");
    auto rss = readFile("/proc/self/status");
    auto psi = readFile("/proc/pressure/memory");
    auto full = psi.find("full ");
    out << micros() << ',' << field(readFile("/sys/class/thermal/thermal_zone0/temp"))
        << ',' << field(readFile("/sys/class/thermal/thermal_zone1/temp"))
        << ',' << field(readFile("/sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq"))
        << ',' << field(readFile("/sys/class/devfreq/fde60000.gpu/cur_freq"))
        << ',' << field(rss,"VmRSS:") << ',' << field(rss,"VmHWM:") << ',' << field(mem,"MemAvailable:")
        << ',' << field(mem,"CmaFree:") << ',' << field(mem,"SwapFree:") << ',' << field(psi,"total=")
        << ',' << (full==std::string::npos ? -1 : field(psi.substr(full),"total="))
        << ',' << field(vm,"pswpin ") << ',' << field(vm,"pswpout ")
        << ',' << field(vm,"allocstall_normal ")+field(vm,"allocstall_movable ")
        << ',' << field(vm,"compact_fail ") << ',' << field(vm,"oom_kill ")
        << ',' << reads.value() << ',' << writes.value() << ',' << cycles.value()
        << ',' << alsaPolls.load() << ',' << alsaXruns.load()
        << ',' << alsaSuspends.load() << ',' << alsaCommitErrors.load()
        << ',' << deviceMemory.bytes.load()/1024 << ',' << deviceMemory.calls.load() << ',' << deviceMemory.failed.load()
        << ',' << (caps ? textures.bytes.load()/1024 : -1) << ',' << (caps ? textures.mipBytes.load()/1024 : -1) << '\n';
    std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  std::ofstream("sensors.csv") << out.str();
  }
}

void beginSensors() {
  running = true;
  sensor = std::thread(run);
  }

void endSensors() {
  running = false;
  if(sensor.joinable())
    sensor.join();
  }
}
