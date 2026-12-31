#include "qa_vulkan.h"
#include "qa.h"
#include "rgds.h"

#include <Tempest/Log>
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <unistd.h>

namespace Rgds::Qa {
namespace {
struct Surface {
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  uint32_t pitch = 0;
  };

VkDevice owner = VK_NULL_HANDLE;
std::vector<Surface> surfaces;
bool available = false;
bool dedicated = false;

bool importSurface(VkDevice device, Surface& s, unsigned index) {
  const auto query = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
      vkGetDeviceProcAddr(device,"vkGetMemoryFdPropertiesKHR"));
  if(!query)
    return false;
  uint64_t size = 0;
  const int fd = Tempest::RgdsApi::primeFd(index,s.pitch,size);
  if(fd<0)
    return false;
  constexpr auto dma = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkMemoryFdPropertiesKHR props{};
  props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
  VkExternalMemoryBufferCreateInfo external{};
  external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
  external.handleTypes = dma;
  VkBufferCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  info.pNext = &external;
  info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  info.size = size;
  if(s.pitch<640*4 || s.pitch%4!=0 || size<480u*s.pitch ||
     query(device,dma,fd,&props)!=VK_SUCCESS ||
     vkCreateBuffer(device,&info,nullptr,&s.buffer)!=VK_SUCCESS) {
    close(fd);
    return false;
    }
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(device,s.buffer,&req);
  const auto mask = req.memoryTypeBits&props.memoryTypeBits;
  VkMemoryDedicatedAllocateInfo target{};
  target.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  target.buffer = s.buffer;
  VkImportMemoryFdInfoKHR source{};
  source.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
  source.pNext = dedicated ? &target : nullptr;
  source.fd = fd;
  source.handleType = dma;
  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.pNext = &source;
  alloc.allocationSize = size;
  alloc.memoryTypeIndex = unsigned(std::countr_zero(mask));
  if(!mask || req.size>size || vkAllocateMemory(device,&alloc,nullptr,&s.memory)!=VK_SUCCESS) {
    close(fd);
    return false;
    }
  // A successful allocation transfers ownership of the fd to Vulkan.
  return vkBindBufferMemory(device,s.buffer,s.memory,0)==VK_SUCCESS;
  }

bool init(VkDevice device) {
  owner = device;
  const auto count = Tempest::RgdsApi::surfaceCount();
  if(count<config().slots+1)
    return false;
  surfaces.resize(count);
  for(unsigned i=0; i<count; ++i)
    if(!importSurface(device,surfaces[i],i))
      return false;
  Tempest::Log::i(logPrefix,"PRIME XB24 pitch=",surfaces.front().pitch," buffers=",count);
  return true;
  }
}

void primeExtensions(VkInstance instance, VkPhysicalDevice gpu, std::vector<const char*>& requested) {
  if(!usePrime())
    return;
  uint32_t count = 0;
  if(vkEnumerateDeviceExtensionProperties(gpu,nullptr,&count,nullptr)!=VK_SUCCESS)
    return;
  std::vector<VkExtensionProperties> extensions(count);
  if(vkEnumerateDeviceExtensionProperties(gpu,nullptr,&count,extensions.data())!=VK_SUCCESS)
    return;
  const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(
      vkGetInstanceProcAddr(instance,"vkGetPhysicalDeviceExternalBufferProperties"));
  VkPhysicalDeviceProperties props{};
  vkGetPhysicalDeviceProperties(gpu,&props);
  if(!query || props.apiVersion<VK_API_VERSION_1_1) {
    Tempest::Log::i(logPrefix,"PRIME CPU fallback external buffer query unavailable");
    return;
    }
  if(enabled("caps")) {
    const auto formats = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        vkGetInstanceProcAddr(instance,"vkGetPhysicalDeviceImageFormatProperties2"));
    if(formats!=nullptr) {
      for(auto fmt:{VK_FORMAT_R8G8B8A8_UNORM,VK_FORMAT_B8G8R8A8_UNORM}) {
        VkPhysicalDeviceExternalImageFormatInfo dma{};
        dma.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
        dma.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkPhysicalDeviceImageFormatInfo2 input{};
        input.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        input.pNext = &dma;
        input.format = fmt;
        input.type = VK_IMAGE_TYPE_2D;
        input.tiling = VK_IMAGE_TILING_LINEAR;
        input.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkExternalImageFormatProperties ext{};
        ext.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
        VkImageFormatProperties2 image{};
        image.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        image.pNext = &ext;
        const auto status = formats(gpu,&input,&image);
        Tempest::Log::i("QA DMA linear format=",int(fmt)," status=",int(status),
                        " features=",ext.externalMemoryProperties.externalMemoryFeatures,
                        " max=",image.imageFormatProperties.maxExtent.width,"x",image.imageFormatProperties.maxExtent.height);
        }
      }
    VkPhysicalDeviceMemoryProperties mem{};
    vkGetPhysicalDeviceMemoryProperties(gpu,&mem);
    for(uint32_t i=0; i<mem.memoryTypeCount; ++i)
      Tempest::Log::i("QA memory type=",i," flags=",mem.memoryTypes[i].propertyFlags," heap=",mem.memoryTypes[i].heapIndex);
    }
  VkPhysicalDeviceExternalBufferInfo info{};
  info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
  info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkExternalBufferProperties external{};
  external.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
  query(gpu,&info,&external);
  const auto& support = external.externalMemoryProperties;
  if((support.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)==0 ||
     (support.compatibleHandleTypes & info.handleType)==0) {
    Tempest::Log::i(logPrefix,"PRIME CPU fallback DMA buffer not importable");
    return;
    }
  dedicated = (support.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)!=0;
  Tempest::Log::i(logPrefix,"PRIME features=",support.externalMemoryFeatures," dedicated=",int(dedicated));
  constexpr const char* required[] = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                                     VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                     VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME};
  for(auto name:required) {
    if(std::none_of(extensions.begin(),extensions.end(),[name](const auto& e) {
      return std::string_view(e.extensionName)==name;
      })) {
      Tempest::Log::i(logPrefix,"PRIME CPU fallback missing ",name);
      return;
      }
    }
  requested.insert(requested.end(),std::begin(required),std::end(required));
  available = true;
  }

bool copyToPanel(VkDevice device, uint32_t family, VkCommandBuffer cmd, VkImage image, VkFormat fmt, VkImageLayout layout,
                 const VkBufferImageCopy& src) {
#if defined(RGDS_QA)
  if(!available || !current.display())
#else
  if(!available)
#endif
    return false;
  if(fmt!=VK_FORMAT_R8G8B8A8_UNORM || src.imageExtent.width!=640 || src.imageExtent.height!=480 ||
     src.bufferOffset!=0 || (!owner && !init(device))) {
    Tempest::Log::i(logPrefix,"PRIME CPU fallback format=",int(fmt));
    available = false;
    return false;
    }
  const int id = Tempest::RgdsApi::reserveSurface();
  if(id<0)
    return false;
  auto& surface = surfaces[size_t(id)];
  auto region = src;
  region.bufferRowLength = surface.pitch/4;
  // Never acquire a surface that the display is scanning or waiting to scan.
  // The slot fence signals before the KMS page flip is submitted.
  VkBufferMemoryBarrier transfer{};
  transfer.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  transfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
  transfer.dstQueueFamilyIndex = family;
  transfer.buffer = surface.buffer;
  transfer.size = VK_WHOLE_SIZE;
  transfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,
                       0,nullptr,1,&transfer,0,nullptr);
  vkCmdCopyImageToBuffer(cmd,image,layout,surface.buffer,1,&region);
  transfer.srcQueueFamilyIndex = family;
  transfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
  transfer.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  transfer.dstAccessMask = 0;
  VkMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,
                       1,&barrier,1,&transfer,0,nullptr);
  current.prime = id;
#if defined(RGDS_QA)
  // Keep an independent CPU mirror for validating the captured frames.
  return !current.capture && !current.compare;
#else
  return true;
#endif
  }

void stopPrime() {
  for(auto& s:surfaces) {
    if(s.buffer)
      vkDestroyBuffer(owner,s.buffer,nullptr);
    if(s.memory)
      vkFreeMemory(owner,s.memory,nullptr);
    }
  owner = VK_NULL_HANDLE;
  available = false;
  surfaces.clear();
  }
}
