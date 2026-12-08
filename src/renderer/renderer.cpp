#include "renderer.hpp"
#include "trace.hpp"
#include <DirectXMath.h>
#include <wincodec.h>
#include <winrt/base.h>
#pragma comment(lib, "windowscodecs.lib")
#include <algorithm>
#include <array>
#include <cmath>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <vulkan/vulkan.hpp>

namespace
{
using namespace DirectX;
constexpr uint32_t vertexCode[] =
#include "map.vert.inc"
    ;
constexpr uint32_t fragmentCode[] =
#include "map.frag.inc"
    ;

struct Frame   { vk::UniqueFence fence; vk::UniqueSemaphore acquired; vk::UniqueCommandBuffer cmd; bool timed = false; };
struct Target  { Texture depth; vk::UniqueImageView color; vk::UniqueFramebuffer framebuffer;
                 vk::UniqueSemaphore presented; };
struct Swap    { vk::Extent2D extent; vk::UniqueSwapchainKHR chain; std::vector<Target> targets;
                 bool reflexEnabled = false; bool fseAllowed = false; HMONITOR monitor{}; };

using Frustum = std::array<std::array<float, 4>, 6>;

Frustum chunkFrustum(XMFLOAT4X4 const &m)
{
    Frustum f;
    for (int i = 0; i < 6; ++i)
    {
        auto &p = f[i];
        int axis = i / 2;
        float sign = i % 2 ? -1.f : 1.f;
        for (int j = 0; j < 4; ++j)
            p[j] = (i == 4 ? 0 : m.m[j][3]) + sign * m.m[j][axis];
        p[3] += 8 * (std::abs(p[0]) + std::abs(p[1]) + std::abs(p[2]));
    }
    return f;
}
} 

struct Renderer::State : Resources
{
    HWND hwnd;
    vk::UniqueInstance instance;
    vk::UniqueSurfaceKHR surface;
    uint32_t family{};
    vk::UniqueDevice device;
    vk::Queue queue;
    vk::UniqueCommandPool pool;
    vk::UniqueCommandBuffer transferCommand;
    vk::UniqueFence transferFence;
    vk::UniqueDescriptorSetLayout descriptors;
    vk::UniquePipelineLayout layout;
    vk::Format colorFormat{}, depthFormat{};
    vk::UniqueRenderPass pass;
    vk::UniquePipeline opaquePipeline, cutoutPipeline;
    Texture atlas, roughnessAtlas;
    vk::UniqueSampler sampler;
    vk::UniqueDescriptorPool descriptorPool;
    vk::DescriptorSet set;
    std::unique_ptr<TraceRenderer> tracer;
    bool rasterDirty = true;
    double cpuMs{};
    Buffer vertices;
    std::vector<Batch> batches;
    std::vector<uint32_t> visible;
    std::array<Frame, 2> frames;
    size_t frameIndex{};
    std::unique_ptr<Swap> swap;
    vk::UniqueQueryPool timestamps;
    uint64_t tickMask{};
    double msPerTick{}, gpuMs = -1;
    std::string gpuName;

    bool hasReflex{};
    vk::UniqueSemaphore sleepSemaphore;
    uint64_t sleepValue{}, presentId{};
    PFN_vkSetLatencySleepModeNV setSleepMode{};
    PFN_vkLatencySleepNV latencySleep{};
    PFN_vkSetLatencyMarkerNV setMarker{};
    uint64_t latencyFrame{};
    void mark(VkLatencyMarkerNV marker)
    {
        if (!swap || !swap->reflexEnabled) return;
        VkSetLatencyMarkerInfoNV info{VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV};
        info.presentID = latencyFrame;
        info.marker = marker;
        setMarker(*device,*swap->chain,&info);
    }

    bool hasFseExt = false, wantFullScreen = true, wantAcquire = true, fseAcquired = false;
    PFN_vkAcquireFullScreenExclusiveModeEXT pfnAcquireFse = nullptr;
    PFN_vkReleaseFullScreenExclusiveModeEXT pfnReleaseFse = nullptr;

    explicit State(HWND window) : hwnd(window)
    {
        std::vector<const char *> exts = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
        auto instProps = vk::enumerateInstanceExtensionProperties();
        bool hasSurfCaps2 = std::any_of(instProps.begin(), instProps.end(), [](auto e) {
            return strcmp(e.extensionName, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0;
        });
        if (std::any_of(instProps.begin(), instProps.end(), [](const auto &ext) {
            return strcmp(ext.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0;
        })) exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        if (hasSurfCaps2) exts.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);

#ifdef PRTX_DLSS
        bool ngxExtensions = Dlss::extensions(nullptr,nullptr,exts,instProps);
#endif
        vk::ApplicationInfo appInfo("PRTX Map Viewer", 1, nullptr, 0, VK_API_VERSION_1_3);
        instance = vk::createInstanceUnique(
            vk::InstanceCreateInfo().setPApplicationInfo(&appInfo).setPEnabledExtensionNames(exts));
        surface = instance->createWin32SurfaceKHRUnique(
            vk::Win32SurfaceCreateInfoKHR({}, GetModuleHandleW(nullptr), hwnd));

        auto adapters = instance->enumeratePhysicalDevices();
        std::stable_partition(adapters.begin(),adapters.end(),[](auto gpu) {
            auto p=gpu.getProperties();
            return p.vendorID==0x10de && p.deviceType==vk::PhysicalDeviceType::eDiscreteGpu;
        });
        for (auto gpu : adapters)
        {
            auto ext = gpu.enumerateDeviceExtensionProperties();
            auto hasExt = [&](const char *name) {
                return std::any_of(ext.begin(), ext.end(), [&](auto e) { return strcmp(e.extensionName, name) == 0; });
            };
            if (gpu.getProperties().apiVersion < VK_API_VERSION_1_3 || !hasExt(VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;

            auto families = gpu.getQueueFamilyProperties();
            for (uint32_t i = 0; i < families.size(); ++i)
            {
                if ((families[i].queueFlags & vk::QueueFlagBits::eGraphics) &&
                    (families[i].queueFlags & vk::QueueFlagBits::eCompute) && gpu.getSurfaceSupportKHR(i, *surface))
                {
                    auto features = gpu.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceTimelineSemaphoreFeatures, vk::PhysicalDevicePresentIdFeaturesKHR>();
                    hasReflex = hasExt(VK_NV_LOW_LATENCY_2_EXTENSION_NAME) && hasExt(VK_KHR_PRESENT_ID_EXTENSION_NAME)
                        && features.get<vk::PhysicalDeviceTimelineSemaphoreFeatures>().timelineSemaphore
                        && features.get<vk::PhysicalDevicePresentIdFeaturesKHR>().presentId;
                    physical  = gpu;
                    family    = i;
                    hasFseExt = hasSurfCaps2 && hasExt(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
                    auto props = gpu.getProperties();
                    gpuName    = props.deviceName.data();
                    if (auto bits = families[i].timestampValidBits)
                    {
                        tickMask  = UINT64_MAX >> (64 - bits);
                        msPerTick = props.limits.timestampPeriod * 1e-6;
                    }
                    break;
                }
            }
            if (physical) break;
        }
        if (!physical)
            throw std::runtime_error("A Vulkan 1.3 graphics and compute queue with presentation support is required.");

        float priority = 1;
        vk::DeviceQueueCreateInfo qi({}, family, 1, &priority);
        std::vector<const char *> devExts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        if (hasFseExt) devExts.push_back(VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME);
        auto cacheFeatures = physical.getFeatures2<vk::PhysicalDeviceFeatures2, vk::PhysicalDeviceVulkan12Features, vk::PhysicalDevice16BitStorageFeatures>();
        auto &v12 = cacheFeatures.get<vk::PhysicalDeviceVulkan12Features>();
        cacheSupported = cacheFeatures.get<vk::PhysicalDeviceFeatures2>().features.shaderInt64 &&
            v12.bufferDeviceAddress && v12.shaderFloat16 && v12.shaderBufferInt64Atomics &&
            cacheFeatures.get<vk::PhysicalDevice16BitStorageFeatures>().storageBuffer16BitAccess;
        vk::PhysicalDevice16BitStorageFeatures narrow;
        narrow.storageBuffer16BitAccess = cacheSupported;
        vk::PhysicalDeviceVulkan12Features modern;
        modern.bufferDeviceAddress = modern.shaderFloat16 = modern.shaderBufferInt64Atomics = cacheSupported;
        modern.timelineSemaphore = hasReflex;
        vk::PhysicalDeviceFeatures core;
        core.shaderInt64 = cacheSupported;
        core.shaderStorageImageExtendedFormats = cacheFeatures.get<vk::PhysicalDeviceFeatures2>().features.shaderStorageImageExtendedFormats;
        rrFormatsSupported = core.shaderStorageImageExtendedFormats;
        vk::PhysicalDevicePresentIdFeaturesKHR idFeature(true);
        modern.pNext = &narrow;
        if (hasReflex) narrow.pNext = &idFeature;
        if (hasReflex)
        {
            devExts.push_back(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
            devExts.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
        }
#ifdef PRTX_DLSS
        auto deviceExtensions = physical.enumerateDeviceExtensionProperties();
        ngxExtensions = ngxExtensions && physical.getProperties().vendorID == 0x10de &&
            Dlss::extensions(*instance,physical,devExts,deviceExtensions);
#endif
        auto create = vk::DeviceCreateInfo({}, qi, {}, devExts);
        create.pNext = &modern;
        create.pEnabledFeatures = &core;
        device = physical.createDeviceUnique(create);
        if (hasReflex)
        {
            vk::SemaphoreTypeCreateInfo type(vk::SemaphoreType::eTimeline);
            sleepSemaphore = device->createSemaphoreUnique(vk::SemaphoreCreateInfo({}, &type));
            setSleepMode = reinterpret_cast<PFN_vkSetLatencySleepModeNV>(device->getProcAddr("vkSetLatencySleepModeNV"));
            latencySleep = reinterpret_cast<PFN_vkLatencySleepNV>(device->getProcAddr("vkLatencySleepNV"));
            setMarker = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(device->getProcAddr("vkSetLatencyMarkerNV"));
            hasReflex = setSleepMode && latencySleep && setMarker;
        }

        Resources::device = *device;
        if (hasFseExt)
        {
            pfnAcquireFse = reinterpret_cast<PFN_vkAcquireFullScreenExclusiveModeEXT>(
                vkGetDeviceProcAddr(*device, "vkAcquireFullScreenExclusiveModeEXT"));
            pfnReleaseFse = reinterpret_cast<PFN_vkReleaseFullScreenExclusiveModeEXT>(
                vkGetDeviceProcAddr(*device, "vkReleaseFullScreenExclusiveModeEXT"));
            hasFseExt = pfnAcquireFse && pfnReleaseFse;
        }

        if (tickMask)
            timestamps = device->createQueryPoolUnique(
                {{}, vk::QueryType::eTimestamp, uint32_t(frames.size() * 2)});
        queue = device->getQueue(family, 0);
        pool  = device->createCommandPoolUnique({vk::CommandPoolCreateFlagBits::eResetCommandBuffer, family});
        transferCommand=command();
        transferFence=device->createFenceUnique({});
        for (auto &f : frames)
        {
            f.cmd      = command();
            f.acquired = device->createSemaphoreUnique({});
            f.fence    = device->createFenceUnique({vk::FenceCreateFlagBits::eSignaled});
        }

        vk::DescriptorSetLayoutBinding binding(0, vk::DescriptorType::eCombinedImageSampler, 1,
                                               vk::ShaderStageFlagBits::eFragment);
        descriptors = device->createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo({}, binding));
        vk::PushConstantRange pc(vk::ShaderStageFlagBits::eVertex, 0, 64);
        layout = device->createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo({}, *descriptors, pc));
        loadAtlas();
        tracer = std::make_unique<TraceRenderer>(*this, *atlas.view, *roughnessAtlas.view, *sampler,
            [this](auto record) { transfer(record); });
#ifdef PRTX_DLSS
        if (ngxExtensions && rrFormatsSupported) tracer->dlss.init(*instance,*this);
#endif
    }

    ~State()
    {
        if (device) { vkDeviceWaitIdle(*device); releaseFse(); }
    }

    vk::UniqueCommandBuffer command()
    {
        return std::move(device->allocateCommandBuffersUnique(
            {*pool, vk::CommandBufferLevel::ePrimary, 1})[0]);
    }

    template <class F> void transfer(F record)
    {
        auto c=*transferCommand;c.reset();
        c.begin({vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
        record(c);c.end();
        vk::SubmitInfo info;
        info.setCommandBuffers(c);
        queue.submit(info,*transferFence);
        if(device->waitForFences(*transferFence,true,UINT64_MAX)!=vk::Result::eSuccess)
            throw std::runtime_error("Scene upload failed.");
        device->resetFences(*transferFence);
    }

    Texture uploadAtlas(const void *pixels, size_t bytes, vk::Format format)
    {
        auto staging = stage(pixels, bytes);
        auto aspect  = vk::ImageAspectFlagBits::eColor;
        auto image = texture({512, 512}, format,
                        vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled, aspect);
        transfer([&](vk::CommandBuffer c) {
            vk::ImageMemoryBarrier b({}, vk::AccessFlagBits::eTransferWrite,
                                     vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                                     VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                     *image.image, {aspect, 0, 1, 0, 1});
            c.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                              vk::PipelineStageFlagBits::eTransfer, {}, {}, {}, b);
            c.copyBufferToImage(*staging.handle, *image.image, b.newLayout,
                                vk::BufferImageCopy(0, 0, 0, {aspect, 0, 0, 1}, {0, 0, 0}, {512, 512, 1}));
            b.oldLayout = b.newLayout;
            b.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            b.srcAccessMask = b.dstAccessMask;
            b.dstAccessMask = vk::AccessFlagBits::eShaderRead;
            c.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                              vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader, {}, {}, {}, b);
        });
        return image;
    }

    void loadAtlas()
    {
        auto module = GetModuleHandleW(nullptr);
        auto resource = [&](int id, DWORD &bytes) {
            auto r = FindResourceW(module, MAKEINTRESOURCEW(id), RT_RCDATA);
            bytes = r ? SizeofResource(module,r) : 0;
            auto data = r ? LockResource(LoadResource(module,r)) : nullptr;
            if (!data || !bytes) throw std::runtime_error("Missing embedded atlas.");
            return static_cast<BYTE *>(data);
        };
        DWORD bytes{};
        auto color = resource(101,bytes);
        if (bytes != 512*512*4) throw std::runtime_error("Invalid color atlas size.");
        atlas = uploadAtlas(color,bytes,vk::Format::eR8G8B8A8Unorm);

        auto png = resource(103,bytes);
        auto factory = winrt::create_instance<IWICImagingFactory>(CLSID_WICImagingFactory);
        winrt::com_ptr<IWICStream> stream;
        winrt::check_hresult(factory->CreateStream(stream.put()));
        winrt::check_hresult(stream->InitializeFromMemory(png,bytes));
        winrt::com_ptr<IWICBitmapDecoder> decoder;
        winrt::check_hresult(factory->CreateDecoderFromStream(stream.get(),nullptr,WICDecodeMetadataCacheOnLoad,decoder.put()));
        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        winrt::check_hresult(decoder->GetFrame(0,frame.put()));
        UINT width{}, height{};
        winrt::check_hresult(frame->GetSize(&width,&height));
        if (width!=512 || height!=512) throw std::runtime_error("Roughness atlas must be 512 x 512 pixels.");
        winrt::com_ptr<IWICBitmapSource> gray;
        winrt::check_hresult(WICConvertBitmapSource(GUID_WICPixelFormat8bppGray,frame.get(),gray.put()));
        std::vector<BYTE> levels(width*height);
        winrt::check_hresult(gray->CopyPixels(nullptr,width,UINT(levels.size()),levels.data()));
        roughnessAtlas = uploadAtlas(levels.data(),levels.size(),vk::Format::eR8Unorm);
        sampler = device->createSamplerUnique({});
        vk::DescriptorPoolSize capacity(vk::DescriptorType::eCombinedImageSampler, 1);
        descriptorPool = device->createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo({}, 1, capacity));
        set = device->allocateDescriptorSets(vk::DescriptorSetAllocateInfo(*descriptorPool, *descriptors))[0];
        vk::DescriptorImageInfo imgInfo(*sampler, *atlas.view, vk::ImageLayout::eShaderReadOnlyOptimal);
        device->updateDescriptorSets(
            vk::WriteDescriptorSet(set, 0, 0, vk::DescriptorType::eCombinedImageSampler, imgInfo), {});
    }

    void releaseFse()
    {
        if (fseAcquired && swap && pfnReleaseFse) pfnReleaseFse(*device, *swap->chain);
        fseAcquired = false;
    }

    void acquireFse()
    {
        if (!hasFseExt || !wantFullScreen || !wantAcquire || fseAcquired || !swap || !swap->fseAllowed)
            return;
        if (pfnAcquireFse(*device, *swap->chain) == VK_SUCCESS)
            fseAcquired = true;
    }

    void dropSwapchain() { device->waitIdle(); releaseFse(); swap.reset(); }

    void createPipelines(vk::Format colorFmt, vk::Format depthFmt);
    void rebuild(vk::Extent2D size);
    bool draw(Camera const &, bool, const TraceSettings &);
    void rebuildRaster();
};

Renderer::Renderer(HWND h) : s(std::make_unique<State>(h)) {}
Renderer::~Renderer() = default;

void Renderer::setFullScreen(bool fullscreen, bool acquire)
{
    bool modeChanged  = (s->wantFullScreen != fullscreen);
    s->wantFullScreen = fullscreen;
    s->wantAcquire    = fullscreen && acquire;
    if (modeChanged) { s->dropSwapchain(); return; }
    if (s->wantAcquire) s->acquireFse();
    else                s->releaseFse();
}

void Renderer::upload(Map &map)
{
    s->tracer->load(map.world);
    s->rasterDirty = true;
}
void Renderer::State::rebuildRaster() {
    Map map;
    const auto &world=tracer->world();
    for(int key=0;key<4096;++key) if(world.chunks[key]) mesh(world,key,map);
    Buffer fresh;
    if (!map.quads.empty())
    {
        auto bytes   = map.quads.size() * sizeof(Quad);
        auto staging = stage(map.quads.data(), bytes);
        fresh = buffer(bytes,
                    vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eTransferDst,
                    vk::MemoryPropertyFlagBits::eDeviceLocal);
        transfer([&](vk::CommandBuffer c) {
            c.copyBuffer(*staging.handle, *fresh.handle, vk::BufferCopy(0, 0, bytes));
            vk::MemoryBarrier barrier(vk::AccessFlagBits::eTransferWrite,
                                     vk::AccessFlagBits::eVertexAttributeRead);
            c.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                              vk::PipelineStageFlagBits::eVertexInput, {}, barrier, {}, {});
        });
    }
    else
        device->waitIdle();
    std::swap(vertices, fresh);
    batches = std::move(map.batches);
    rasterDirty = false;
}

bool Renderer::draw(Camera const &camera, bool measure) {
    auto submitted=s->draw(camera,measure,settings);
    if (settings.nvidia.rayReconstruction && !supportsReconstruction()) settings.nvidia.rayReconstruction=false;
    return submitted;
}
double Renderer::cpuMilliseconds() const { return s->cpuMs; }
bool Renderer::supportsReconstruction() const {
#ifdef PRTX_DLSS
    return s->tracer->dlss.available;
#else
    return false;
#endif
}
bool Renderer::supportsSharc() const { return s->cacheSupported; }
bool Renderer::supportsReflex() const { return s->hasReflex; }
void Renderer::paceInput()
{
    if (!s->hasReflex || !s->swap) return;
    auto chain = *s->swap->chain;
    if (settings.nvidia.reflex != s->swap->reflexEnabled)
    {
        VkLatencySleepModeInfoNV mode{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV};
        mode.lowLatencyMode = settings.nvidia.reflex;
        if (s->setSleepMode(*s->device, chain, &mode) != VK_SUCCESS)
        {
            settings.nvidia.reflex = false;
            return;
        }
        s->swap->reflexEnabled = settings.nvidia.reflex;
    }
    if (!settings.nvidia.reflex) return;
    s->latencyFrame = std::max(s->latencyFrame, s->presentId) + 1;
    VkLatencySleepInfoNV sleep{VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV};
    sleep.signalSemaphore = *s->sleepSemaphore;
    sleep.value = ++s->sleepValue;
    if (s->latencySleep(*s->device, chain, &sleep) == VK_SUCCESS)
    {
        auto wait = vk::SemaphoreWaitInfo({}, 1, &*s->sleepSemaphore, &s->sleepValue);
        if (s->device->waitSemaphores(wait, UINT64_MAX) != vk::Result::eSuccess)
            throw std::runtime_error("Reflex pacing wait failed.");
        s->mark(VK_LATENCY_MARKER_SIMULATION_START_NV);
        s->mark(VK_LATENCY_MARKER_INPUT_SAMPLE_NV);
    }
    else {
        s->setSleepMode(*s->device,chain,nullptr);
        s->swap->reflexEnabled = settings.nvidia.reflex = false;
    }
}
double Renderer::gpuMilliseconds() const { return s->gpuMs; }
const std::string &Renderer::adapterName() const { return s->gpuName; }

void Renderer::State::createPipelines(vk::Format colorFmt, vk::Format depthFmt)
{
    colorFormat = colorFmt;
    depthFormat = depthFmt;

    vk::AttachmentDescription attachments[2];
    for (auto &a : attachments)
    {
        a.samples        = vk::SampleCountFlagBits::e1;
        a.loadOp         = vk::AttachmentLoadOp::eClear;
        a.stencilLoadOp  = vk::AttachmentLoadOp::eDontCare;
        a.stencilStoreOp = vk::AttachmentStoreOp::eDontCare;
    }
    attachments[0].format      = colorFmt;
    attachments[0].storeOp     = vk::AttachmentStoreOp::eStore;
    attachments[0].finalLayout = vk::ImageLayout::ePresentSrcKHR;
    attachments[1].format      = depthFmt;
    attachments[1].storeOp     = vk::AttachmentStoreOp::eDontCare;
    attachments[1].finalLayout = vk::ImageLayout::eDepthStencilAttachmentOptimal;

    vk::AttachmentReference colorRef(0, vk::ImageLayout::eColorAttachmentOptimal);
    vk::AttachmentReference depthRef(1, vk::ImageLayout::eDepthStencilAttachmentOptimal);
    vk::SubpassDescription  sub({}, vk::PipelineBindPoint::eGraphics, {}, colorRef, {}, &depthRef);
    auto stagesMask = vk::PipelineStageFlagBits::eColorAttachmentOutput |
                      vk::PipelineStageFlagBits::eEarlyFragmentTests |
                      vk::PipelineStageFlagBits::eLateFragmentTests;
    vk::SubpassDependency dep(VK_SUBPASS_EXTERNAL, 0, stagesMask, stagesMask, {},
                              vk::AccessFlagBits::eColorAttachmentWrite |
                              vk::AccessFlagBits::eDepthStencilAttachmentWrite);
    pass = device->createRenderPassUnique(vk::RenderPassCreateInfo({}, attachments, sub, dep));

    auto vs = device->createShaderModuleUnique({{}, sizeof(vertexCode), vertexCode});
    auto fs = device->createShaderModuleUnique({{}, sizeof(fragmentCode), fragmentCode});

    vk::VertexInputBindingDescription binding(0, sizeof(Quad), vk::VertexInputRate::eInstance);
    vk::VertexInputAttributeDescription attrs[] = {
        {0, 0, vk::Format::eR32G32B32Sfloat,    offsetof(Quad, origin)},
        {1, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(Quad, width)},
        {2, 0, vk::Format::eR32Uint,             offsetof(Quad, face)},
        {3, 0, vk::Format::eR32Sint,             offsetof(Quad, material)}};
    vk::PipelineVertexInputStateCreateInfo   input({}, binding, attrs);
    vk::PipelineInputAssemblyStateCreateInfo assembly({}, vk::PrimitiveTopology::eTriangleStrip);
    vk::PipelineViewportStateCreateInfo      viewState({}, 1, nullptr, 1, nullptr);
    vk::DynamicState dynStates[] = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    vk::PipelineDynamicStateCreateInfo       dynamic({}, dynStates);
    vk::PipelineRasterizationStateCreateInfo raster({}, false, false, vk::PolygonMode::eFill,
                                                    vk::CullModeFlagBits::eBack,
                                                    vk::FrontFace::eCounterClockwise,
                                                    false, 0, 0, 0, 1);
    vk::PipelineMultisampleStateCreateInfo   ms({}, vk::SampleCountFlagBits::e1);
    vk::PipelineDepthStencilStateCreateInfo  depth({}, true, true, vk::CompareOp::eLess);
    vk::PipelineColorBlendAttachmentState    colorBlend;
    colorBlend.colorWriteMask = vk::ColorComponentFlags(15);
    vk::PipelineColorBlendStateCreateInfo    blend({}, false, vk::LogicOp::eCopy, colorBlend);

    auto makePipeline = [&](vk::Bool32 cutout) {
        vk::SpecializationMapEntry entry(0, 0, sizeof(vk::Bool32));
        vk::SpecializationInfo spec(1, &entry, sizeof(vk::Bool32), &cutout);
        vk::PipelineShaderStageCreateInfo stages[] = {
            {{}, vk::ShaderStageFlagBits::eVertex,   *vs, "main"},
            {{}, vk::ShaderStageFlagBits::eFragment, *fs, "main", &spec}};
        vk::GraphicsPipelineCreateInfo info({}, stages, &input, &assembly, nullptr, &viewState,
                                            &raster, &ms, &depth, &blend, &dynamic, *layout, *pass);
        return device->createGraphicsPipelineUnique({}, info).value;
    };
    tracer->presentation(*pass);
    opaquePipeline = makePipeline(VK_FALSE);
    cutoutPipeline = makePipeline(VK_TRUE);
}

void Renderer::State::rebuild(vk::Extent2D size)
{
    device->waitIdle();
    releaseFse();

    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    bool fse = hasFseExt && wantFullScreen && monitor != nullptr;
    vk::SurfaceFullScreenExclusiveWin32InfoEXT win32Info(monitor);

    vk::SurfaceCapabilitiesKHR caps;
    if (fse)
    {
        vk::SurfaceCapabilitiesFullScreenExclusiveEXT fseCaps;
        vk::SurfaceCapabilities2KHR caps2;
        caps2.pNext = &fseCaps;
        vk::PhysicalDeviceSurfaceInfo2KHR surfInfo(*surface, &win32Info);
        if (physical.getSurfaceCapabilities2KHR(&surfInfo, &caps2) == vk::Result::eSuccess)
        {
            caps = caps2.surfaceCapabilities;
            fse  = fseCaps.fullScreenExclusiveSupported == VK_TRUE;
        }
        else
            fse = false;
    }
    if (!fse) caps = physical.getSurfaceCapabilitiesKHR(*surface);

    auto formats = physical.getSurfaceFormatsKHR(*surface);
    auto choice  = std::find_if(formats.begin(), formats.end(), [](auto f) {
        return f.format == vk::Format::eB8G8R8A8Unorm || f.format == vk::Format::eR8G8B8A8Unorm;
    });
    if (choice == formats.end())
        throw std::runtime_error("The Vulkan surface needs an RGBA8 or BGRA8 UNORM format.");

    auto depthFmt = vk::Format::eD32Sfloat;
    if (!(physical.getFormatProperties(depthFmt).optimalTilingFeatures &
          vk::FormatFeatureFlagBits::eDepthStencilAttachment))
        depthFmt = vk::Format::eD16Unorm;

    if (!pass || colorFormat != choice->format || depthFormat != depthFmt)
        createPipelines(choice->format, depthFmt);

    auto modes = physical.getSurfacePresentModesKHR(*surface);
    bool mailbox = std::find(modes.begin(), modes.end(), vk::PresentModeKHR::eMailbox) != modes.end();
    uint32_t count = std::max(caps.minImageCount, mailbox ? 3u : 2u);
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);

    auto next = std::make_unique<Swap>();
    next->extent     = size;
    next->fseAllowed = fse;
    next->monitor    = monitor;

    vk::SurfaceFullScreenExclusiveInfoEXT fseInfo(
        vk::FullScreenExclusiveEXT::eApplicationControlled, &win32Info);
    vk::SwapchainCreateInfoKHR ci({}, *surface, count, choice->format, choice->colorSpace,
                                  size, 1, vk::ImageUsageFlagBits::eColorAttachment);
    ci.preTransform   = caps.currentTransform;
    ci.compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    ci.presentMode    = mailbox ? vk::PresentModeKHR::eMailbox : vk::PresentModeKHR::eFifo;
    ci.clipped        = true;
    if (fse)  ci.pNext = &fseInfo;
    vk::SwapchainLatencyCreateInfoNV latencyCreate(true, ci.pNext);
    if (hasReflex) ci.pNext = &latencyCreate;
    if (swap) ci.oldSwapchain = *swap->chain;
    next->chain = device->createSwapchainKHRUnique(ci);

    for (auto image : device->getSwapchainImagesKHR(*next->chain))
    {
        Target t;
        t.depth = texture(size, depthFmt, vk::ImageUsageFlagBits::eDepthStencilAttachment,
                          vk::ImageAspectFlagBits::eDepth);
        t.color = device->createImageViewUnique({{}, image, vk::ImageViewType::e2D, choice->format,
                                                 {}, {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
        vk::ImageView views[] = {*t.color, *t.depth.view};
        t.framebuffer = device->createFramebufferUnique(
            vk::FramebufferCreateInfo({}, *pass, views, size.width, size.height, 1));
        t.presented = device->createSemaphoreUnique({});
        next->targets.push_back(std::move(t));
    }
    swap = std::move(next);
    acquireFse();
}

bool Renderer::State::draw(Camera const &cam, bool measure, const TraceSettings &settings)
{
    RECT rect;
    GetClientRect(hwnd, &rect);
    if (!rect.right || !rect.bottom) return false;
    vk::Extent2D size(uint32_t(rect.right), uint32_t(rect.bottom));
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    if (!swap || swap->extent != size || (wantFullScreen && swap->monitor != monitor))
        rebuild(size);
    if (wantFullScreen && wantAcquire && !fseAcquired)
        acquireFse();

    if (!settings[Enabled] && rasterDirty) rebuildRaster();
    auto &frame = frames[frameIndex];
    if (device->getFenceStatus(*frame.fence)==vk::Result::eNotReady) return false;

    const uint32_t query = uint32_t(frameIndex * 2);
    if (frame.timed)
    {
        uint64_t ticks[2];
        if (device->getQueryPoolResults(*timestamps, query, 2, sizeof(ticks), ticks,
                                        sizeof(uint64_t), vk::QueryResultFlagBits::e64) == vk::Result::eSuccess)
            gpuMs = double((ticks[1] - ticks[0]) & tickMask) * msPerTick;
    }

    uint32_t image;
    auto acquired = device->acquireNextImageKHR(*swap->chain, 0, *frame.acquired, {}, &image);
    if(acquired==vk::Result::eNotReady || acquired==vk::Result::eTimeout) return false;
    if (acquired == vk::Result::eErrorOutOfDateKHR ||
        acquired == vk::Result::eErrorFullScreenExclusiveModeLostEXT)
    {
        if (acquired == vk::Result::eErrorFullScreenExclusiveModeLostEXT) fseAcquired = false;
        dropSwapchain();
        return false;
    }
    if (acquired != vk::Result::eSuccess && acquired != vk::Result::eSuboptimalKHR)
        throw std::runtime_error("Could not acquire a swapchain image.");
    auto cpuStart = std::chrono::steady_clock::now();

    latencyFrame = std::max(latencyFrame, presentId + 1);
    mark(VK_LATENCY_MARKER_SIMULATION_END_NV);
    auto &target = swap->targets[image];
    auto  c      = *frame.cmd;
    c.reset();
    c.begin({vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    frame.timed = measure && bool(timestamps);
    if (frame.timed)
    {
        c.resetQueryPool(*timestamps, query, 2);
        c.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *timestamps, query);
    }

    if (settings[Enabled]) tracer->record(c,size,cam,settings,unsigned(frameIndex));
    else tracer->invalidate();
    vk::ClearValue clears[] = {vk::ClearColorValue(std::array<float, 4>{.20f, .26f, .32f, 1}),
                               vk::ClearDepthStencilValue(1, 0)};
    c.beginRenderPass(vk::RenderPassBeginInfo(*pass, *target.framebuffer, {{0,0},size}, clears),
                      vk::SubpassContents::eInline);

    if (settings[Enabled]) tracer->display(c,size,unsigned(frameIndex),settings[Denoise]!=0);
    else if (vertices.handle)
    {
        float cp = std::cos(cam.pitch);
        auto view = XMMatrixLookToRH(
            XMVectorSet(cam.pos.x, cam.pos.y, cam.pos.z, 1),
            XMVectorSet(-std::sin(cam.yaw)*cp, std::sin(cam.pitch), -std::cos(cam.yaw)*cp, 0),
            XMVectorSet(0, 1, 0, 0));
        auto proj = XMMatrixPerspectiveFovRH(XM_PIDIV2, float(size.width)/size.height, .02f, 500) *
                    XMMatrixScaling(1, -1, 1);
        XMFLOAT4X4 vp;
        XMStoreFloat4x4(&vp, view * proj);

        c.setViewport(0, vk::Viewport(0, 0, float(size.width), float(size.height), 0, 1));
        c.setScissor(0, vk::Rect2D({0, 0}, size));
        c.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *layout, 0, set, {});
        c.pushConstants(*layout, vk::ShaderStageFlagBits::eVertex, 0, 64, &vp);
        vk::DeviceSize offset = 0;
        c.bindVertexBuffers(0, *vertices.handle, offset);

        const auto planes = chunkFrustum(vp);
        visible.clear();
        bool hasOpaque = false, hasCutout = false;
        for (uint32_t i = 0; i < uint32_t(batches.size()); ++i)
        {
            const auto &b = batches[i];
            if (std::all_of(planes.begin(), planes.end(), [&](const auto &p) {
                    return b.center.x*p[0] + b.center.y*p[1] + b.center.z*p[2] + p[3] >= 0;
                }))
            {
                visible.push_back(i);
                hasOpaque |= b.opaqueCount > 0;
                hasCutout |= b.opaqueCount < b.count;
            }
        }

        auto drawPass = [&](vk::Pipeline pipe, bool cutout) {
            c.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe);
            uint32_t first = 0, count = 0;
            for (uint32_t idx : visible)
            {
                const auto &b = batches[idx];
                uint32_t n = cutout ? (b.count - b.opaqueCount) : b.opaqueCount;
                if (!n) continue;
                uint32_t f = cutout ? (b.first + b.opaqueCount) : b.first;
                if (count && first + count == f)
                    count += n;
                else
                {
                    if (count) c.draw(4, count, 0, first);
                    first = f;
                    count = n;
                }
            }
            if (count) c.draw(4, count, 0, first);
        };
        if (hasOpaque) drawPass(*opaquePipeline, false);
        if (hasCutout) drawPass(*cutoutPipeline, true);
    }

    c.endRenderPass();
    if (frame.timed)
        c.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timestamps, query + 1);
    c.end();

    device->resetFences(*frame.fence);
    vk::SubmitInfo submit;
    vk::PipelineStageFlags acquireStage=vk::PipelineStageFlagBits::eColorAttachmentOutput;
    submit.setWaitSemaphores(*frame.acquired).setWaitDstStageMask(acquireStage)
          .setCommandBuffers(c).setSignalSemaphores(*target.presented);
    mark(VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
    queue.submit(submit, *frame.fence);
    mark(VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);

    cpuMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-cpuStart).count();
    vk::PresentInfoKHR present(*target.presented, *swap->chain, image);
    presentId = latencyFrame;
    vk::PresentIdKHR id(1, &presentId);
    if (hasReflex) present.pNext = &id;
    mark(VK_LATENCY_MARKER_PRESENT_START_NV);
    auto result = queue.presentKHR(&present);
    mark(VK_LATENCY_MARKER_PRESENT_END_NV);
    if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR ||
        result == vk::Result::eErrorFullScreenExclusiveModeLostEXT ||
        acquired == vk::Result::eSuboptimalKHR)
    {
        if (result == vk::Result::eErrorFullScreenExclusiveModeLostEXT) fseAcquired = false;
        dropSwapchain();
    }
    else if (result != vk::Result::eSuccess)
        throw std::runtime_error("Vulkan presentation failed.");

    frameIndex = (frameIndex + 1) % frames.size();
    return true;
}
