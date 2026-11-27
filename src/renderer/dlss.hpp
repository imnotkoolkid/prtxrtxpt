#pragma once
#include "resources.hpp"
#include "world/map.hpp"
#include <array>
#include <vector>

#ifdef PRTX_DLSS
#include <nvsdk_ngx_helpers_vk.h>
#include <nvsdk_ngx_helpers_dlssd_vk.h>
class Dlss
{
  public:
    static bool extensions(VkInstance, VkPhysicalDevice, std::vector<const char *> &,
                           const std::vector<vk::ExtensionProperties> &);
    void init(VkInstance, Resources &);
    ~Dlss();
    bool available{};
    void release();
    void create(vk::CommandBuffer, vk::Extent2D input, vk::Extent2D output);
    bool evaluate(vk::CommandBuffer, vk::Extent2D input, vk::Extent2D output, std::array<Texture, 6> &guides,
                  Texture &exposure, Texture &result, Camera, float jitterX, float jitterY, bool reset);

  private:
    VkDevice device{};
    NVSDK_NGX_Parameter *params{};
    NVSDK_NGX_Handle *feature{};
};
#endif
