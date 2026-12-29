#include <vulkan/vulkan.h>
#include <SDL.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <cstdio>
#include <initializer_list>
#include <fcntl.h>
#include <unistd.h>

int main() {
  if(SDL_Init(SDL_INIT_JOYSTICK)==0) {
    for(int i=0; i<SDL_NumJoysticks(); ++i) {
      auto* pad=SDL_JoystickOpen(i);
      if(!pad) continue;
      printf("Pad %s axes=%d buttons=%d\n",SDL_JoystickName(pad),SDL_JoystickNumAxes(pad),SDL_JoystickNumButtons(pad));
      SDL_JoystickClose(pad);
    }
    SDL_Quit();
  }
  int fd=open("/dev/dri/card0",O_RDWR);
  if(fd>=0) {
    auto* res=drmModeGetResources(fd);
    if(res) {
      for(int i=0; i<res->count_connectors; ++i) {
        auto* c=drmModeGetConnector(fd,res->connectors[i]);
        if(!c) continue;
        auto* e=drmModeGetEncoder(fd,c->encoder_id);
        printf("DSI-%u id=%u crtc=%u modes=%d\n",c->connector_type_id,c->connector_id,e?e->crtc_id:0,c->count_modes);
        if(e) drmModeFreeEncoder(e);
        drmModeFreeConnector(c);
      }
      drmModeFreeResources(res);
    }
    close(fd);
  }
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.apiVersion=VK_API_VERSION_1_3;
  VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  info.pApplicationInfo=&app;
  VkInstance instance;
  if(vkCreateInstance(&info,nullptr,&instance)!=VK_SUCCESS) return 1;
  uint32_t count=1;
  VkPhysicalDevice physical;
  if(vkEnumeratePhysicalDevices(instance,&count,&physical)!=VK_SUCCESS || !count) return 2;
  VkPhysicalDeviceProperties p{};
  VkPhysicalDeviceFeatures f{};
  vkGetPhysicalDeviceProperties(physical,&p);
  vkGetPhysicalDeviceFeatures(physical,&f);
  printf("%s VK %u.%u BC=%u ETC=%u shaderInt64=%u storageImage=%u\n",p.deviceName,VK_API_VERSION_MAJOR(p.apiVersion),VK_API_VERSION_MINOR(p.apiVersion),f.textureCompressionBC,f.textureCompressionETC2,f.shaderInt64,f.shaderStorageImageExtendedFormats);
  for(auto format:{VK_FORMAT_R16_UNORM,VK_FORMAT_R32_UINT,VK_FORMAT_B10G11R11_UFLOAT_PACK32,VK_FORMAT_R32G32B32A32_SFLOAT,VK_FORMAT_D32_SFLOAT}) {
    VkFormatProperties prop{};
    vkGetPhysicalDeviceFormatProperties(physical,format,&prop);
    printf("format %d features=%x\n",format,prop.optimalTilingFeatures);
  }
  vkDestroyInstance(instance,nullptr);
}
