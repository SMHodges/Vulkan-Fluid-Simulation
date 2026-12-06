// pure-Vulkan compute fluid + air pressure simulation host
// all physics, sorting, diagnostics, shading, and HUD rendering run in GLSL 460 shaders

#include "vk_min.h"
#include "sim_types.h"
#include "png_writer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

namespace fs = std::filesystem;

struct GpuBuffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* mapped = nullptr;
};

struct InputState {
    bool lmb = false, rmb = false, mmb = false;
    int lastX = 0, lastY = 0;
    int curX = 960, curY = 540;
    bool paused = false;
    bool wantReset = false;
    bool wantShot = false;
    bool wantQuit = false;
    bool wantFullscreen = false;
    bool resized = false;
    bool zeroG = false;
    bool autoNozzles = true;
    bool toggleVcycles = false;
    int newScenario = -1;
    float manualBurstTimer = 0.0f;
    float airGain = 1.20f;
    float sliceZ = 0.50f;
    bool showHud = true;
    uint32_t vizMode = 0;
    Camera cam;
    Camera camTarget;
};

static InputState gInput;
static std::atomic<bool> gConsoleQuit{false};
static std::atomic<bool> gShutdownDone{false};
static HWND gMainHwnd = nullptr;

// handle console close events so Vulkan shuts down cleanly instead of stalling under loader lock
BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_LOGOFF_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        gConsoleQuit.store(true, std::memory_order_release);
        if (gMainHwnd) PostMessageA(gMainHwnd, WM_NULL, 0, 0);
        for (int i = 0; i < 250 && !gShutdownDone.load(std::memory_order_acquire); ++i) {
            Sleep(10);
        }
        return TRUE;
    }
    return FALSE;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            gInput.wantQuit = true;
            ShowWindow(hwnd, SW_HIDE);
            PostQuitMessage(0);
            return 0;
        case WM_DESTROY:
            gInput.wantQuit = true;
            PostQuitMessage(0);
            return 0;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) gInput.resized = true;
            return 0;
        case WM_LBUTTONDOWN:
            gInput.lmb = true;
            gInput.lastX = static_cast<short>(LOWORD(lp));
            gInput.lastY = static_cast<short>(HIWORD(lp));
            SetCapture(hwnd);
            return 0;
        case WM_LBUTTONUP:
            gInput.lmb = false;
            if (!gInput.rmb && !gInput.mmb) ReleaseCapture();
            return 0;
        case WM_RBUTTONDOWN:
            gInput.rmb = true;
            gInput.curX = static_cast<short>(LOWORD(lp));
            gInput.curY = static_cast<short>(HIWORD(lp));
            SetCapture(hwnd);
            return 0;
        case WM_RBUTTONUP:
            gInput.rmb = false;
            if (!gInput.lmb && !gInput.mmb) ReleaseCapture();
            return 0;
        case WM_MBUTTONDOWN:
            gInput.mmb = true;
            gInput.curX = static_cast<short>(LOWORD(lp));
            gInput.curY = static_cast<short>(HIWORD(lp));
            SetCapture(hwnd);
            return 0;
        case WM_MBUTTONUP:
            gInput.mmb = false;
            if (!gInput.lmb && !gInput.rmb) ReleaseCapture();
            return 0;
        case WM_MOUSEMOVE: {
            int x = static_cast<short>(LOWORD(lp));
            int y = static_cast<short>(HIWORD(lp));
            if (gInput.lmb) {
                gInput.camTarget.yaw -= float(x - gInput.lastX) * 0.0058f;
                gInput.camTarget.pitch = std::clamp(gInput.camTarget.pitch + float(y - gInput.lastY) * 0.0058f, -0.55f, 1.32f);
            }
            gInput.lastX = x; gInput.lastY = y;
            gInput.curX = x;  gInput.curY = y;
            return 0;
        }
        case WM_MOUSEWHEEL: {
            short delta = GET_WHEEL_DELTA_WPARAM(wp);
            gInput.camTarget.dist = std::clamp(gInput.camTarget.dist * std::pow(0.90f, delta / 120.0f), 75.0f, 540.0f);
            return 0;
        }
        case WM_KEYDOWN:
            switch (wp) {
                case VK_ESCAPE: gInput.wantQuit = true; break;
                case 'P': gInput.paused = !gInput.paused; break;
                case 'R': gInput.wantReset = true; break;
                case 'C':
                case VK_F2: gInput.wantShot = true; break;
                case 'H': gInput.showHud = !gInput.showHud; break;
                case 'V': gInput.vizMode = (gInput.vizMode + 1u) % 4u; break;
                case 'G': gInput.zeroG = !gInput.zeroG; break;
                case 'T': gInput.autoNozzles = !gInput.autoNozzles; break;
                case 'M': gInput.toggleVcycles = true; break;
                case '1': gInput.newScenario = 0; break;
                case '2': gInput.newScenario = 1; break;
                case '3': gInput.newScenario = 2; break;
                case 'B':
                case VK_SPACE: gInput.manualBurstTimer = 0.48f; break;
                case VK_OEM_4: gInput.sliceZ = std::max(0.08f, gInput.sliceZ - 0.05f); break;
                case VK_OEM_6: gInput.sliceZ = std::min(0.92f, gInput.sliceZ + 0.05f); break;
                case VK_OEM_MINUS: gInput.airGain = std::max(0.2f, gInput.airGain - 0.15f); break;
                case VK_OEM_PLUS:  gInput.airGain = std::min(3.2f, gInput.airGain + 0.15f); break;
                case VK_F11: gInput.wantFullscreen = true; break;
            }
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

enum PipeId {
    PIPE_INIT = 0,
    PIPE_SORT,
    PIPE_GRID_CLEAR,
    PIPE_P2G,
    PIPE_GRID_NORM,
    PIPE_GRID_VORT,
    PIPE_GRID_FORCES,
    PIPE_MG_OPS,
    PIPE_PRESS_SOR,
    PIPE_GRID_PROJ,
    PIPE_G2P,
    PIPE_STATS,
    PIPE_R_CLEAR,
    PIPE_R_WATER,
    PIPE_R_AIR,
    PIPE_R_SMOOTH,
    PIPE_R_SHADE,
    PIPE_COUNT
};

static const char* kShaderFiles[PIPE_COUNT] = {
    "init_particles.comp.spv",
    "sort.comp.spv",
    "grid_clear.comp.spv",
    "p2g.comp.spv",
    "grid_normalize.comp.spv",
    "grid_vorticity.comp.spv",
    "grid_forces_div.comp.spv",
    "mg_ops.comp.spv",
    "pressure_sor.comp.spv",
    "grid_project.comp.spv",
    "g2p_advect.comp.spv",
    "stats_reduce.comp.spv",
    "render_clear.comp.spv",
    "render_splat_water.comp.spv",
    "render_splat_air.comp.spv",
    "render_smooth.comp.spv",
    "render_shade.comp.spv",
};

class VulkanFluidEngine {
public:
    AppConfig cfg;
    VkDispatch vk;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkPhysicalDeviceProperties devProps{};
    VkPhysicalDeviceMemoryProperties memProps{};
    float timestampPeriodNs = 1.0f;

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBuffer cmdRing[kMaxFramesInFlight]{};
    VkFence fenceRing[kMaxFramesInFlight]{};
    VkQueryPool queryRing[kMaxFramesInFlight]{};
    bool slotSubmitted[kMaxFramesInFlight]{};
    bool slotHadPhysics[kMaxFramesInFlight]{};
    bool slotHadRender[kMaxFramesInFlight]{};
    bool slotHadSort[kMaxFramesInFlight]{};
    bool slotHadStats[kMaxFramesInFlight]{};
    uint32_t ringIdx = 0;

    VkDescriptorSetLayout dsLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkDescriptorPool dsPool = VK_NULL_HANDLE;
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    VkDescriptorSet descSetRing[kMaxFramesInFlight]{};
    VkPipeline pipes[PIPE_COUNT]{};

    GpuBuffer ssbo[kSsboCount]{};
    GpuBuffer uboRing[kMaxFramesInFlight]{};
    GpuBuffer statsReadback{};
    GpuBuffer imgStaging{};

    VkImage outImg = VK_NULL_HANDLE;
    VkDeviceMemory outImgMem = VK_NULL_HANDLE;
    VkImageView outImgView = VK_NULL_HANDLE;
    VkImageLayout outImgLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    HWND hwnd = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkExtent2D swapExtent{0, 0};
    std::vector<VkImage> swapImages;
    VkSemaphore semAcquireRing[kMaxFramesInFlight]{};
    // indexed by swapchain image to avoid reusing a semaphore still pending in present
    std::vector<VkSemaphore> semPresentPerImage;
    bool isFullscreen = false;
    RECT savedRect{};
    DWORD savedStyle = 0;

    uint32_t frameIdx = 0;
    uint32_t pingPong = 0;
    uint32_t numWater = 0;
    float simTime = 0.0f;
    float smoothFps = 0.0f;
    bool hasInitFullTiming = false;
    bool hasInitPhysTiming = false;
    bool hasInitRendTiming = false;
    bool supportsSharedFloatAtomic = false;
    bool isHeadless = false;
    PassTimings smoothT{};
    StatsData lastStats{};
    uint64_t totalVramBytes = 0;

    uint32_t findMemoryType(uint32_t typeBits, VkFlags reqProps, VkFlags prefProps = 0) const {
        if (prefProps) {
            for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
                if ((typeBits & (1u << i)) && ((memProps.memoryTypes[i].propertyFlags & (reqProps | prefProps)) == (reqProps | prefProps))) {
                    return i;
                }
            }
        }
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) && ((memProps.memoryTypes[i].propertyFlags & reqProps) == reqProps)) {
                return i;
            }
        }
        std::fprintf(stderr, "[FATAL] no matching Vulkan memory type (bits=0x%x, req=0x%x)\n", typeBits, reqProps);
        std::exit(1);
    }

    GpuBuffer createBuffer(VkDeviceSize size, VkFlags usage, VkFlags memFlags, bool map = false, VkFlags pref = 0) {
        GpuBuffer b{};
        b.size = size;
        VkBufferCreateInfo bci{};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = size;
        bci.usage = usage;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        VK_CHECK(vk.CreateBuffer(device, &bci, nullptr, &b.buf));

        VkMemoryRequirements mr{};
        vk.GetBufferMemoryRequirements(device, b.buf, &mr);
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = findMemoryType(mr.memoryTypeBits, memFlags, pref);
        VK_CHECK(vk.AllocateMemory(device, &mai, nullptr, &b.mem));
        VK_CHECK(vk.BindBufferMemory(device, b.buf, b.mem, 0));
        if (memFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) totalVramBytes += mr.size;
        if (map) VK_CHECK(vk.MapMemory(device, b.mem, 0, size, 0, &b.mapped));
        return b;
    }

    void destroyBuffer(GpuBuffer& b) {
        if (b.mapped) { vk.UnmapMemory(device, b.mem); b.mapped = nullptr; }
        if (b.buf) { vk.DestroyBuffer(device, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
        if (b.mem) { vk.FreeMemory(device, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
    }

    void init(const AppConfig& config, bool headless) {
        cfg = config;
        isHeadless = headless;
        // 256-aligned particle count with 5/8 liquid and 3/8 air split
        cfg.numParticles = std::max(256u, (cfg.numParticles / 256u) * 256u);
        numWater = ((cfg.numParticles * 5u) / 8u / 256u) * 256u;

        if (!vk.loadGlobal()) {
            std::fprintf(stderr, "[FATAL] failed to load vulkan-1.dll\n");
            std::exit(1);
        }

        VkApplicationInfo appInfo{};
        appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        appInfo.pApplicationName = "VulkanFluid8M";
        appInfo.applicationVersion = 1;
        appInfo.pEngineName = "VulkanFluid8M";
        appInfo.engineVersion = 1;
        appInfo.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);

        std::vector<const char*> instExts;
        if (!headless) {
            instExts.push_back("VK_KHR_surface");
            instExts.push_back("VK_KHR_win32_surface");
        }
        VkInstanceCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &appInfo;
        ici.enabledExtensionCount = static_cast<uint32_t>(instExts.size());
        ici.ppEnabledExtensionNames = instExts.empty() ? nullptr : instExts.data();
        VK_CHECK(vk.CreateInstance(&ici, nullptr, &instance));
        vk.loadInstance(instance);

        uint32_t devCount = 0;
        VK_CHECK(vk.EnumeratePhysicalDevices(instance, &devCount, nullptr));
        if (devCount == 0) {
            std::fprintf(stderr, "[FATAL] no Vulkan GPUs found\n");
            std::exit(1);
        }
        std::vector<VkPhysicalDevice> devs(devCount);
        VK_CHECK(vk.EnumeratePhysicalDevices(instance, &devCount, devs.data()));

        int bestScore = -1;
        for (auto d : devs) {
            VkPhysicalDeviceProperties p{};
            vk.GetPhysicalDeviceProperties(d, &p);
            int score = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? 1000 : 100;
            if (score > bestScore) { bestScore = score; physDev = d; devProps = p; }
        }
        vk.GetPhysicalDeviceMemoryProperties(physDev, &memProps);
        timestampPeriodNs = (devProps.limits.timestampPeriod > 0.0f) ? devProps.limits.timestampPeriod : 1.0f;

        VkPhysicalDeviceShaderAtomicFloatFeaturesEXT afCheck{};
        afCheck.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
        VkPhysicalDeviceFeatures2 f2Check{};
        f2Check.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        f2Check.pNext = &afCheck;
        vk.GetPhysicalDeviceFeatures2(physDev, &f2Check);
        if (!afCheck.shaderBufferFloat32AtomicAdd) {
            std::fprintf(stderr, "[FATAL] GPU %s lacks shaderBufferFloat32AtomicAdd\n", devProps.deviceName);
            std::exit(1);
        }
        supportsSharedFloatAtomic = (afCheck.shaderSharedFloat32AtomicAdd == VK_TRUE);
        if (cfg.tiledP2G && !supportsSharedFloatAtomic) {
            std::printf("[INFO] shaderSharedFloat32AtomicAdd unavailable - using direct global P2G\n");
            cfg.tiledP2G = false;
        }

        if (!headless) {
            createWindow();
            VkWin32SurfaceCreateInfoKHR sci{};
            sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
            sci.hinstance = GetModuleHandleA(nullptr);
            sci.hwnd = hwnd;
            VK_CHECK(vk.CreateWin32SurfaceKHR(instance, &sci, nullptr, &surface));
        }

        uint32_t qCount = 0;
        vk.GetPhysicalDeviceQueueFamilyProperties(physDev, &qCount, nullptr);
        std::vector<VkQueueFamilyProperties> qProps(qCount);
        vk.GetPhysicalDeviceQueueFamilyProperties(physDev, &qCount, qProps.data());
        bool foundQ = false;
        for (uint32_t i = 0; i < qCount; ++i) {
            VkFlags need = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_GRAPHICS_BIT;
            bool ok = (qProps[i].queueFlags & need) == need;
            if (ok && surface) {
                VkBool32 sup = VK_FALSE;
                vk.GetPhysicalDeviceSurfaceSupportKHR(physDev, i, surface, &sup);
                ok = (sup == VK_TRUE);
            }
            if (ok) { queueFamily = i; foundQ = true; break; }
        }
        if (!foundQ) {
            std::fprintf(stderr, "[FATAL] no compute+graphics queue family found\n");
            std::exit(1);
        }

        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = queueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        VkPhysicalDeviceShaderAtomicFloatFeaturesEXT afEnable{};
        afEnable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
        afEnable.shaderBufferFloat32Atomics = VK_TRUE;
        afEnable.shaderBufferFloat32AtomicAdd = VK_TRUE;
        afEnable.shaderSharedFloat32Atomics = supportsSharedFloatAtomic ? VK_TRUE : VK_FALSE;
        afEnable.shaderSharedFloat32AtomicAdd = supportsSharedFloatAtomic ? VK_TRUE : VK_FALSE;

        std::vector<const char*> devExts = {"VK_EXT_shader_atomic_float"};
        if (!headless) devExts.push_back("VK_KHR_swapchain");

        VkDeviceCreateInfo dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &afEnable;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = static_cast<uint32_t>(devExts.size());
        dci.ppEnabledExtensionNames = devExts.data();
        VK_CHECK(vk.CreateDevice(physDev, &dci, nullptr, &device));
        vk.loadDevice(device);
        vk.GetDeviceQueue(device, queueFamily, 0, &queue);

        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = queueFamily;
        VK_CHECK(vk.CreateCommandPool(device, &cpci, nullptr, &cmdPool));

        VkCommandBufferAllocateInfo cbai{};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = kMaxFramesInFlight;
        VK_CHECK(vk.AllocateCommandBuffers(device, &cbai, cmdRing));
        cmd = cmdRing[0];

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
        VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, kQueryCount, 0};
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            VK_CHECK(vk.CreateFence(device, &fci, nullptr, &fenceRing[i]));
            VK_CHECK(vk.CreateQueryPool(device, &qpci, nullptr, &queryRing[i]));
        }

        if (!headless) {
            VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
            for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
                VK_CHECK(vk.CreateSemaphore(device, &smci, nullptr, &semAcquireRing[i]));
            }
            createSwapchain();
        }

        allocateSimulationBuffers();
        createPipelinesAndDescriptors();

        double vramMb = double(totalVramBytes) / (1024.0 * 1024.0);
        uint32_t vMaj = (devProps.apiVersion >> 22) & 0x7Fu;
        uint32_t vMin = (devProps.apiVersion >> 12) & 0x3FFu;
        uint32_t vPat = devProps.apiVersion & 0xFFFu;
        std::printf("========================================================================\n");
        std::printf("  VulkanFluid8M - Pure Vulkan Compute Fluid + Air Pressure\n");
        std::printf("  GPU          : %s (Vulkan %u.%u.%u)\n", devProps.deviceName, vMaj, vMin, vPat);
        std::printf("  Particles    : %u total (%u fluid + %u air)\n", cfg.numParticles, numWater, cfg.numParticles - numWater);
        std::printf("  MAC Grid     : %ux%ux%u (%u cells) + 3-level MG (%u total)\n", NX0, NY0, NZ0, CELLS0, TOTAL_MG);
        std::printf("  P2G Kernel   : %s | V-Cycles: %u | Smooth: %ux | Sort/%u\n",
                    (cfg.tiledP2G && cfg.sortEvery > 0) ? "Shared-Mem 6x6x6 Tiled" : "Direct Global Atomic",
                    cfg.vcycles, cfg.smoothIters, cfg.sortEvery);
        std::printf("  Render Res   : %ux%u | Frames-in-Flight: %u | VRAM: %.1f MiB\n",
                    cfg.width, cfg.height, kMaxFramesInFlight, vramMb);
        std::printf("========================================================================\n");
        std::fflush(stdout);
    }

    void allocateSimulationBuffers() {
        const VkFlags ssboUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        const VkFlags devLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        const VkFlags hostVis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const VkDeviceSize N = cfg.numParticles;
        const VkDeviceSize px = VkDeviceSize(cfg.width) * cfg.height;

        // 0..3 - particle ping-pong pos and vel
        for (int i = 0; i <= 3; ++i) ssbo[i] = createBuffer(N * 16, ssboUsage, devLocal);

        // 4 - spatial sort counts, offsets, cursors, and block sums
        ssbo[4] = createBuffer((3ULL * NUM_BINS_PAD + 256ULL) * 4, ssboUsage, devLocal);

        // 5..15 - level 0 scalar MAC grid arrays
        for (int i = 5; i <= 15; ++i) ssbo[i] = createBuffer(VkDeviceSize(CELLS0) * 4, ssboUsage, devLocal);

        // 16..17 - cell velocity and vorticity vec4
        ssbo[16] = createBuffer(VkDeviceSize(CELLS0) * 16, ssboUsage, devLocal);
        ssbo[17] = createBuffer(VkDeviceSize(CELLS0) * 16, ssboUsage, devLocal);

        // 18 - previous frame pressure
        ssbo[18] = createBuffer(VkDeviceSize(CELLS0) * 4, ssboUsage, devLocal);

        // 19..25 - 3-level MG arrays
        for (int i = 19; i <= 25; ++i) ssbo[i] = createBuffer(VkDeviceSize(TOTAL_MG) * 4, ssboUsage, devLocal);

        // 26..30 - screen-space water depth, thickness, and packed metadata
        for (int i = 26; i <= 30; ++i) ssbo[i] = createBuffer(px * 4, ssboUsage, devLocal);

        // 31..32 - screen-space air RGB accumulation (front and submerged)
        ssbo[31] = createBuffer(px * 12, ssboUsage, devLocal);
        ssbo[32] = createBuffer(px * 12, ssboUsage, devLocal);

        // 33 - GPU diagnostics
        ssbo[33] = createBuffer(sizeof(StatsData), ssboUsage, devLocal);

        statsReadback = createBuffer(sizeof(StatsData), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     hostVis, true, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);

        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            uboRing[i] = createBuffer(sizeof(SimUBO), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, hostVis, true);
        }

        imgStaging = createBuffer(px * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  hostVis, true, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {cfg.width, cfg.height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vk.CreateImage(device, &ici, nullptr, &outImg));

        VkMemoryRequirements mr{};
        vk.GetImageMemoryRequirements(device, outImg, &mr);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, findMemoryType(mr.memoryTypeBits, devLocal)};
        VK_CHECK(vk.AllocateMemory(device, &mai, nullptr, &outImgMem));
        VK_CHECK(vk.BindImageMemory(device, outImg, outImgMem, 0));
        totalVramBytes += mr.size;

        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = outImg;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VK_CHECK(vk.CreateImageView(device, &ivci, nullptr, &outImgView));
    }

    std::vector<uint32_t> loadSpv(const char* filename) const {
        fs::path p = fs::path(cfg.spvDir) / filename;
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f) {
            std::fprintf(stderr, "[FATAL] cannot open SPIR-V shader: %s\n", p.string().c_str());
            std::exit(1);
        }
        size_t sz = static_cast<size_t>(f.tellg());
        f.seekg(0);
        std::vector<uint32_t> words((sz + 3) / 4);
        f.read(reinterpret_cast<char*>(words.data()), sz);
        return words;
    }

    void createPipelinesAndDescriptors() {
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        bindings.reserve(kTotalBindings);
        for (uint32_t i = 0; i < kSsboCount; ++i) {
            bindings.push_back({i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        }
        bindings.push_back({kBindingUbo, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        bindings.push_back({kBindingOutImg, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});

        VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, kTotalBindings, bindings.data()};
        VK_CHECK(vk.CreateDescriptorSetLayout(device, &dslci, nullptr, &dsLayout));

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushData)};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsLayout, 1, &pcr};
        VK_CHECK(vk.CreatePipelineLayout(device, &plci, nullptr, &pipeLayout));

        VkDescriptorPoolSize poolSizes[3] = {
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSsboCount * kMaxFramesInFlight},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kMaxFramesInFlight},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  kMaxFramesInFlight},
        };
        VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, kMaxFramesInFlight, 3, poolSizes};
        VK_CHECK(vk.CreateDescriptorPool(device, &dpci, nullptr, &dsPool));

        VkDescriptorSetLayout layouts[kMaxFramesInFlight] = {dsLayout, dsLayout};
        VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dsPool, kMaxFramesInFlight, layouts};
        VK_CHECK(vk.AllocateDescriptorSets(device, &dsai, descSetRing));
        descSet = descSetRing[0];

        VkDescriptorImageInfo imgInfo{VK_NULL_HANDLE, outImgView, VK_IMAGE_LAYOUT_GENERAL};
        for (uint32_t s = 0; s < kMaxFramesInFlight; ++s) {
            VkDescriptorBufferInfo bufInfos[kSsboCount + 1]{};
            for (uint32_t i = 0; i < kSsboCount; ++i) bufInfos[i] = {ssbo[i].buf, 0, ssbo[i].size};
            bufInfos[kSsboCount] = {uboRing[s].buf, 0, uboRing[s].size};

            VkWriteDescriptorSet writes[kTotalBindings]{};
            for (uint32_t i = 0; i < kSsboCount; ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSetRing[s], i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bufInfos[i], nullptr};
            }
            writes[kBindingUbo] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSetRing[s], kBindingUbo, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bufInfos[kSsboCount], nullptr};
            writes[kBindingOutImg] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSetRing[s], kBindingOutImg, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &imgInfo, nullptr, nullptr};
            vk.UpdateDescriptorSets(device, kTotalBindings, writes, 0, nullptr);
        }

        for (int i = 0; i < PIPE_COUNT; ++i) {
            auto words = loadSpv(kShaderFiles[i]);
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, words.size() * 4, words.data()};
            VkShaderModule mod = VK_NULL_HANDLE;
            VK_CHECK(vk.CreateShaderModule(device, &smci, nullptr, &mod));

            VkComputePipelineCreateInfo cpci{};
            cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
            cpci.layout = pipeLayout;
            VK_CHECK(vk.CreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipes[i]));
            vk.DestroyShaderModule(device, mod, nullptr);
        }
    }

    void createWindow() {
        WNDCLASSA wc{};
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.lpszClassName = "VulkanFluid8MWnd";
        wc.hCursor = LoadCursorA(nullptr, MAKEINTRESOURCEA(32512)); // IDC_ARROW explicit ANSI
        RegisterClassA(&wc);

        DWORD style = WS_OVERLAPPEDWINDOW;
        RECT r{0, 0, static_cast<LONG>(cfg.width), static_cast<LONG>(cfg.height)};
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        if (r.right > sw - 80)   { r.right = sw - 80; r.bottom = (r.right * 9) / 16; }
        if (r.bottom > sh - 100) { r.bottom = sh - 100; r.right = (r.bottom * 16) / 9; }
        AdjustWindowRect(&r, style, FALSE);

        hwnd = CreateWindowExA(0, wc.lpszClassName, "VulkanFluid8M",
                               style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                               nullptr, nullptr, wc.hInstance, nullptr);
        gMainHwnd = hwnd;
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }

    void toggleFullscreen() {
        if (!hwnd) return;
        if (!isFullscreen) {
            savedStyle = GetWindowLongA(hwnd, GWL_STYLE);
            GetWindowRect(hwnd, &savedRect);
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoA(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
            SetWindowLongA(hwnd, GWL_STYLE, savedStyle & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            isFullscreen = true;
        } else {
            SetWindowLongA(hwnd, GWL_STYLE, savedStyle);
            SetWindowPos(hwnd, nullptr, savedRect.left, savedRect.top,
                         savedRect.right - savedRect.left, savedRect.bottom - savedRect.top,
                         SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            isFullscreen = false;
        }
        gInput.resized = true;
    }

    void destroyPresentSemaphores() {
        for (auto s : semPresentPerImage) {
            if (s) vk.DestroySemaphore(device, s, nullptr);
        }
        semPresentPerImage.clear();
    }

    void createSwapchain() {
        vk.DeviceWaitIdle(device);
        destroyPresentSemaphores();
        if (swapchain) { vk.DestroySwapchainKHR(device, swapchain, nullptr); swapchain = VK_NULL_HANDLE; }

        VkSurfaceCapabilitiesKHR caps{};
        VK_CHECK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(physDev, surface, &caps));
        swapExtent = caps.currentExtent;
        if (swapExtent.width == 0xFFFFFFFFu) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            swapExtent = {static_cast<uint32_t>(std::max<LONG>(1, rc.right)),
                          static_cast<uint32_t>(std::max<LONG>(1, rc.bottom))};
        }
        if (swapExtent.width == 0 || swapExtent.height == 0) return;

        uint32_t fmtCount = 0;
        vk.GetPhysicalDeviceSurfaceFormatsKHR(physDev, surface, &fmtCount, nullptr);
        std::vector<VkSurfaceFormatKHR> fmts(fmtCount);
        vk.GetPhysicalDeviceSurfaceFormatsKHR(physDev, surface, &fmtCount, fmts.data());
        VkSurfaceFormatKHR chosen = fmts[0];
        // render_shade outputs sRGB directly so pick UNORM to avoid double gamma
        for (const auto& f : fmts) {
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) {
                chosen = f;
                break;
            }
        }

        uint32_t pmCount = 0;
        vk.GetPhysicalDeviceSurfacePresentModesKHR(physDev, surface, &pmCount, nullptr);
        std::vector<VkPresentModeKHR> pms(pmCount);
        vk.GetPhysicalDeviceSurfacePresentModesKHR(physDev, surface, &pmCount, pms.data());
        VkPresentModeKHR pm = VK_PRESENT_MODE_FIFO_KHR;
        for (auto m : pms) if (m == VK_PRESENT_MODE_MAILBOX_KHR) pm = m;

        uint32_t imgCount = caps.minImageCount + 1;
        if (caps.maxImageCount > 0 && imgCount > caps.maxImageCount) imgCount = caps.maxImageCount;

        VkSwapchainCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sci.surface = surface;
        sci.minImageCount = imgCount;
        sci.imageFormat = chosen.format;
        sci.imageColorSpace = chosen.colorSpace;
        sci.imageExtent = swapExtent;
        sci.imageArrayLayers = 1;
        sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sci.preTransform = caps.currentTransform;
        sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        sci.presentMode = pm;
        sci.clipped = VK_TRUE;
        VK_CHECK(vk.CreateSwapchainKHR(device, &sci, nullptr, &swapchain));

        uint32_t scCount = 0;
        VK_CHECK(vk.GetSwapchainImagesKHR(device, swapchain, &scCount, nullptr));
        swapImages.resize(scCount);
        VK_CHECK(vk.GetSwapchainImagesKHR(device, swapchain, &scCount, swapImages.data()));

        semPresentPerImage.resize(scCount, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo smci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        for (uint32_t i = 0; i < scCount; ++i) {
            VK_CHECK(vk.CreateSemaphore(device, &smci, nullptr, &semPresentPerImage[i]));
        }
    }

    void memBarrier() {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                           VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
        vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 1, &mb, 0, nullptr, 0, nullptr);
    }

    void transitionImage(VkImage img, VkImageLayout oldL, VkImageLayout newL,
                         VkFlags srcStage, VkFlags dstStage, VkFlags srcAcc, VkFlags dstAcc) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = srcAcc;
        b.dstAccessMask = dstAcc;
        b.oldLayout = oldL;
        b.newLayout = newL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
    }

    void push(const PushData& pd) {
        vk.CmdPushConstants(cmd, pipeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pd), &pd);
    }

    void writeUBO(uint32_t slot, const Camera& cam, bool liveInteractive) {
        SimUBO u{};
        Vec3 eye = cam.eye();
        Vec3 fwd = normalize3(cam.target - eye);
        Vec3 right = normalize3(cross3(fwd, {0.0f, 1.0f, 0.0f}));
        Vec3 up = cross3(right, fwd);
        float aspect = float(cfg.width) / float(cfg.height);
        const float zn = 1.0f, zf = 1500.0f;

        u.viewProj = mat4Mul(mat4PerspectiveRH(cam.fovY, aspect, zn, zf),
                             mat4LookAt(eye, cam.target, {0.0f, 1.0f, 0.0f}));

        float focalY = (0.5f * float(cfg.height)) / std::tan(cam.fovY * 0.5f);
        u.camPos     = {eye.x, eye.y, eye.z, focalY};
        u.camForward = {fwd.x, fwd.y, fwd.z, zn};
        u.camRight   = {right.x, right.y, right.z, cam.fovY};
        u.camUp      = {up.x, up.y, up.z, aspect};

        const float gravity = cfg.zeroG ? 0.0f : -42.0f;
        const float soundSpeed = 135.0f;
        const float rhoWater = 1.0f;
        const float rhoAir = 0.025f; // 40:1 water-to-air density ratio

        // per-scenario rest volume calibration so full water cell mass = 1.0 and air = rhoAir
        float waterVolCells = 905000.0f;
        float airVolCells   = 1380000.0f;
        if (cfg.scenario == 1u) { waterVolCells = 1110000.0f; airVolCells = 1175000.0f; }
        else if (cfg.scenario == 2u) { waterVolCells = 890000.0f; airVolCells = 1400000.0f; }

        uint32_t numAir = cfg.numParticles - numWater;
        u.simParams    = {kSimDt, simTime, gravity, soundSpeed};
        u.phaseParams  = {rhoWater, rhoAir, (rhoWater * waterVolCells) / float(numWater), (rhoAir * airVolCells) / float(numAir)};
        u.solverParams = {0.96f, 0.90f, 0.25f, 0.16f};
        u.vortParams   = {1.65f, 3.80f, 0.978f, 138.0f};

        u.nozzlePos  = {0.0f, 0.0f, 0.0f, 10.0f};
        u.nozzleDir  = {0.0f, -1.0f, 0.0f, 0.0f};
        u.nozzlePos2 = {0.0f, 0.0f, 0.0f, 10.0f};
        u.nozzleDir2 = {0.0f, -1.0f, 0.0f, 0.0f};

        if (cfg.autoNozzles) {
            if (cfg.scenario == 0u) {
                float cyc = std::fmod(simTime, 3.8f);
                bool scripted = (cyc > 0.62f && cyc < 2.15f);
                bool forced = (cfg.burstFrame >= 0 && int32_t(frameIdx) >= cfg.burstFrame && int32_t(frameIdx) < cfg.burstFrame + 32);
                if (scripted || forced) {
                    float env = scripted ? std::sin(kPi * (cyc - 0.62f) / 1.53f) : 1.0f;
                    Vec3 d = normalize3({-0.86f, -0.49f, 0.08f * std::sin(simTime * 3.0f)});
                    u.nozzlePos = {164.0f, 70.0f, 56.0f, 13.0f};
                    u.nozzleDir = {d.x, d.y, d.z, 820.0f * (0.42f + 0.58f * env)};
                }
            } else if (cfg.scenario == 2u) {
                float sw = std::sin(simTime * 1.35f) * 11.0f;
                Vec3 d1 = normalize3({ 0.28f, -0.95f,  0.14f * std::cos(simTime * 1.8f)});
                Vec3 d2 = normalize3({-0.28f, -0.95f, -0.14f * std::cos(simTime * 1.8f)});
                u.nozzlePos  = {58.0f + sw * 0.4f, 68.0f, 56.0f + sw * 0.65f, 11.0f};
                u.nozzleDir  = {d1.x, d1.y, d1.z, 580.0f};
                u.nozzlePos2 = {134.0f - sw * 0.4f, 68.0f, 56.0f - sw * 0.65f, 11.0f};
                u.nozzleDir2 = {d2.x, d2.y, d2.z, 580.0f};
            }
        }

        if (gInput.manualBurstTimer > 0.0f) {
            u.nozzlePos  = {96.0f, 52.0f, 56.0f, 16.5f};
            u.nozzleDir  = {0.0f, -1.0f, 0.0f, 960.0f};
            u.nozzlePos2 = {96.0f, 52.0f, 56.0f, 16.5f};
            u.nozzleDir2 = {0.0f,  1.0f, 0.0f, 780.0f};
        }

        if (liveInteractive && (gInput.rmb || gInput.mmb) && swapExtent.width > 0 && swapExtent.height > 0) {
            float nx = (float(gInput.curX) / float(swapExtent.width)) * 2.0f - 1.0f;
            float ny = 1.0f - (float(gInput.curY) / float(swapExtent.height)) * 2.0f;
            float th = std::tan(cam.fovY * 0.5f);
            Vec3 ray = normalize3(fwd + right * (nx * aspect * th) + up * (ny * th));
            float denom = dot3(ray, fwd);
            float tHit = (std::abs(denom) > 1e-4f) ? (dot3(cam.target - eye, fwd) / denom) : cam.dist;
            Vec3 hit = eye + ray * tHit;
            hit.x = std::clamp(hit.x, 8.0f, float(NX0 - 8));
            hit.y = std::clamp(hit.y, 10.0f, float(NY0 - 8));
            hit.z = std::clamp(hit.z, 8.0f, float(NZ0 - 8));

            bool vacuum = gInput.mmb || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
            if (vacuum) {
                u.nozzlePos = {hit.x, hit.y, hit.z, 16.0f};
                u.nozzleDir = {0.0f, 1.0f, 0.0f, -720.0f};
            } else {
                Vec3 start = hit - ray * 20.0f;
                start.x = std::clamp(start.x, 6.0f, float(NX0 - 6));
                start.y = std::clamp(start.y, 12.0f, float(NY0 - 6));
                start.z = std::clamp(start.z, 6.0f, float(NZ0 - 6));
                u.nozzlePos = {start.x, start.y, start.z, 13.0f};
                u.nozzleDir = {ray.x, ray.y, ray.z, 880.0f};
            }
        }

        u.counts = {cfg.numParticles, numWater, cfg.width, cfg.height};
        u.flags  = {cfg.scenario, cfg.vizMode, frameIdx, pingPong};
        u.timingsA = {smoothFps, smoothT.totalMs, smoothT.p2gMs, smoothT.mgSorMs};
        u.timingsB = {smoothT.g2pMs, smoothT.sortMs, smoothT.renderMs, smoothT.forcesMs};

        float pMaxKpa = (lastStats.maxPressBits > 0u) ? pressToKpa(orderedUintToFloat(lastStats.maxPressBits)) : 0.0f;
        float pMinKpa = (lastStats.minPressBits < 0xFFFFFFFFu) ? pressToKpa(orderedUintToFloat(lastStats.minPressBits)) : 0.0f;
        float meanDiv = (lastStats.activeWaterCells > 0u) ? (lastStats.sumAbsDiv / float(lastStats.activeWaterCells)) : 0.0f;
        u.hudStats = {std::clamp(pMaxKpa, -99.9f, 99.9f), std::clamp(pMinKpa, -99.9f, 99.9f), meanDiv, uintToFloat(lastStats.maxSpeedBits)};
        u.renderParams = {gInput.airGain, gInput.sliceZ, 0.0f, cfg.showHud ? 1.0f : 0.0f};

        std::memcpy(uboRing[slot].mapped, &u, sizeof(u));
    }

    PassTimings harvestSlot(uint32_t slot) {
        PassTimings pt{};
        if (!slotSubmitted[slot]) return pt;
        VK_CHECK(vk.WaitForFences(device, 1, &fenceRing[slot], VK_TRUE, ~0ULL));
        slotSubmitted[slot] = false;

        if (slotHadPhysics[slot] && slotHadStats[slot]) {
            std::memcpy(&lastStats, statsReadback.mapped, sizeof(StatsData));
        }

        uint64_t q[kQueryCount]{};
        if (vk.GetQueryPoolResults(device, queryRing[slot], 0, 14, sizeof(q), q, sizeof(uint64_t),
                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS) {
            return pt;
        }
        auto dtMs = [&](uint32_t a, uint32_t b) {
            return (q[b] >= q[a]) ? float(double(q[b] - q[a]) * double(timestampPeriodNs) * 1e-6) : 0.0f;
        };

        pt.sortMs       = dtMs(0, 1);
        pt.clearMs      = dtMs(1, 2);
        pt.p2gMs        = dtMs(2, 3);
        pt.forcesMs     = dtMs(3, 4);
        pt.mgSorMs      = dtMs(4, 5);
        pt.projectMs    = dtMs(5, 6);
        pt.g2pMs        = dtMs(6, 7);
        pt.statsMs      = dtMs(7, 8);
        pt.splatWaterMs = dtMs(9, 10);
        pt.splatAirMs   = dtMs(10, 11);
        pt.smoothMs     = dtMs(11, 12);
        pt.shadeMs      = dtMs(12, 13);
        pt.renderMs     = dtMs(8, 13);
        pt.totalMs      = dtMs(0, 13);

        auto ema = [](float& dst, float src, float alpha, bool init) {
            dst = init ? src : (dst + alpha * (src - dst));
        };
        if (slotHadPhysics[slot]) {
            bool init = !hasInitPhysTiming;
            ema(smoothT.p2gMs, pt.p2gMs, 0.16f, init);
            ema(smoothT.forcesMs, pt.forcesMs, 0.16f, init);
            ema(smoothT.mgSorMs, pt.mgSorMs, 0.16f, init);
            ema(smoothT.projectMs, pt.projectMs, 0.16f, init);
            ema(smoothT.g2pMs, pt.g2pMs, 0.16f, init);
            if (slotHadSort[slot]) ema(smoothT.sortMs, pt.sortMs, 0.25f, init || smoothT.sortMs <= 0.001f);
            hasInitPhysTiming = true;
        }
        if (slotHadRender[slot]) {
            ema(smoothT.renderMs, pt.renderMs, 0.16f, !hasInitRendTiming);
            hasInitRendTiming = true;
        }
        if (slotHadPhysics[slot] && slotHadRender[slot] && pt.totalMs > 0.05f) {
            ema(smoothT.totalMs, pt.totalMs, 0.16f, !hasInitFullTiming);
            smoothFps = 1000.0f / std::max(smoothT.totalMs, 0.1f);
            hasInitFullTiming = true;
        }
        return pt;
    }

    void resetScenario(uint32_t scen, const Camera& cam) {
        vk.DeviceWaitIdle(device);
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) slotSubmitted[i] = false;
        cfg.scenario = scen;
        frameIdx = 0;
        pingPong = 0;
        simTime = 0.0f;
        lastStats = {};
        hasInitFullTiming = hasInitPhysTiming = hasInitRendTiming = false;
        ringIdx = 0;
        cmd = cmdRing[0];
        descSet = descSetRing[0];
        writeUBO(0, cam, false);

        VK_CHECK(vk.ResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        VK_CHECK(vk.BeginCommandBuffer(cmd, &bi));
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0, 1, &descSet, 0, nullptr);

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_GRID_CLEAR]);
        push({1u});
        vk.CmdDispatch(cmd, (TOTAL_MG + 255u) / 256u, 1, 1);

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_INIT]);
        vk.CmdDispatch(cmd, (cfg.numParticles + 255u) / 256u, 1, 1);
        memBarrier();

        // initial sort populates binCounts/binOffsets so tiled P2G is valid on frame 0
        recordSpatialSort(0u);

        VK_CHECK(vk.EndCommandBuffer(cmd));
        submitSlot(0, VK_NULL_HANDLE, VK_NULL_HANDLE, true);
        pingPong = 1u;
    }

    void recordSpatialSort(uint32_t srcPP) {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_SORT]);
        push({0u, srcPP}); vk.CmdDispatch(cmd, (NUM_BINS_PAD + 255u) / 256u, 1, 1); memBarrier();
        push({1u, srcPP}); vk.CmdDispatch(cmd, (cfg.numParticles + 255u) / 256u, 1, 1); memBarrier();
        push({2u, srcPP}); vk.CmdDispatch(cmd, SORT_BLOCKS, 1, 1); memBarrier();
        push({3u, srcPP}); vk.CmdDispatch(cmd, 1, 1, 1); memBarrier();
        push({4u, srcPP}); vk.CmdDispatch(cmd, SORT_BLOCKS, 1, 1); memBarrier();
        push({5u, srcPP}); vk.CmdDispatch(cmd, (cfg.numParticles + 255u) / 256u, 1, 1); memBarrier();
    }

    void recordSorSmooth(uint32_t level, uint32_t iters, float omega) {
        uint32_t nx = (level == 0) ? NX0 : ((level == 1) ? NX1 : NX2);
        uint32_t ny = (level == 0) ? NY0 : ((level == 1) ? NY1 : NY2);
        uint32_t nz = (level == 0) ? NZ0 : ((level == 1) ? NZ1 : NZ2);
        uint32_t gx = ((nx / 2u) + 7u) / 8u;
        uint32_t gy = (ny + 3u) / 4u;
        uint32_t gz = (nz + 3u) / 4u;

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_PRESS_SOR]);
        for (uint32_t k = 0; k < iters; ++k) {
            push({level, 0u, 0, 0, omega}); vk.CmdDispatch(cmd, gx, gy, gz); memBarrier();
            push({level, 1u, 0, 0, omega}); vk.CmdDispatch(cmd, gx, gy, gz); memBarrier();
        }
    }

    void submitSlot(uint32_t slot, VkSemaphore waitSem, VkSemaphore sigSem, bool waitNow) {
        VK_CHECK(vk.ResetFences(device, 1, &fenceRing[slot]));
        VkFlags waitStage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.waitSemaphoreCount = waitSem ? 1u : 0u;
        si.pWaitSemaphores = waitSem ? &waitSem : nullptr;
        si.pWaitDstStageMask = waitSem ? &waitStage : nullptr;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmdRing[slot];
        si.signalSemaphoreCount = sigSem ? 1u : 0u;
        si.pSignalSemaphores = sigSem ? &sigSem : nullptr;
        VK_CHECK(vk.QueueSubmit(queue, 1, &si, fenceRing[slot]));
        if (waitNow) {
            VK_CHECK(vk.WaitForFences(device, 1, &fenceRing[slot], VK_TRUE, ~0ULL));
            slotSubmitted[slot] = false;
        }
    }

    PassTimings stepAndRender(const Camera& cam, bool doPhysics, bool doRender, bool doStats,
                              bool copyToStaging, bool presentToSwapchain, bool liveInteractive,
                              bool asyncOverlap = false) {
        uint32_t slot = ringIdx;
        if (asyncOverlap) {
            harvestSlot(slot);
        } else {
            VK_CHECK(vk.WaitForFences(device, 1, &fenceRing[slot], VK_TRUE, ~0ULL));
        }

        uint32_t swapIdx = 0;
        bool canPresent = presentToSwapchain && swapchain != VK_NULL_HANDLE;
        if (canPresent) {
            // 1s timeout prevents blocking indefinitely during window close or minimize
            VkResult ar = vk.AcquireNextImageKHR(device, swapchain, 1000000000ULL, semAcquireRing[slot], VK_NULL_HANDLE, &swapIdx);
            if (ar == VK_ERROR_OUT_OF_DATE_KHR) { createSwapchain(); return {}; }
            if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) return {};
        }

        cmd = cmdRing[slot];
        descSet = descSetRing[slot];
        VkQueryPool qp = queryRing[slot];

        bool doSort = doPhysics && (cfg.sortEvery > 0u) && (frameIdx > 0u) && ((frameIdx % cfg.sortEvery) == 0u);
        uint32_t preSortPP = pingPong;
        if (doSort) pingPong ^= 1u;

        writeUBO(slot, cam, liveInteractive);

        VK_CHECK(vk.ResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        VK_CHECK(vk.BeginCommandBuffer(cmd, &bi));

        // order compute writes across overlapped frames on the same queue
        memBarrier();

        vk.CmdResetQueryPool(cmd, qp, 0, kQueryCount);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0, 1, &descSet, 0, nullptr);

        auto ts = [&](uint32_t q) {
            vk.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp, q);
        };

        const uint32_t partGroups = (cfg.numParticles + 255u) / 256u;
        const uint32_t g0x = (NX0 + 7u) / 8u, g0y = (NY0 + 3u) / 4u, g0z = (NZ0 + 3u) / 4u;
        const uint32_t g1x = (NX1 + 7u) / 8u, g1y = (NY1 + 3u) / 4u, g1z = (NZ1 + 3u) / 4u;
        const uint32_t g2x = (NX2 + 7u) / 8u, g2y = (NY2 + 3u) / 4u, g2z = (NZ2 + 3u) / 4u;

        ts(0);
        if (doSort) recordSpatialSort(preSortPP);
        ts(1);

        if (doPhysics) {
            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_GRID_CLEAR]);
            push({0u});
            vk.CmdDispatch(cmd, (CELLS0 + 255u) / 256u, 1, 1);
            memBarrier();
            ts(2);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_P2G]);
            if (cfg.tiledP2G && cfg.sortEvery > 0u) {
                push({0u});
                vk.CmdDispatch(cmd, NUM_BINS, 1, 1);
            } else {
                push({1u});
                vk.CmdDispatch(cmd, (cfg.numParticles + 127u) / 128u, 1, 1);
            }
            memBarrier();
            ts(3);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_GRID_NORM]);
            push({0u}); vk.CmdDispatch(cmd, g0x, g0y, g0z); memBarrier();
            push({1u}); vk.CmdDispatch(cmd, g0x, g0y, g0z); memBarrier();

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_GRID_VORT]);
            vk.CmdDispatch(cmd, g0x, g0y, g0z); memBarrier();

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_GRID_FORCES]);
            push({0u}); vk.CmdDispatch(cmd, g0x, g0y, g0z); memBarrier();
            push({1u}); vk.CmdDispatch(cmd, g0x, g0y, g0z); memBarrier();
            ts(4);

            // 3-level MG V-cycle solve
            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_MG_OPS]);
            push({0u, 0u}); vk.CmdDispatch(cmd, g1x, g1y, g1z); memBarrier();
            push({0u, 1u}); vk.CmdDispatch(cmd, g2x, g2y, g2z); memBarrier();

            for (uint32_t vc = 0; vc < cfg.vcycles; ++vc) {
                recordSorSmooth(0u, 3u, 1.25f);
                vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_MG_OPS]);
                push({1u, 0u}); vk.CmdDispatch(cmd, g1x, g1y, g1z); memBarrier();

                recordSorSmooth(1u, 4u, 1.35f);
                vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_MG_OPS]);
                push({1u, 1u}); vk.CmdDispatch(cmd, g2x, g2y, g2z); memBarrier();

                recordSorSmooth(2u, 16u, 1.56f);

                vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_MG_OPS]);
                push({2u, 1u, 0, 0, 1.0f}); vk.CmdDispatch(cmd, g1x, g1y, g1z); memBarrier();
                recordSorSmooth(1u, 4u, 1.35f);

                vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_MG_OPS]);
                push({2u, 0u, 0, 0, 0.92f}); vk.CmdDispatch(cmd, g0x, g0y, g0z); memBarrier();
                recordSorSmooth(0u, 6u, 1.46f);
            }
            ts(5);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_GRID_PROJ]);
            vk.CmdDispatch(cmd, g0x, g0y, g0z);
            memBarrier();
            ts(6);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_G2P]);
            vk.CmdDispatch(cmd, partGroups, 1, 1);
            memBarrier();
            ts(7);

            if (doStats) {
                vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_STATS]);
                push({0u}); vk.CmdDispatch(cmd, 1, 1, 1); memBarrier();
                push({1u}); vk.CmdDispatch(cmd, (CELLS0 + 255u) / 256u, 1, 1); memBarrier();
                VkBufferCopy bc{0, 0, sizeof(StatsData)};
                vk.CmdCopyBuffer(cmd, ssbo[33].buf, statsReadback.buf, 1, &bc);
            }
            ts(8);

            frameIdx++;
            simTime += kSimDt;
        } else {
            for (uint32_t q = 2; q <= 8; ++q) ts(q);
        }

        if (doRender) {
            if (outImgLayout != VK_IMAGE_LAYOUT_GENERAL) {
                transitionImage(outImg, outImgLayout, VK_IMAGE_LAYOUT_GENERAL,
                                VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                0, VK_ACCESS_SHADER_WRITE_BIT);
                outImgLayout = VK_IMAGE_LAYOUT_GENERAL;
            }
            uint32_t rx = (cfg.width + 15u) / 16u;
            uint32_t ry = (cfg.height + 15u) / 16u;

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_R_CLEAR]);
            vk.CmdDispatch(cmd, rx, ry, 1); memBarrier();
            ts(9);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_R_WATER]);
            vk.CmdDispatch(cmd, partGroups, 1, 1); memBarrier();
            ts(10);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_R_AIR]);
            vk.CmdDispatch(cmd, partGroups, 1, 1); memBarrier();
            ts(11);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_R_SMOOTH]);
            for (uint32_t si = 0; si < cfg.smoothIters; ++si) {
                push({0u}); vk.CmdDispatch(cmd, rx, ry, 1); memBarrier();
                push({1u}); vk.CmdDispatch(cmd, rx, ry, 1); memBarrier();
            }
            ts(12);

            vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[PIPE_R_SHADE]);
            vk.CmdDispatch(cmd, rx, ry, 1);
            ts(13);

            if (copyToStaging || canPresent) {
                transitionImage(outImg, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
                outImgLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            }
            if (copyToStaging) {
                VkBufferImageCopy bic{};
                bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                bic.imageExtent = {cfg.width, cfg.height, 1};
                vk.CmdCopyImageToBuffer(cmd, outImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, imgStaging.buf, 1, &bic);
            }
            if (canPresent) {
                VkImage scImg = swapImages[swapIdx];
                transitionImage(scImg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, VK_ACCESS_TRANSFER_WRITE_BIT);
                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.srcOffsets[1] = {static_cast<int32_t>(cfg.width), static_cast<int32_t>(cfg.height), 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                blit.dstOffsets[1] = {static_cast<int32_t>(swapExtent.width), static_cast<int32_t>(swapExtent.height), 1};
                vk.CmdBlitImage(cmd, outImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                scImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
                transitionImage(scImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                VK_ACCESS_TRANSFER_WRITE_BIT, 0);
            }
        } else {
            for (uint32_t q = 9; q <= 13; ++q) ts(q);
        }

        VK_CHECK(vk.EndCommandBuffer(cmd));

        slotSubmitted[slot]  = true;
        slotHadPhysics[slot] = doPhysics;
        slotHadRender[slot]  = doRender;
        slotHadSort[slot]    = doSort;
        slotHadStats[slot]   = doStats;

        bool mustWaitNow = !asyncOverlap || copyToStaging;
        VkSemaphore sigPresSem = canPresent ? semPresentPerImage[swapIdx] : VK_NULL_HANDLE;
        submitSlot(slot, canPresent ? semAcquireRing[slot] : VK_NULL_HANDLE, sigPresSem, false);

        if (canPresent) {
            VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr, 1, &sigPresSem, 1, &swapchain, &swapIdx, nullptr};
            VkResult pr = vk.QueuePresentKHR(queue, &pi);
            if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR) createSwapchain();
        }

        ringIdx = (ringIdx + 1u) % kMaxFramesInFlight;
        return mustWaitNow ? harvestSlot(slot) : smoothT;
    }

    void writeScreenshot(const std::string& path) const {
        fs::create_directories(fs::path(path).parent_path());
        const auto* rgba = static_cast<const uint8_t*>(imgStaging.mapped);
        if (savePng(path, rgba, cfg.width, cfg.height)) {
            std::printf("[SHOT] saved %s (%ux%u)\n", path.c_str(), cfg.width, cfg.height);
        } else {
            std::fprintf(stderr, "[WARN] failed saving %s\n", path.c_str());
        }
        std::fflush(stdout);
    }

    void shutdown() {
        auto t0 = std::chrono::high_resolution_clock::now();
        if (hwnd) {
            ReleaseCapture();
            ShowWindow(hwnd, SW_HIDE);
        }
        if (device) {
            for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
                if (slotSubmitted[i] && fenceRing[i]) {
                    vk.WaitForFences(device, 1, &fenceRing[i], VK_TRUE, 2000000000ULL);
                    slotSubmitted[i] = false;
                }
            }
            if (queue) vk.QueueWaitIdle(queue);
            vk.DeviceWaitIdle(device);
        }
        destroyPresentSemaphores();
        if (swapchain) { vk.DestroySwapchainKHR(device, swapchain, nullptr); swapchain = VK_NULL_HANDLE; }
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            if (semAcquireRing[i]) { vk.DestroySemaphore(device, semAcquireRing[i], nullptr); semAcquireRing[i] = VK_NULL_HANDLE; }
        }
        for (int i = 0; i < PIPE_COUNT; ++i) {
            if (pipes[i]) { vk.DestroyPipeline(device, pipes[i], nullptr); pipes[i] = VK_NULL_HANDLE; }
        }
        if (pipeLayout) { vk.DestroyPipelineLayout(device, pipeLayout, nullptr); pipeLayout = VK_NULL_HANDLE; }
        if (dsPool) { vk.DestroyDescriptorPool(device, dsPool, nullptr); dsPool = VK_NULL_HANDLE; }
        if (dsLayout) { vk.DestroyDescriptorSetLayout(device, dsLayout, nullptr); dsLayout = VK_NULL_HANDLE; }
        if (outImgView) { vk.DestroyImageView(device, outImgView, nullptr); outImgView = VK_NULL_HANDLE; }
        if (outImg) { vk.DestroyImage(device, outImg, nullptr); outImg = VK_NULL_HANDLE; }
        if (outImgMem) { vk.FreeMemory(device, outImgMem, nullptr); outImgMem = VK_NULL_HANDLE; }
        for (uint32_t i = 0; i < kSsboCount; ++i) destroyBuffer(ssbo[i]);
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) destroyBuffer(uboRing[i]);
        destroyBuffer(statsReadback);
        destroyBuffer(imgStaging);
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            if (queryRing[i]) { vk.DestroyQueryPool(device, queryRing[i], nullptr); queryRing[i] = VK_NULL_HANDLE; }
            if (fenceRing[i]) { vk.DestroyFence(device, fenceRing[i], nullptr); fenceRing[i] = VK_NULL_HANDLE; }
        }
        if (cmdPool) { vk.DestroyCommandPool(device, cmdPool, nullptr); cmdPool = VK_NULL_HANDLE; }
        if (device) { vk.DestroyDevice(device, nullptr); device = VK_NULL_HANDLE; }
        if (surface) { vk.DestroySurfaceKHR(instance, surface, nullptr); surface = VK_NULL_HANDLE; }
        if (instance) { vk.DestroyInstance(instance, nullptr); instance = VK_NULL_HANDLE; }
        if (hwnd) { DestroyWindow(hwnd); hwnd = nullptr; gMainHwnd = nullptr; }

        if (!isHeadless) {
            double ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t0).count();
            std::printf("[EXIT] shutdown completed in %.1f ms\n", ms);
            std::fflush(stdout);
        }
        gShutdownDone.store(true, std::memory_order_release);
    }
};

static void printTimingRow(const std::vector<float>& vals, const char* label) {
    if (vals.empty()) return;
    auto s = vals;
    std::sort(s.begin(), s.end());
    double avg = std::accumulate(s.begin(), s.end(), 0.0) / double(s.size());
    float med = s[s.size() / 2];
    float p95 = s[std::min(s.size() - 1, (s.size() * 95) / 100)];
    std::printf("  %-18s : avg %6.3f ms | med %6.3f ms | p95 %6.3f ms | min %6.3f ms\n",
                label, avg, med, p95, s.front());
}

static void runBenchmark(VulkanFluidEngine& eng, const Camera& cam) {
    const AppConfig& cfg = eng.cfg;
    eng.resetScenario(cfg.scenario, cam);
    const uint32_t warmup = 10;
    float initWaterMass = 0.0f, initAirMass = 0.0f;
    uint32_t totalNans = 0;

    std::vector<float> vTotal, vPhys, vSort, vP2g, vForces, vMg, vProj, vG2p, vRend, vSW, vSA, vSm, vSh;
    double sumDivAll = 0.0;
    float peakAirPos = -1e9f, peakAirNeg = 1e9f, peakSpeed = 0.0f;

    auto wall0 = std::chrono::high_resolution_clock::now();
    for (uint32_t f = 0; f < warmup + cfg.benchmarkFrames; ++f) {
        PassTimings pt = eng.stepAndRender(cam, true, true, true, false, false, false, false);
        if (f == 1) {
            initWaterMass = eng.lastStats.sumWaterMass;
            initAirMass   = eng.lastStats.sumAirMass;
        }
        totalNans += eng.lastStats.nanCount;
        if (f >= warmup) {
            vTotal.push_back(pt.totalMs);
            vPhys.push_back(pt.sortMs + pt.clearMs + pt.p2gMs + pt.forcesMs + pt.mgSorMs + pt.projectMs + pt.g2pMs);
            if (pt.sortMs > 0.005f) vSort.push_back(pt.sortMs);
            vP2g.push_back(pt.p2gMs);
            vForces.push_back(pt.forcesMs);
            vMg.push_back(pt.mgSorMs);
            vProj.push_back(pt.projectMs);
            vG2p.push_back(pt.g2pMs);
            vRend.push_back(pt.renderMs);
            vSW.push_back(pt.splatWaterMs);
            vSA.push_back(pt.splatAirMs);
            vSm.push_back(pt.smoothMs);
            vSh.push_back(pt.shadeMs);

            float pMax = pressToKpa(orderedUintToFloat(eng.lastStats.maxPressBits));
            float pMin = pressToKpa(orderedUintToFloat(eng.lastStats.minPressBits));
            float mDiv = (eng.lastStats.activeWaterCells > 0u) ? (eng.lastStats.sumAbsDiv / float(eng.lastStats.activeWaterCells)) : 0.0f;
            peakAirPos = std::max(peakAirPos, pMax);
            peakAirNeg = std::min(peakAirNeg, pMin);
            peakSpeed  = std::max(peakSpeed, uintToFloat(eng.lastStats.maxSpeedBits));
            sumDivAll += mDiv;

            if (((f - warmup + 1) % 30) == 0 || f == warmup + cfg.benchmarkFrames - 1) {
                std::printf("[BENCH] Frame %3u | Total %5.2f ms (%5.1f FPS) | P2G %4.2f | MG %4.2f | G2P %4.2f | Rend %4.2f | AirP %+5.1f/%+5.1f kPa | mean|div| %.4f\n",
                            f, pt.totalMs, 1000.0f / std::max(pt.totalMs, 0.01f),
                            pt.p2gMs, pt.mgSorMs, pt.g2pMs, pt.renderMs, pMax, pMin, mDiv);
                std::fflush(stdout);
            }
        }
        if (f == warmup - 1) wall0 = std::chrono::high_resolution_clock::now();
    }
    double wallSec = std::chrono::duration<double>(std::chrono::high_resolution_clock::now() - wall0).count();
    double avgTotal = std::accumulate(vTotal.begin(), vTotal.end(), 0.0) / double(vTotal.size());
    double avgPhys  = std::accumulate(vPhys.begin(), vPhys.end(), 0.0) / double(vPhys.size());
    double wDrift = (initWaterMass > 1.0f) ? 100.0 * std::abs(eng.lastStats.sumWaterMass - initWaterMass) / initWaterMass : 0.0;
    double aDrift = (initAirMass   > 1.0f) ? 100.0 * std::abs(eng.lastStats.sumAirMass   - initAirMass)   / initAirMass   : 0.0;
    double meanDiv = sumDivAll / double(cfg.benchmarkFrames);

    std::printf("\n--- GPU TIMESTAMP BREAKDOWN (%u frames, %u particles) ---\n", cfg.benchmarkFrames, cfg.numParticles);
    printTimingRow(vTotal,  "TOTAL GPU FRAME");
    printTimingRow(vPhys,   "Physics Subtotal");
    printTimingRow(vSort,   "  Sort (every N)");
    printTimingRow(vP2g,    "  P2G Scatter");
    printTimingRow(vForces, "  Norm+Vort+Forces");
    printTimingRow(vMg,     "  3-Lvl MG-SOR");
    printTimingRow(vProj,   "  MAC Project");
    printTimingRow(vG2p,    "  G2P FLIP+Advect");
    printTimingRow(vRend,   "Render Subtotal");
    printTimingRow(vSW,     "  Splat Water");
    printTimingRow(vSA,     "  Splat Air");
    printTimingRow(vSm,     "  Bilateral Smooth");
    printTimingRow(vSh,     "  PBR Shade + HUD");
    std::printf("\n--- THROUGHPUT & DIAGNOSTICS ---\n");
    std::printf("  GPU FPS (sim+render) : %.1f FPS (wall-clock: %.1f FPS)\n", 1000.0 / avgTotal, cfg.benchmarkFrames / wallSec);
    std::printf("  Physics-only rate    : %.1f steps/s (%.2f M particles/sec)\n",
                1000.0 / avgPhys, (double(cfg.numParticles) * 1e-6) * (1000.0 / avgPhys));
    std::printf("  Air Pressure Range   : %+.2f kPa / %+.2f kPa\n", peakAirPos, peakAirNeg);
    std::printf("  Mean Water |div(u)|  : %.4f cells/s (dt*div = %.5f)\n", meanDiv, meanDiv * kSimDt);
    std::printf("  Peak Velocity        : %.2f cells/s\n", peakSpeed);
    std::printf("  Mass Drift           : Water %.4f%% | Air %.4f%%\n", wDrift, aDrift);
    std::printf("  Kinetic Energy (end) : Water %.1f | Air %.1f\n", eng.lastStats.sumWaterKE, eng.lastStats.sumAirKE);
    std::printf("  NaN / Inf Count      : %u\n", totalNans);
    std::printf("------------------------------------------------------------------------\n");
}

static void runCapture(VulkanFluidEngine& eng) {
    fs::create_directories(eng.cfg.outDir);
    gInput.airGain = 1.25f;
    gInput.sliceZ = 0.50f;
    const float fov = 40.0f * kPi / 180.0f;

    auto renderShot = [&](const char* name, uint32_t viz, const Camera& c) {
        eng.cfg.vizMode = viz;
        eng.stepAndRender(c, false, true, false, true, false, false, false);
        eng.writeScreenshot((fs::path(eng.cfg.outDir) / name).string());
    };

    // scenario 0 - dam break + air cannon
    Camera cDam = {{96.0f, 48.0f, 56.0f}, 0.22f, 0.19f, 266.0f, fov};
    eng.cfg.vizMode = 0;
    eng.resetScenario(0, cDam);
    for (uint32_t f = 0; f <= 136; ++f) {
        bool warmR = (f >= 44 && f <= 52) || (f >= 92 && f <= 100) || (f >= 126 && f <= 134);
        eng.stepAndRender(cDam, true, warmR, warmR || (f % 4 == 0), false, false, false, false);
        if (f == 52) {
            renderShot("01_dambreak_plunge_dual.png", 0, cDam);
        } else if (f == 100) {
            renderShot("02_dambreak_aircannon_dual.png", 0, cDam);
            renderShot("03_dambreak_pressure_slice.png", 1, {{96.0f, 49.0f, 56.0f}, 0.07f, 0.13f, 256.0f, fov});
            renderShot("04_dambreak_air_only.png", 3, cDam);
        } else if (f == 134) {
            renderShot("05_dambreak_rebound_dual.png", 0, {{110.0f, 48.0f, 56.0f}, -0.26f, 0.19f, 232.0f, fov});
        }
    }

    // scenario 1 - underwater air blowout
    Camera cBlow = {{96.0f, 50.0f, 56.0f}, 0.14f, 0.17f, 266.0f, fov};
    eng.cfg.vizMode = 0;
    eng.resetScenario(1, cBlow);
    for (uint32_t f = 0; f <= 108; ++f) {
        bool warmR = (f >= 30 && f <= 36) || (f >= 68 && f <= 74) || (f >= 98 && f <= 106);
        eng.stepAndRender(cBlow, true, warmR, warmR || (f % 4 == 0), false, false, false, false);
        if (f == 36) {
            renderShot("06_blowout_bubbles_dual.png", 0, cBlow);
            renderShot("07_blowout_pressure_slice.png", 1, {{96.0f, 50.0f, 56.0f}, 0.05f, 0.11f, 256.0f, fov});
        } else if (f == 74) {
            renderShot("08_blowout_breach_dual.png", 0, {{96.0f, 52.0f, 56.0f}, 0.22f, 0.21f, 266.0f, fov});
        } else if (f == 106) {
            renderShot("09_blowout_plume_dual.png", 0, {{96.0f, 54.0f, 56.0f}, 0.26f, 0.22f, 270.0f, fov});
        }
    }

    // scenario 2 - twin supersonic air-jet vortex
    Camera cJet = {{96.0f, 48.0f, 56.0f}, 0.16f, 0.26f, 266.0f, fov};
    eng.cfg.vizMode = 0;
    eng.resetScenario(2, cJet);
    for (uint32_t f = 0; f <= 66; ++f) {
        bool warmR = (f >= 56 && f <= 64);
        eng.stepAndRender(cJet, true, warmR, warmR || (f % 4 == 0), false, false, false, false);
        if (f == 64) {
            renderShot("10_twinjet_craters_dual.png", 0, cJet);
            renderShot("11_twinjet_air_only.png", 3, cJet);
        }
    }
}

static void runInteractive(VulkanFluidEngine& eng, const Camera& initCam) {
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    std::printf("\nControls:\n"
                "  Left-Drag / WASD / Arrows : Orbit 3D camera  |  Scroll : Zoom\n"
                "  Right-Drag                : Fire High-Pressure Air Cannon\n"
                "  Shift+Right-Drag / MMB    : Low-Pressure Vacuum Tornado\n"
                "  B / Space                 : Omnidirectional Air Shockwave Burst\n"
                "  1 / 2 / 3                 : Switch Scenario (DamBreak / Blowout / TwinJet)\n"
                "  V                         : Cycle View (Dual PBR / Pressure Slice / Fluid / Air)\n"
                "  [ / ]                     : Move Z-Pressure Cutaway Slice Plane\n"
                "  - / =                     : Adjust Air-Pressure Glow Intensity\n"
                "  G                         : Toggle Zero-Gravity Mode\n"
                "  T                         : Toggle Scripted Auto-Nozzles\n"
                "  M                         : Toggle 1 vs 2 Multigrid V-Cycles\n"
                "  P                         : Pause/Resume  |  R : Reset  |  H : HUD\n"
                "  C / F2                    : Save 1080p PNG | F11 : Fullscreen | Esc : Exit\n\n");
    std::fflush(stdout);

    gInput.cam = initCam;
    gInput.camTarget = initCam;
    eng.resetScenario(eng.cfg.scenario, gInput.cam);

    int shotNum = 1;
    auto lastWall = std::chrono::high_resolution_clock::now();
    float titleTimer = 0.0f;
    MSG msg{};

    while (!gInput.wantQuit && !gConsoleQuit.load(std::memory_order_acquire)) {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (gInput.wantQuit || gConsoleQuit.load(std::memory_order_acquire)) break;

        auto now = std::chrono::high_resolution_clock::now();
        float realDt = std::clamp(std::chrono::duration<float>(now - lastWall).count(), 0.0005f, 0.1f);
        lastWall = now;

        float keySpd = 1.45f * realDt;
        if ((GetAsyncKeyState('A') & 0x8000) || (GetAsyncKeyState(VK_LEFT)  & 0x8000)) gInput.camTarget.yaw -= keySpd;
        if ((GetAsyncKeyState('D') & 0x8000) || (GetAsyncKeyState(VK_RIGHT) & 0x8000)) gInput.camTarget.yaw += keySpd;
        if ((GetAsyncKeyState('W') & 0x8000) || (GetAsyncKeyState(VK_UP)    & 0x8000)) gInput.camTarget.pitch = std::min(1.32f, gInput.camTarget.pitch + keySpd * 0.7f);
        if ((GetAsyncKeyState('S') & 0x8000) || (GetAsyncKeyState(VK_DOWN)  & 0x8000)) gInput.camTarget.pitch = std::max(-0.55f, gInput.camTarget.pitch - keySpd * 0.7f);

        float damp = 1.0f - std::exp(-realDt * 18.0f);
        gInput.cam.yaw   += (gInput.camTarget.yaw   - gInput.cam.yaw)   * damp;
        gInput.cam.pitch += (gInput.camTarget.pitch - gInput.cam.pitch) * damp;
        gInput.cam.dist  += (gInput.camTarget.dist  - gInput.cam.dist)  * damp;

        if (gInput.wantFullscreen) { gInput.wantFullscreen = false; eng.toggleFullscreen(); }
        if (gInput.resized) { gInput.resized = false; eng.createSwapchain(); }
        if (gInput.toggleVcycles) { gInput.toggleVcycles = false; eng.cfg.vcycles = (eng.cfg.vcycles == 1u) ? 2u : 1u; }
        if (gInput.newScenario >= 0) {
            uint32_t ns = static_cast<uint32_t>(gInput.newScenario);
            gInput.newScenario = -1;
            eng.resetScenario(ns, gInput.cam);
        }
        if (gInput.wantReset) {
            gInput.wantReset = false;
            eng.resetScenario(eng.cfg.scenario, gInput.cam);
        }

        eng.cfg.vizMode = gInput.vizMode;
        eng.cfg.showHud = gInput.showHud;
        eng.cfg.zeroG = gInput.zeroG;
        eng.cfg.autoNozzles = gInput.autoNozzles;
        if (gInput.manualBurstTimer > 0.0f) gInput.manualBurstTimer = std::max(0.0f, gInput.manualBurstTimer - realDt);

        bool takeShot = gInput.wantShot;
        gInput.wantShot = false;
        bool doStats = (eng.frameIdx % 4u) == 0u;
        eng.stepAndRender(gInput.cam, !gInput.paused, true, doStats, takeShot, true, true, !takeShot);

        if (takeShot) {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "%s/live_shot_%03d.png", eng.cfg.outDir.c_str(), shotNum++);
            eng.writeScreenshot(buf);
        }

        titleTimer += realDt;
        if (titleTimer > 0.35f) {
            titleTimer = 0.0f;
            char title[256];
            std::snprintf(title, sizeof(title),
                          "VulkanFluid8M | %.2fM Particles | %.1f FPS (%.2f ms) | MG %uV%s%s",
                          double(eng.cfg.numParticles) * 1e-6, eng.smoothFps, eng.smoothT.totalMs,
                          eng.cfg.vcycles, eng.cfg.zeroG ? " | ZERO-G" : "", gInput.paused ? " | PAUSED" : "");
            SetWindowTextA(eng.hwnd, title);
        }
    }
}

static bool parseArgs(int argc, char** argv, AppConfig& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto nextU = [&]() -> uint32_t {
            return (i + 1 < argc) ? static_cast<uint32_t>(std::stoul(argv[++i])) : 0u;
        };
        if (a == "--particles") cfg.numParticles = nextU();
        else if (a == "--width") cfg.width = std::max(64u, nextU());
        else if (a == "--height") cfg.height = std::max(64u, nextU());
        else if (a == "--scenario") cfg.scenario = nextU() % 3u;
        else if (a == "--viz") cfg.vizMode = nextU() % 4u;
        else if (a == "--vcycles") cfg.vcycles = std::max(1u, nextU());
        else if (a == "--smooth") cfg.smoothIters = std::min(6u, nextU());
        else if (a == "--sort-every") cfg.sortEvery = nextU();
        else if (a == "--naive-p2g") cfg.tiledP2G = false;
        else if (a == "--zero-g") cfg.zeroG = true;
        else if (a == "--benchmark") cfg.benchmarkFrames = std::max(10u, nextU());
        else if (a == "--capture") cfg.captureMode = true;
        else if (a == "--no-hud") cfg.showHud = false;
        else if (a == "--burst-frame") cfg.burstFrame = static_cast<int32_t>(nextU());
        else if (a == "--spv-dir" && i + 1 < argc) cfg.spvDir = argv[++i];
        else if (a == "--out-dir" && i + 1 < argc) cfg.outDir = argv[++i];
        else if (a == "--help" || a == "-h") {
            std::printf("Usage: vulkan_fluid_8m.exe [options]\n"
                        "  --particles N     Total simulated particles (default 8388608)\n"
                        "  --width W         Render width (default 1920)\n"
                        "  --height H        Render height (default 1080)\n"
                        "  --scenario 0|1|2  0=DamBreak+AirJet, 1=AirBlowout, 2=TwinJetVortex\n"
                        "  --viz 0|1|2|3     0=DualPhase, 1=PressureSlice, 2=FluidOnly, 3=AirOnly\n"
                        "  --vcycles K       Multigrid V-cycles per step (default 2)\n"
                        "  --smooth K        Bilateral depth filter passes (default 3)\n"
                        "  --sort-every K    Spatial sort interval in frames (default 4, 0=off)\n"
                        "  --naive-p2g       Use direct global atomic P2G instead of tiled shared-mem\n"
                        "  --zero-g          Start in zero-gravity mode\n"
                        "  --benchmark N     Run headless N-frame GPU timestamp benchmark\n"
                        "  --capture         Capture 1080p showcase PNG frames\n"
                        "  --no-hud          Hide shader telemetry HUD\n");
            return false;
        }
    }
    return true;
}

int main(int argc, char** argv) {
    AppConfig cfg;
    if (!parseArgs(argc, argv, cfg)) return 0;

    gInput.vizMode = cfg.vizMode;
    gInput.showHud = cfg.showHud;
    gInput.zeroG = cfg.zeroG;
    gInput.autoNozzles = cfg.autoNozzles;

    bool headless = (cfg.benchmarkFrames > 0u) || cfg.captureMode;
    VulkanFluidEngine eng;
    eng.init(cfg, headless);

    Camera cam;
    if (cfg.benchmarkFrames > 0u) runBenchmark(eng, cam);
    if (cfg.captureMode) runCapture(eng);
    if (!headless) runInteractive(eng, cam);

    eng.shutdown();
    return 0;
}
