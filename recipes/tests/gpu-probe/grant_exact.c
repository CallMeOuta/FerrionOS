#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <vulkan/vulkan.h>
#include <assert.h>
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "exact-spv.h"

#define EGL_PLATFORM_REDOX_EXT 0x31D9
#define GRANT_WIDTH 256
#define GRANT_HEIGHT 256
#define GRANT_FENCE_TIMEOUT_NS UINT64_C(30000000000)
#define GRANT_MAX_VK_DEVICES 32u
#define GRANT_MAX_QUEUE_FAMILIES 32u
#define GRANT_MAX_MEM_TYPES 32u

enum grant_vk_phase {
    GRANT_VK_INIT,
    GRANT_VK_DEVICE,
    GRANT_VK_SUBMITTED,
    GRANT_VK_FENCE_TIMED_OUT,
    GRANT_VK_DONE,
};

#define GRANT_VK_CHECK(call) do { \
    VkResult grant_status = (call); \
    if (grant_status != VK_SUCCESS) { \
        fprintf(stderr, "GPU_ERROR %s: %d\n", #call, grant_status); \
        goto cleanup; \
    } \
} while (0)

int compare_pixels(const char *api, const unsigned char *pixels);

static const int grant_corners[3][2] = {{258, 258}, {1794, 390}, {774, 1764}};
static const unsigned char grant_bg[4] = {15, 14, 12, 255};
static const unsigned char grant_fg[4] = {255, 153, 51, 255};

static int grant_contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle)
        return 0;
    for (const char *h = haystack; *h; ++h) {
        const char *a = h;
        const char *b = needle;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
            ++a;
            ++b;
        }
        if (!*b)
            return 1;
    }
    return 0;
}

static uint32_t grant_memory_type(VkPhysicalDevice gpu, uint32_t allowed, VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(gpu, &properties);
    uint32_t limit = properties.memoryTypeCount;
    if (limit > GRANT_MAX_MEM_TYPES)
        limit = GRANT_MAX_MEM_TYPES;
    for (uint32_t i = 0; i < limit; ++i) {
        if ((allowed & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags)
            return i;
    }
    return UINT32_MAX;
}

static int grant_vulkan_exact(void)
{
    int result = 1;
    enum grant_vk_phase phase = GRANT_VK_INIT;
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkShaderModule vertex = VK_NULL_HANDLE;
    VkShaderModule fragment = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *pixels = NULL;

    const VkApplicationInfo application = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "FerrionOS GPU grant probe",
        .apiVersion = VK_API_VERSION_1_2,
    };
    const VkInstanceCreateInfo instance_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &application,
    };
    GRANT_VK_CHECK(vkCreateInstance(&instance_info, NULL, &instance));

    uint32_t count = 0;
    GRANT_VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    if (count == 0) {
        fputs("GPU_ERROR no Vulkan physical devices\n", stderr);
        goto cleanup;
    }
    if (count > GRANT_MAX_VK_DEVICES)
        count = GRANT_MAX_VK_DEVICES;
    VkPhysicalDevice devices[GRANT_MAX_VK_DEVICES];
    GRANT_VK_CHECK(vkEnumeratePhysicalDevices(instance, &count, devices));
    assert(count > 0 && count <= GRANT_MAX_VK_DEVICES);

    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    VkPhysicalDeviceType chosen_type = VK_PHYSICAL_DEVICE_TYPE_OTHER;
    VkDriverId chosen_driver_id = (VkDriverId)0;
    uint32_t venus_devices = 0;
    uint32_t cpu_devices = 0;
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceDriverProperties driver = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
        };
        VkPhysicalDeviceProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &driver,
        };
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        if (driver.driverID == VK_DRIVER_ID_MESA_VENUS)
            ++venus_devices;
        if (props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
            ++cpu_devices;
        if (chosen == VK_NULL_HANDLE ||
            (chosen_type == VK_PHYSICAL_DEVICE_TYPE_CPU &&
             props.properties.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU)) {
            chosen = devices[i];
            chosen_type = props.properties.deviceType;
            chosen_driver_id = driver.driverID;
        }
    }
    assert(chosen != VK_NULL_HANDLE);

    const char *kind = chosen_type == VK_PHYSICAL_DEVICE_TYPE_CPU ? "cpu" : "gpu";
    const char *driver_label = "other";
    if (chosen_driver_id == VK_DRIVER_ID_MESA_VENUS)
        driver_label = "venus";
    else if (chosen_driver_id == VK_DRIVER_ID_MESA_LLVMPIPE)
        driver_label = "lavapipe";
    printf("GPU_GRANT_VK kind=%s driver=%s devices=%u venus_devices=%u cpu_devices=%u\n",
           kind, driver_label, count, venus_devices, cpu_devices);
    fflush(stdout);

    uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &family_count, NULL);
    if (family_count == 0) {
        fputs("GPU_ERROR no Vulkan queue families\n", stderr);
        goto cleanup;
    }
    if (family_count > GRANT_MAX_QUEUE_FAMILIES)
        family_count = GRANT_MAX_QUEUE_FAMILIES;
    VkQueueFamilyProperties families[GRANT_MAX_QUEUE_FAMILIES];
    vkGetPhysicalDeviceQueueFamilyProperties(chosen, &family_count, families);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < family_count; ++i) {
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            family = i;
            break;
        }
    }
    if (family == UINT32_MAX) {
        fputs("GPU_ERROR no graphics queue family\n", stderr);
        goto cleanup;
    }

    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_info,
    };
    GRANT_VK_CHECK(vkCreateDevice(chosen, &device_info, NULL, &device));
    phase = GRANT_VK_DEVICE;

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkImageCreateInfo image_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {GRANT_WIDTH, GRANT_HEIGHT, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
    };
    GRANT_VK_CHECK(vkCreateImage(device, &image_info, NULL, &image));
    VkMemoryRequirements requirements;
    vkGetImageMemoryRequirements(device, image, &requirements);
    VkMemoryAllocateInfo allocation = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = requirements.size,
        .memoryTypeIndex = grant_memory_type(chosen, requirements.memoryTypeBits, 0),
    };
    if (allocation.memoryTypeIndex == UINT32_MAX) {
        fputs("GPU_ERROR no Vulkan image memory type\n", stderr);
        goto cleanup;
    }
    GRANT_VK_CHECK(vkAllocateMemory(device, &allocation, NULL, &image_memory));
    GRANT_VK_CHECK(vkBindImageMemory(device, image, image_memory, 0));

    VkImageViewCreateInfo view_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = image_info.format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    GRANT_VK_CHECK(vkCreateImageView(device, &view_info, NULL, &view));

    VkBufferCreateInfo buffer_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = GRANT_WIDTH * GRANT_HEIGHT * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    GRANT_VK_CHECK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = grant_memory_type(
        chosen,
        requirements.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (allocation.memoryTypeIndex == UINT32_MAX) {
        fputs("GPU_ERROR no Vulkan host-visible memory type\n", stderr);
        goto cleanup;
    }
    GRANT_VK_CHECK(vkAllocateMemory(device, &allocation, NULL, &buffer_memory));
    GRANT_VK_CHECK(vkBindBufferMemory(device, buffer, buffer_memory, 0));

    VkAttachmentDescription attachment = {
        .format = image_info.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference reference = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &reference,
    };
    VkSubpassDependency dependency = {
        .srcSubpass = 0,
        .dstSubpass = VK_SUBPASS_EXTERNAL,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
    };
    VkRenderPassCreateInfo pass_info = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &attachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 1,
        .pDependencies = &dependency,
    };
    GRANT_VK_CHECK(vkCreateRenderPass(device, &pass_info, NULL, &render_pass));

    VkFramebufferCreateInfo framebuffer_info = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = render_pass,
        .attachmentCount = 1,
        .pAttachments = &view,
        .width = GRANT_WIDTH,
        .height = GRANT_HEIGHT,
        .layers = 1,
    };
    GRANT_VK_CHECK(vkCreateFramebuffer(device, &framebuffer_info, NULL, &framebuffer));

    VkShaderModuleCreateInfo shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(vertex_spv),
        .pCode = vertex_spv,
    };
    GRANT_VK_CHECK(vkCreateShaderModule(device, &shader_info, NULL, &vertex));
    shader_info.codeSize = sizeof(fragment_spv);
    shader_info.pCode = fragment_spv;
    GRANT_VK_CHECK(vkCreateShaderModule(device, &shader_info, NULL, &fragment));

    VkPipelineShaderStageCreateInfo shaders[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertex,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragment,
            .pName = "main",
        },
    };
    VkPipelineVertexInputStateCreateInfo vertices = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo assembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkViewport viewport = {0, 0, GRANT_WIDTH, GRANT_HEIGHT, 0, 1};
    VkRect2D scissor = {{0, 0}, {GRANT_WIDTH, GRANT_HEIGHT}};
    VkPipelineViewportStateCreateInfo viewport_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .pViewports = &viewport,
        .scissorCount = 1,
        .pScissors = &scissor,
    };
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo multisample = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState blend = {.colorWriteMask = 15};
    VkPipelineColorBlendStateCreateInfo blend_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blend,
    };
    VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    };
    GRANT_VK_CHECK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));

    VkGraphicsPipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = shaders,
        .pVertexInputState = &vertices,
        .pInputAssemblyState = &assembly,
        .pViewportState = &viewport_info,
        .pRasterizationState = &raster,
        .pMultisampleState = &multisample,
        .pColorBlendState = &blend_info,
        .layout = layout,
        .renderPass = render_pass,
    };
    GRANT_VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family,
    };
    GRANT_VK_CHECK(vkCreateCommandPool(device, &pool_info, NULL, &pool));

    VkCommandBufferAllocateInfo command_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer command = VK_NULL_HANDLE;
    GRANT_VK_CHECK(vkAllocateCommandBuffers(device, &command_info, &command));

    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    GRANT_VK_CHECK(vkBeginCommandBuffer(command, &begin));
    VkClearValue clear = {.color = {.float32 = {15.0f / 255, 14.0f / 255, 12.0f / 255, 1.0f}}};
    VkRenderPassBeginInfo pass_begin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = render_pass,
        .framebuffer = framebuffer,
        .renderArea = scissor,
        .clearValueCount = 1,
        .pClearValues = &clear,
    };
    vkCmdBeginRenderPass(command, &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdDraw(command, 3, 1, 0, 0);
    vkCmdEndRenderPass(command);

    VkBufferImageCopy copy = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {GRANT_WIDTH, GRANT_HEIGHT, 1},
    };
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    VkMemoryBarrier host_barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         1, &host_barrier, 0, NULL, 0, NULL);
    GRANT_VK_CHECK(vkEndCommandBuffer(command));

    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    GRANT_VK_CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &command,
    };
    GRANT_VK_CHECK(vkQueueSubmit(queue, 1, &submit, fence));
    phase = GRANT_VK_SUBMITTED;

    VkResult wait_status = vkWaitForFences(device, 1, &fence, VK_TRUE, GRANT_FENCE_TIMEOUT_NS);
    if (wait_status == VK_TIMEOUT) {
        fprintf(stderr, "GPU_ERROR vkWaitForFences: %d\n", wait_status);
        phase = GRANT_VK_FENCE_TIMED_OUT;
        goto cleanup;
    }
    if (wait_status != VK_SUCCESS) {
        fprintf(stderr, "GPU_ERROR vkWaitForFences: %d\n", wait_status);
        goto cleanup;
    }
    phase = GRANT_VK_DONE;

    GRANT_VK_CHECK(vkMapMemory(device, buffer_memory, 0, GRANT_WIDTH * GRANT_HEIGHT * 4, 0, &pixels));
    result = compare_pixels("grant-vk", pixels);

cleanup:
    switch (phase) {
    case GRANT_VK_FENCE_TIMED_OUT:
        break;
    case GRANT_VK_DEVICE:
    case GRANT_VK_SUBMITTED:
    case GRANT_VK_DONE:
        vkDeviceWaitIdle(device);
        if (pixels)
            vkUnmapMemory(device, buffer_memory);
        vkDestroyFence(device, fence, NULL);
        vkDestroyCommandPool(device, pool, NULL);
        vkDestroyPipeline(device, pipeline, NULL);
        vkDestroyPipelineLayout(device, layout, NULL);
        vkDestroyShaderModule(device, vertex, NULL);
        vkDestroyShaderModule(device, fragment, NULL);
        vkDestroyFramebuffer(device, framebuffer, NULL);
        vkDestroyRenderPass(device, render_pass, NULL);
        vkDestroyImageView(device, view, NULL);
        vkDestroyImage(device, image, NULL);
        vkFreeMemory(device, image_memory, NULL);
        vkDestroyBuffer(device, buffer, NULL);
        vkFreeMemory(device, buffer_memory, NULL);
        vkDestroyDevice(device, NULL);
        if (instance)
            vkDestroyInstance(instance, NULL);
        break;
    case GRANT_VK_INIT:
        if (instance)
            vkDestroyInstance(instance, NULL);
        break;
    }
    return result;
}

static GLuint grant_compile_shader(GLenum type, const char *source)
{
    GLuint id = glCreateShader(type);
    GLint compiled = 0;
    glShaderSource(id, 1, &source, NULL);
    glCompileShader(id);
    glGetShaderiv(id, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char log[1024];
        glGetShaderInfoLog(id, sizeof(log), NULL, log);
        fprintf(stderr, "GPU_ERROR shader: %s\n", log);
        glDeleteShader(id);
        return 0;
    }
    return id;
}

static int grant_egl_exact(void)
{
    int result = 1;
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_REDOX_EXT, EGL_DEFAULT_DISPLAY, NULL);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL)) {
        fprintf(stderr, "GPU_ERROR EGL initialize: %#x\n", eglGetError());
        return 1;
    }
    const EGLint attributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE};
    EGLConfig config = NULL;
    EGLint count = 0;
    if (!eglBindAPI(EGL_OPENGL_API) || !eglChooseConfig(display, attributes, &config, 1, &count) || count != 1) {
        fprintf(stderr, "GPU_ERROR EGL OpenGL config: %#x\n", eglGetError());
        eglTerminate(display);
        return 1;
    }
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, NULL);
    if (context == EGL_NO_CONTEXT || !eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
        fprintf(stderr, "GPU_ERROR EGL context: %#x\n", eglGetError());
        if (context != EGL_NO_CONTEXT)
            eglDestroyContext(display, context);
        eglTerminate(display);
        return 1;
    }

    const char *renderer = (const char *)glGetString(GL_RENDERER);
    if (!renderer || !renderer[0]) {
        fputs("GPU_ERROR missing GL renderer\n", stderr);
        goto cleanup;
    }
    int has_zink = grant_contains_ci(renderer, "zink");
    int has_venus = grant_contains_ci(renderer, "venus");
    int has_llvmpipe = grant_contains_ci(renderer, "llvmpipe");
    const char *kind = "other";
    const char *driver_label = "other";
    if (has_zink && has_venus && !has_llvmpipe) {
        kind = "gpu";
        driver_label = "zink+venus";
    } else if (has_llvmpipe && !has_zink) {
        kind = "cpu";
        driver_label = "llvmpipe";
    } else if (has_zink && has_llvmpipe) {
        kind = "cpu";
        driver_label = "zink+llvmpipe";
    }
    printf("GPU_GRANT_GL kind=%s driver=%s\n", kind, driver_label);
    fflush(stdout);

    GLuint texture = 0;
    GLuint framebuffer = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GRANT_WIDTH, GRANT_HEIGHT, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fputs("GPU_ERROR incomplete framebuffer\n", stderr);
        goto cleanup;
    }

    GLuint vertex = grant_compile_shader(
        GL_VERTEX_SHADER,
        "#version 120\nattribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }");
    GLuint fragment = grant_compile_shader(
        GL_FRAGMENT_SHADER,
        "#version 120\nuniform vec4 color; void main() { gl_FragColor = color; }");
    if (!vertex || !fragment)
        goto cleanup;

    GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 0, "p");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
        fputs("GPU_ERROR shader link failed\n", stderr);
        goto cleanup;
    }
    glUseProgram(program);

    GLfloat positions[6];
    for (int i = 0; i < 3; ++i) {
        positions[2 * i] = grant_corners[i][0] / 8.0f / (GRANT_WIDTH / 2.0f) - 1.0f;
        positions[2 * i + 1] = grant_corners[i][1] / 8.0f / (GRANT_HEIGHT / 2.0f) - 1.0f;
    }
    glViewport(0, 0, GRANT_WIDTH, GRANT_HEIGHT);
    glDisable(GL_DITHER);
    glClearColor(grant_bg[0] / 255.0f, grant_bg[1] / 255.0f, grant_bg[2] / 255.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUniform4f(glGetUniformLocation(program, "color"),
                grant_fg[0] / 255.0f, grant_fg[1] / 255.0f, grant_fg[2] / 255.0f, 1.0f);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, positions);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    static unsigned char pixels[GRANT_WIDTH * GRANT_HEIGHT * 4];
    glReadPixels(0, 0, GRANT_WIDTH, GRANT_HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (glGetError() != GL_NO_ERROR) {
        fputs("GPU_ERROR OpenGL draw or readback failed\n", stderr);
        goto cleanup;
    }
    result = compare_pixels("grant-gl", pixels);

cleanup:
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
    eglTerminate(display);
    return result;
}

int grant_exact(void)
{
    int vk = grant_vulkan_exact();
    int gl = grant_egl_exact();
    if (!vk && !gl)
        puts("GPU_GRANT_EXACT_OK");
    return vk || gl;
}
