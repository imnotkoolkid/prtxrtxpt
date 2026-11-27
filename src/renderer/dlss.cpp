#include "dlss.hpp"
#ifdef PRTX_DLSS
#include <DirectXMath.h>
#include <algorithm>
#include <cmath>
#include <filesystem>

namespace
{
constexpr char projectId[] = "bea38f86-3948-4778-8ec8-8723a82eda68";
const wchar_t *dataPath()
{
    static const auto path = std::filesystem::temp_directory_path().wstring();
    return path.c_str();
}
} // namespace
bool Dlss::extensions(VkInstance instance, VkPhysicalDevice gpu, std::vector<const char *> &names,
                      const std::vector<vk::ExtensionProperties> &supported)
{
    NVSDK_NGX_FeatureDiscoveryInfo query{};
    query.SDKVersion = NVSDK_NGX_Version_API;
    query.FeatureID = NVSDK_NGX_Feature_RayReconstruction;
    query.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Project_Id;
    query.Identifier.v.ProjectDesc = {projectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0"};
    query.ApplicationDataPath = dataPath();
    VkExtensionProperties *props{};
    uint32_t count{};
    auto status = gpu ? NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements(instance, gpu, &query, &count, &props)
                      : NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements(&query, &count, &props);
    if (NVSDK_NGX_FAILED(status))
        return false;
    auto result = names;
    for (uint32_t i = 0; i < count; ++i)
    {
        auto found = std::find_if(supported.begin(), supported.end(),
                                  [&](auto &x) { return strcmp(x.extensionName, props[i].extensionName) == 0; });
        if (found == supported.end())
            return false;
        if (std::none_of(result.begin(), result.end(), [&](auto n) { return strcmp(n, found->extensionName) == 0; }))
            result.push_back(found->extensionName);
    }
    names.swap(result);
    return true;
}
void Dlss::init(VkInstance instance, Resources &gpu)
{
    if (NVSDK_NGX_FAILED(NVSDK_NGX_VULKAN_Init_with_ProjectID(projectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0",
                                                              dataPath(), instance, gpu.physical, gpu.device,
                                                              vkGetInstanceProcAddr, vkGetDeviceProcAddr)))
        return;
    device = gpu.device;
    int supported{};
    available = NVSDK_NGX_SUCCEED(NVSDK_NGX_VULKAN_GetCapabilityParameters(&params)) &&
                NVSDK_NGX_SUCCEED(params->Get(NVSDK_NGX_Parameter_SuperSamplingDenoising_Available, &supported)) &&
                supported;
}
void Dlss::release()
{
    if (feature)
        NVSDK_NGX_VULKAN_ReleaseFeature(feature);
    feature = nullptr;
}
Dlss::~Dlss()
{
    release();
    if (params)
        NVSDK_NGX_VULKAN_DestroyParameters(params);
    if (device)
        NVSDK_NGX_VULKAN_Shutdown1(device);
}
void Dlss::create(vk::CommandBuffer cmd, vk::Extent2D input, vk::Extent2D output)
{
    NVSDK_NGX_DLSSD_Create_Params create{};
    create.InWidth = input.width;
    create.InHeight = input.height;
    create.InTargetWidth = output.width;
    create.InTargetHeight = output.height;
    create.InUseHWDepth = NVSDK_NGX_DLSS_Depth_Type_Linear;
    create.InRoughnessMode = NVSDK_NGX_DLSS_Roughness_Mode_Packed;
    create.InPerfQualityValue =
        input == output ? NVSDK_NGX_PerfQuality_Value_DLAA : NVSDK_NGX_PerfQuality_Value_MaxQuality;
    create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
    if (NVSDK_NGX_FAILED(NGX_VULKAN_CREATE_DLSSD_EXT1(device, cmd, 1, 1, &feature, params, &create)))
        available = false;
}
bool Dlss::evaluate(vk::CommandBuffer cmd, vk::Extent2D input, vk::Extent2D output, std::array<Texture, 6> &guides,
                    Texture &exposure, Texture &result, Camera cam, float jitterX, float jitterY, bool reset)
{
    if (!feature)
        return false;
    auto image = [](Texture &t, VkFormat fmt, vk::Extent2D size, bool rw = false) {
        return NVSDK_NGX_Create_ImageView_Resource_VK(*t.view, *t.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, fmt,
                                                      size.width, size.height, rw);
    };
    auto color = image(guides[0], VK_FORMAT_R16G16B16A16_SFLOAT, input);
    auto spec = image(guides[1], VK_FORMAT_R16G16B16A16_SFLOAT, input);
    auto normal = image(guides[2], VK_FORMAT_R16G16B16A16_SFLOAT, input);
    auto depth = image(guides[3], VK_FORMAT_R32_SFLOAT, input);
    auto motion = image(guides[4], VK_FORMAT_R16G16_SFLOAT, input);
    auto diffuse = image(guides[5], VK_FORMAT_R16G16B16A16_SFLOAT, input);
    auto exposureResource = image(exposure, VK_FORMAT_R32_SFLOAT, vk::Extent2D(1, 1));
    auto out = image(result, VK_FORMAT_R16G16B16A16_SFLOAT, output, true);
    using namespace DirectX;
    auto forward = XMVectorSet(-sin(cam.yaw) * cos(cam.pitch), sin(cam.pitch), -cos(cam.yaw) * cos(cam.pitch), 0);
    auto up = XMVectorSet(sin(cam.yaw) * sin(cam.pitch), cos(cam.pitch), cos(cam.yaw) * sin(cam.pitch), 0);
    XMFLOAT4X4 view, clip;
    XMStoreFloat4x4(&view, XMMatrixLookToRH(XMVectorSet(cam.pos.x, cam.pos.y, cam.pos.z, 1), forward, up));
    XMStoreFloat4x4(&clip, XMMatrixPerspectiveFovRH(XM_PIDIV2, float(output.width) / output.height, .01f, 4096.f));
    NVSDK_NGX_VK_DLSSD_Eval_Params eval{};
    eval.pInExposureTexture = &exposureResource;
    eval.pInColor = &color;
    eval.pInOutput = &out;
    eval.pInDiffuseAlbedo = &diffuse;
    eval.pInSpecularAlbedo = &spec;
    eval.pInNormals = &normal;
    eval.pInDepth = &depth;
    eval.pInMotionVectors = &motion;
    eval.pInWorldToViewMatrix = &view._11;
    eval.pInViewToClipMatrix = &clip._11;
    eval.InRenderSubrectDimensions = {input.width, input.height};
    eval.InReset = reset;
    eval.InMVScaleX = eval.InMVScaleY = eval.InPreExposure = eval.InExposureScale = 1.f;
    eval.InJitterOffsetX = -jitterX;
    eval.InJitterOffsetY = -jitterY;
    available = NVSDK_NGX_SUCCEED(NGX_VULKAN_EVALUATE_DLSSD_EXT(cmd, feature, params, &eval));
    return available;
}
#endif
