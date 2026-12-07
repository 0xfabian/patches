#define _GNU_SOURCE
#include "internal/types.h"
#include "internal/vulkan/device.h"
#include "internal/vulkan/image.h"
#include "replacement_vs.h"
#include "replacement_ps.h"

extern bool guest_window_vulkan_extensions(const char *const **, uint32_t *) __attribute__((weak));

extern bool guest_window_vulkan_surface(VkInstance, VkSurfaceKHR *, uint32_t *, uint32_t *)
    __attribute__((weak));

extern unsigned guest_window_geometry_debug_mode(void) __attribute__((weak));

extern bool guest_window_debug_hud_enabled(void) __attribute__((weak));

extern unsigned guest_window_geometry_axis_config(void) __attribute__((weak));

bool vulkan_check_result(VkResult r, const char *op)
{
    if (r != VK_SUCCESS) {
        log_err("[native] %s: VkResult=%d", op, (int)r);
        return false;
    }
    return true;
}

unsigned (*window_axis_config)(void);

bool (*window_debug_hud)(void);

bool debug_hud_initial = true;

unsigned (*window_debug_mode)(void);

unsigned geometry_debug_initial_mode;

static bool (*window_extensions)(const char *const **, uint32_t *);

bool (*window_surface)(VkInstance, VkSurfaceKHR *, uint32_t *, uint32_t *);

struct vulkan_device_context vulkan;

static bool init_failed;

static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;

struct vulkan_image_backing *dummy_texture;

static bool vulkan_create_replacement_layout(void)
{
    VkDescriptorSetLayoutBinding b[5] = {0};
    for (unsigned i = 0; i < 5; i++) {
        b[i].binding = i;
        b[i].descriptorCount = 1;
        b[i].descriptorType =
            i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].stageFlags = i < 3 ? VK_SHADER_STAGE_FRAGMENT_BIT
                                : VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo sl = {.sType =
                                              VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                          .bindingCount = 5,
                                          .pBindings = b};
    if (!VK(vkCreateDescriptorSetLayout(vulkan.device, &sl, NULL, &vulkan.replacement_set_layout)))
        return false;
    VkPushConstantRange pc = {.stageFlags =
                                  VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                              .offset = 0,
                              .size = 48};
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .setLayoutCount = 1,
                                     .pSetLayouts = &vulkan.replacement_set_layout,
                                     .pushConstantRangeCount = 1,
                                     .pPushConstantRanges = &pc};
    if (!VK(vkCreatePipelineLayout(vulkan.device, &pl, NULL, &vulkan.replacement_pipeline_layout)))
        return false;
    VkShaderModuleCreateInfo sm = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                   .codeSize = sizeof(replacement_vs),
                                   .pCode = replacement_vs};
    /* Refuse an old embedded vertex shader: the packed geometry ABI has a
     * magic constant that must appear as an OpConstant in the SPIR-V. */
    bool packed_shader_abi = false;
    for (size_t i = 5; i < sizeof(replacement_vs) / sizeof(replacement_vs[0]);) {
        uint32_t instruction = replacement_vs[i];
        unsigned words = instruction >> 16;
        if (!words || words > sizeof(replacement_vs) / sizeof(replacement_vs[0]) - i)
            break;
        if ((instruction & 0xffffu) == 43u && words == 4u &&
            replacement_vs[i + 3] == 0x52414745u)
            packed_shader_abi = true;
        i += words;
    }
    if (!packed_shader_abi) {
        log_err("[native] stale replacement vertex shader; rebuild replacement_vs.spv");
        return false;
    }
    if (!VK(vkCreateShaderModule(vulkan.device, &sm, NULL, &vulkan.replacement_vertex_module)))
        return false;
    sm.codeSize = sizeof(replacement_ps);
    sm.pCode = replacement_ps;
    if (!VK(vkCreateShaderModule(vulkan.device, &sm, NULL, &vulkan.replacement_fragment_module)))
        return false;
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                              .magFilter = VK_FILTER_LINEAR,
                              .minFilter = VK_FILTER_LINEAR,
                              .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .maxLod = VK_LOD_CLAMP_NONE};
    VkPipelineCacheCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    if (!VK(vkCreateSampler(vulkan.device, &si, NULL, &vulkan.linear_sampler)))
        return false;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    return VK(vkCreateSampler(vulkan.device, &si, NULL, &vulkan.nearest_sampler)) &&
           VK(vkCreatePipelineCache(vulkan.device, &pi, NULL, &vulkan.pipeline_cache));
}

bool vulkan_initialize(void)
{
    pthread_mutex_lock(&init_lock);
    if (vulkan.device || init_failed) {
        bool ok = vulkan.device && !init_failed;
        pthread_mutex_unlock(&init_lock);
        return ok;
    }
    window_debug_mode = guest_window_geometry_debug_mode;
    if (!window_debug_mode) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_geometry_debug_mode");
        memcpy(&window_debug_mode, &p, sizeof(p));
    }
    const char *debug_env = getenv("LOADER_D3D12_GEOMETRY_DEBUG");
    if (debug_env && debug_env[0] >= '1' && debug_env[0] <= '5' && !debug_env[1])
        geometry_debug_initial_mode = (unsigned)(debug_env[0] - '0');
    window_axis_config = guest_window_geometry_axis_config;
    if (!window_axis_config) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_geometry_axis_config");
        memcpy(&window_axis_config, &p, sizeof(p));
    }
    window_debug_hud = guest_window_debug_hud_enabled;
    if (!window_debug_hud) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_debug_hud_enabled");
        memcpy(&window_debug_hud, &p, sizeof(p));
    }
    const char *hud_env = getenv("LOADER_D3D12_HUD");
    debug_hud_initial = !(hud_env && strcmp(hud_env, "0") == 0);
    window_extensions = guest_window_vulkan_extensions;
    window_surface = guest_window_vulkan_surface;
    if (!window_extensions) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_vulkan_extensions");
        memcpy(&window_extensions, &p, sizeof(p));
    }
    if (!window_surface) {
        void *p = dlsym(RTLD_DEFAULT, "guest_window_vulkan_surface");
        memcpy(&window_surface, &p, sizeof(p));
    }
    const char *const *ext = NULL;
    uint32_t n = 0;
    if (!window_extensions || !window_extensions(&ext, &n))
        goto fail;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .pApplicationName = "loader",
                             .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                               .pApplicationInfo = &app,
                               .enabledExtensionCount = n,
                               .ppEnabledExtensionNames = ext};
    if (!VK(vkCreateInstance(&ci, NULL, &vulkan.instance)))
        goto fail;
    if (!VK(vkEnumeratePhysicalDevices(vulkan.instance, &n, NULL)) || !n)
        goto fail;
    VkPhysicalDevice *devices = calloc(n, sizeof(*devices));
    if (!devices)
        goto fail;
    if (!VK(vkEnumeratePhysicalDevices(vulkan.instance, &n, devices))) {
        free(devices);
        goto fail;
    }
    int best = -1;
    for (unsigned i = 0; i < n; i++) {
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(devices[i], &pr);
        if (pr.apiVersion < VK_API_VERSION_1_3)
            continue;
        VkPhysicalDeviceVulkan13Features f13 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                       .pNext = &f13};
        vkGetPhysicalDeviceFeatures2(devices[i], &f);
        if (!f13.dynamicRendering)
            continue;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qn, NULL);
        VkQueueFamilyProperties *qp = calloc(qn, sizeof(*qp));
        if (!qp)
            continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &qn, qp);
        for (unsigned j = 0; j < qn; j++)
            if ((qp[j].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                int score = pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
                if (score > best) {
                    best = score;
                    vulkan.physical_device = devices[i];
                    vulkan.graphics_family = j;
                    vulkan.physical_properties = pr;
                }
                break;
            }
        free(qp);
    }
    free(devices);
    if (!vulkan.physical_device)
        goto fail;
    vkGetPhysicalDeviceMemoryProperties(vulkan.physical_device, &vulkan.memory_properties);
    VkPhysicalDeviceFeatures supported;
    vkGetPhysicalDeviceFeatures(vulkan.physical_device, &supported);
    VkPhysicalDeviceFeatures features = {.textureCompressionBC = supported.textureCompressionBC,
                                         .robustBufferAccess = supported.robustBufferAccess};
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                  .queueFamilyIndex = vulkan.graphics_family,
                                  .queueCount = 1,
                                  .pQueuePriorities = &priority};
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .dynamicRendering = VK_TRUE};
    const char *de[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                             .pNext = &f13,
                             .queueCreateInfoCount = 1,
                             .pQueueCreateInfos = &qi,
                             .enabledExtensionCount = 1,
                             .ppEnabledExtensionNames = de,
                             .pEnabledFeatures = &features};
    if (!VK(vkCreateDevice(vulkan.physical_device, &dc, NULL, &vulkan.device)))
        goto fail;
    vkGetDeviceQueue(vulkan.device, vulkan.graphics_family, 0, &vulkan.graphics_queue);
    if (!vulkan_create_replacement_layout())
        goto fail;
    struct vulkan_image_desc dd = {.address = UINT64_MAX,
                                   .width = 1,
                                   .height = 1,
                                   .format = 28,
                                   .levels = 1,
                                   .layers = 1,
                                   .samples = 1};
    dummy_texture = image_backing_create(&dd);
    if (!dummy_texture)
        goto fail;
    log_info("[native] raw Vulkan device ready: %s (%s)",
             vulkan.physical_properties.deviceName,
             "WSI");
    pthread_mutex_unlock(&init_lock);
    return true;
fail:
    init_failed = true;
    log_err("[native] Vulkan initialization failed");
    pthread_mutex_unlock(&init_lock);
    return false;
}
