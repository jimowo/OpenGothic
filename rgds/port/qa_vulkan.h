#pragma once

#include "gapi/vulkan/vulkan_sdk.h"
#include <string_view>
#include <vector>

namespace Rgds::Qa {
void primeExtensions(VkInstance instance, VkPhysicalDevice gpu, std::vector<const char*>& requested);
bool copyToPanel(VkDevice device, uint32_t family, VkCommandBuffer cmd, VkImage image, VkFormat fmt, VkImageLayout layout,
                 const VkBufferImageCopy& src);
void stopPrime();
void markGpu(VkDevice device, VkPhysicalDevice physical, uint32_t family, VkCommandBuffer cmd, std::string_view tag);
}
