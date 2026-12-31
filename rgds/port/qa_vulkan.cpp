#include "qa_vulkan.h"
#include "qa.h"

#include <Tempest/Log>
#include <cmath>
#include <vector>

namespace Rgds::Qa {
namespace {
#if defined(RGDS_QA)
constexpr unsigned points = 6;
#endif
struct Timer {
#if defined(RGDS_QA)
  VkQueryPool pool = VK_NULL_HANDLE;
#endif
  VkQueryPool water = VK_NULL_HANDLE;
  bool looking = false, done = false;
#if defined(RGDS_QA)
  Us frame = 0;
  uint32_t mask = 0;
#endif
  };
Timer timers[3];
thread_local Timer* armed = nullptr;
VkDevice owner = nullptr;
#if defined(RGDS_QA)
double period = 0;
uint64_t valid = 0;

void init(VkDevice device, VkPhysicalDevice physical, uint32_t family) {
  owner = device;
  uint32_t n = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
  std::vector<VkQueueFamilyProperties> queues(n);
  vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, queues.data());
  const auto bits = queues.at(family).timestampValidBits;
  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(physical, &props);
  period = props.limits.timestampPeriod;
  VkPhysicalDeviceFeatures support{};
  vkGetPhysicalDeviceFeatures(physical,&support);
  VkFormatProperties sceneDepth{};
  vkGetPhysicalDeviceFormatProperties(physical,VK_FORMAT_R32_SFLOAT,&sceneDepth);
  Tempest::Log::i("QA r32f=",unsigned(sceneDepth.optimalTilingFeatures),
                  " filter_minmax=",int((sceneDepth.optimalTilingFeatures&VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_MINMAX_BIT)!=0));
  VkFormatProperties astc{}, bc{};
  vkGetPhysicalDeviceFormatProperties(physical,VK_FORMAT_ASTC_4x4_UNORM_BLOCK,&astc);
  vkGetPhysicalDeviceFormatProperties(physical,VK_FORMAT_BC3_UNORM_BLOCK,&bc);
  Tempest::Log::i("QA texture astc=", support.textureCompressionASTC_LDR, " bc=", support.textureCompressionBC,
                  " astc4=", unsigned(astc.optimalTilingFeatures), " bc3=", unsigned(bc.optimalTilingFeatures));
  uint32_t extCount = 0;
  vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, nullptr);
  std::vector<VkExtensionProperties> exts(extCount);
  if(vkEnumerateDeviceExtensionProperties(physical, nullptr, &extCount, exts.data())==VK_SUCCESS) {
    for(const auto& ext:exts)
      if(std::string_view(ext.extensionName).find("external_memory")!=std::string_view::npos)
        Tempest::Log::i("QA extension ", ext.extensionName);
    }
  Tempest::Log::i("QA timestamp bits=", bits, " period_ns=", period);
  if(bits==0 || period<=0)
    return;
  valid = ~uint64_t(0) >> (64-bits);
  }
#endif
}

void armGpu(unsigned slot) {
#if defined(RGDS_QA)
  armed = config().gpu ? &timers[slot] : nullptr;
#else
  armed = &timers[slot];
#endif
  }

void markGpu(VkDevice device, VkPhysicalDevice physical, uint32_t family, VkCommandBuffer cmd, std::string_view tag) {
#if defined(RGDS_QA)
  if(armed && armed->water && armed->frame==current.id) {
#else
  if(armed && armed->water) {
#endif
    if(tag=="QAW+" && !armed->looking && !armed->done) {
      vkCmdBeginQuery(cmd,armed->water,0,0);
      armed->looking = true;
      }
    if(tag=="QAW-" && armed->looking) {
      vkCmdEndQuery(cmd,armed->water,0);
      armed->looking = false;
      armed->done = true;
      }
    }
  if(!armed || tag.size()!=3 || !tag.starts_with("QA") || tag[2]<'0' || tag[2]>'5')
    return;
  const auto point = unsigned(tag[2]-'0');
  auto& t = *armed;
  if(point==0) {
#if defined(RGDS_QA)
    if(!owner)
      init(device,physical,family);
    if(valid==0) {
      armed = nullptr;
      return;
      }
    if(!t.pool) {
      VkQueryPoolCreateInfo info{};
      info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
      info.queryType = VK_QUERY_TYPE_TIMESTAMP;
      info.queryCount = points;
      if(vkCreateQueryPool(device,&info,nullptr,&t.pool)!=VK_SUCCESS) {
        Tempest::Log::e("QA query pool allocation failed");
        armed = nullptr;
        return;
        }
      }
    t.frame = current.id;
    t.mask = 0;
    vkCmdResetQueryPool(cmd,t.pool,0,points);
#else
    owner = device;
#endif
    t.looking = t.done = false;
    static const bool watch = enabled("watch");
    if(watch || current.mode==Mode::Watch) {
      if(!t.water) {
        VkQueryPoolCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = 1;
        if(vkCreateQueryPool(device,&info,nullptr,&t.water)!=VK_SUCCESS) {
          t.water = VK_NULL_HANDLE;
          Tempest::Log::e(logPrefix,"water query pool allocation failed");
          }
        }
      if(t.water)
        vkCmdResetQueryPool(cmd,t.water,0,1);
      }
    }
#if defined(RGDS_QA)
  else if(point==points-1) {
    armed = nullptr;
    } else if(!config().segments) {
    return;
    }
  if(t.frame!=current.id || (t.mask & (1u<<point))!=0)
    return;
  vkCmdWriteTimestamp(cmd, point==0 ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                      t.pool, point);
  t.mask |= 1u<<point;
#endif
  }

void readGpu(Frame& frame, unsigned slot) {
  // The normal readback fence for this slot has already signalled. Never wait on a query.
  const auto& t = timers[slot];
#if defined(RGDS_QA)
  if(!t.pool || frame.id!=t.frame || (t.mask & 33u)!=33u)
    return;
#endif
  if(t.water && t.done) {
    uint64_t samples = 0;
    if(vkGetQueryPoolResults(owner,t.water,0,1,sizeof(samples),&samples,sizeof(samples),VK_QUERY_RESULT_64_BIT)==VK_SUCCESS) {
#if defined(RGDS_QA)
      frame.waterSeen = int(samples!=0);
#endif
      wet.store(int(samples!=0),std::memory_order_relaxed);
      }
    }
#if defined(RGDS_QA)
  uint64_t ticks[points] = {};
  const auto query = [&](unsigned first, unsigned count) {
    return vkGetQueryPoolResults(owner,t.pool,first,count,count*sizeof(uint64_t),ticks+first,
                                 sizeof(uint64_t),VK_QUERY_RESULT_64_BIT)==VK_SUCCESS;
    };
  const bool all = t.mask==(1u<<points)-1;
  if(all ? !query(0,points) : (!query(0,1) || !query(points-1,1)))
    return;
  const auto us = [&](unsigned a,unsigned b) {
    return Us(std::llround(double((ticks[b]-ticks[a])&valid)*period/1000.0));
    };
  frame.gpu = us(0,5);
  // These two values remain in device ticks. Do not align either with
  // the CPU or KMS clock without a separate calibrated timestamp.
  frame.gpuStart = ticks[0]&valid;
  frame.gpuEnd = ticks[5]&valid;
  if(all) {
    frame.prepareGpu  = us(0,1);
    frame.geometryGpu = us(1,2);
    frame.lightGpu    = us(2,3);
    frame.postGpu     = us(3,4);
    frame.copyGpu     = us(4,5);
    }
#endif
  }

void stopGpu() {
  stopPrime();
  for(auto& t:timers) {
    if(t.water)
      vkDestroyQueryPool(owner,t.water,nullptr);
#if defined(RGDS_QA)
    if(t.pool)
      vkDestroyQueryPool(owner,t.pool,nullptr);
#endif
    t = {};
    }
  owner = nullptr;
  }
}
