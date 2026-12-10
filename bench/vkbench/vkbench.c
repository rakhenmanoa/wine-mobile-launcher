// vkbench — micro-benchmarks Vulkan hors écran (Adreno / Turnip, mais portable)
//
// Mesure : fillrate (opaque et avec blending), débit de textures (échantillons bilinéaires),
//          triangles/s, draw calls/s (vitesse d'enregistrement CPU et d'exécution GPU).
//
// Sortie : lignes "mesure valeur" sur stdout, lignes "# ..." d'information.
// Durées mesurées avec les timestamps GPU (repli sur l'horloge murale si indisponibles).
//
// Utilise Vulkan 1.3 (rendu dynamique, sans swapchain ni fenêtre).

#define _POSIX_C_SOURCE 200809L
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "shaders_spv.h"

#define VK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "vkbench: %s:%d: %s a échoué (%d)\n", __FILE__, __LINE__, #x, (int)r_); exit(2); } } while (0)

#define FILL_LAYERS 64   // quads plein écran par passe (fillrate)
#define TEX_LAYERS  16   // quads plein écran par passe (textures), 8 échantillons chacun
#define TEX_SIZE    1024
#define TEX_SAMPLES 8

static VkInstance inst;
static VkPhysicalDevice pd;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkPhysicalDeviceMemoryProperties memprops;
static VkCommandPool cpool;
static VkCommandBuffer cb;
static VkFence fence;
static VkQueryPool qpool;

static VkImage img;
static VkImageView imgv;
static VkImage tex;
static VkImageView texv;
static VkSampler smp;
static VkDescriptorSetLayout dsl;
static VkDescriptorPool dpool;
static VkDescriptorSet dset;
static VkPipelineLayout playout;
static VkPipeline pipe_fill, pipe_blend, pipe_tex, pipe_tri, pipe_draw;

static uint32_t W = 1920, H = 1080, GRID = 1024;
static double ts_period = 0.0;      // ns par tick
static uint32_t ts_bits = 0;
static double budget = 1.0;         // secondes de mesure par test

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *v, int n)
{
    qsort(v, (size_t)n, sizeof(double), cmp_double);
    return (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// ----------------------------------------------------------------- mémoire
static uint32_t find_mem(uint32_t bits, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static VkDeviceMemory alloc_mem(VkMemoryRequirements r, VkMemoryPropertyFlags want)
{
    uint32_t t = find_mem(r.memoryTypeBits, want);
    if (t == UINT32_MAX) t = find_mem(r.memoryTypeBits, 0);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = r.size, .memoryTypeIndex = t };
    VkDeviceMemory m;
    VK(vkAllocateMemory(dev, &ai, NULL, &m));
    return m;
}

static VkShaderModule make_module(const uint32_t *code, size_t bytes)
{
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = bytes, .pCode = code };
    VkShaderModule m;
    VK(vkCreateShaderModule(dev, &ci, NULL, &m));
    return m;
}

static VkPipeline make_pipe(VkShaderModule vs, VkShaderModule fs, VkPrimitiveTopology topo, int blend)
{
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" } };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                  .topology = topo };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                             .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                  .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                  .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState ba = { .colorWriteMask = 0xF };
    if (blend) {
        ba.blendEnable = VK_TRUE;
        ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.colorBlendOp = VK_BLEND_OP_ADD;
        ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                            .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                         .colorAttachmentCount = 1, .pColorAttachmentFormats = &fmt };
    VkGraphicsPipelineCreateInfo gi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri,
                                        .stageCount = 2, .pStages = st, .pVertexInputState = &vi,
                                        .pInputAssemblyState = &ia, .pViewportState = &vp,
                                        .pRasterizationState = &rs, .pMultisampleState = &ms,
                                        .pColorBlendState = &cbs, .pDynamicState = &dy,
                                        .layout = playout, .renderPass = VK_NULL_HANDLE };
    VkPipeline p;
    VK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gi, NULL, &p));
    return p;
}

// -------------------------------------------------------------- initialisation
static void list_devices(VkInstance i)
{
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(i, &n, NULL);
    VkPhysicalDevice *d = calloc(n ? n : 1, sizeof(*d));
    vkEnumeratePhysicalDevices(i, &n, d);
    for (uint32_t k = 0; k < n; k++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d[k], &p);
        printf("%u: %s (api %u.%u.%u)\n", k, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
    }
    free(d);
}

static void init_vulkan(uint32_t devindex)
{
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "vkbench",
                              .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VK(vkCreateInstance(&ici, NULL, &inst));

    uint32_t n = 0;
    VK(vkEnumeratePhysicalDevices(inst, &n, NULL));
    if (devindex >= n) { fprintf(stderr, "vkbench: GPU %u introuvable (%u disponible(s))\n", devindex, n); exit(2); }
    VkPhysicalDevice *devs = calloc(n, sizeof(*devs));
    VK(vkEnumeratePhysicalDevices(inst, &n, devs));
    pd = devs[devindex];
    free(devs);

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    if (props.apiVersion < VK_API_VERSION_1_3) {
        fprintf(stderr, "vkbench: Vulkan 1.3 requis (le GPU \"%s\" annonce %u.%u)\n", props.deviceName,
                VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion));
        exit(2);
    }
    vkGetPhysicalDeviceMemoryProperties(pd, &memprops);
    ts_period = (double)props.limits.timestampPeriod;

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof(*qp));
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
    qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++)
        if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; ts_bits = qp[i].timestampValidBits; break; }
    free(qp);
    if (qfam == UINT32_MAX) { fprintf(stderr, "vkbench: pas de file graphique\n"); exit(2); }

    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                             .dynamicRendering = VK_TRUE };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                    .queueFamilyIndex = qfam, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13,
                               .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci };
    VK(vkCreateDevice(pd, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);

    VkPhysicalDeviceDriverProperties drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drv };
    vkGetPhysicalDeviceProperties2(pd, &p2);
    printf("# device %s\n# driver %s %s\n# timestamp_period_ns %.3f valid_bits %u\n# target %ux%u grid %u\n",
           props.deviceName, drv.driverName, drv.driverInfo, ts_period, ts_bits, W, H, GRID);

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = qfam };
    VK(vkCreateCommandPool(dev, &pci, NULL, &cpool));
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                        .commandBufferCount = 1 };
    VK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK(vkCreateFence(dev, &fci, NULL, &fence));
    VkQueryPoolCreateInfo qpci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                   .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 };
    VK(vkCreateQueryPool(dev, &qpci, NULL, &qpool));
}

static void submit_wait(void)
{
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    VK(vkResetFences(dev, 1, &fence));
    VK(vkQueueSubmit(queue, 1, &si, fence));
    VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
}

static void cmd_begin(int timestamps)
{
    VK(vkResetCommandBuffer(cb, 0));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VK(vkBeginCommandBuffer(cb, &bi));
    if (timestamps) {
        vkCmdResetQueryPool(cb, qpool, 0, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
    }
}

static void cmd_end(int timestamps)
{
    if (timestamps) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
    VK(vkEndCommandBuffer(cb));
}

static void init_resources(void)
{
    // Cible de rendu
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                              .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { W, H, 1 }, .mipLevels = 1,
                              .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VK(vkCreateImage(dev, &ici, NULL, &img));
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, img, &mr);
    VK(vkBindImageMemory(dev, img, alloc_mem(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0));
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
                                  .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                                  .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VK(vkCreateImageView(dev, &vci, NULL, &imgv));

    // Texture source, remplie de données pseudo-aléatoires (pas de compression triviale)
    VkImageCreateInfo tci = ici;
    tci.extent = (VkExtent3D){ TEX_SIZE, TEX_SIZE, 1 };
    tci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VK(vkCreateImage(dev, &tci, NULL, &tex));
    vkGetImageMemoryRequirements(dev, tex, &mr);
    VK(vkBindImageMemory(dev, tex, alloc_mem(mr, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0));
    vci.image = tex;
    VK(vkCreateImageView(dev, &vci, NULL, &texv));

    VkDeviceSize bytes = (VkDeviceSize)TEX_SIZE * TEX_SIZE * 4;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
                               .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
    VkBuffer stg;
    VK(vkCreateBuffer(dev, &bci, NULL, &stg));
    vkGetBufferMemoryRequirements(dev, stg, &mr);
    VkDeviceMemory stgm = alloc_mem(mr, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(dev, stg, stgm, 0));
    uint32_t *map;
    VK(vkMapMemory(dev, stgm, 0, VK_WHOLE_SIZE, 0, (void **)&map));
    uint32_t s = 2463534242u;
    for (size_t i = 0; i < bytes / 4; i++) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; map[i] = s; }
    vkUnmapMemory(dev, stgm);

    cmd_begin(0);
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = tex, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy cp = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                             .imageExtent = { TEX_SIZE, TEX_SIZE, 1 } };
    vkCmdCopyBufferToImage(cb, stg, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    cmd_end(0);
    submit_wait();
    vkDestroyBuffer(dev, stg, NULL);
    vkFreeMemory(dev, stgm, NULL);

    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                                .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT, .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT, .maxLod = 0.0f };
    VK(vkCreateSampler(dev, &sci, NULL, &smp));

    VkDescriptorSetLayoutBinding dlb = { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                         .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT };
    VkDescriptorSetLayoutCreateInfo dlci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                             .bindingCount = 1, .pBindings = &dlb };
    VK(vkCreateDescriptorSetLayout(dev, &dlci, NULL, &dsl));
    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                        .poolSizeCount = 1, .pPoolSizes = &dps };
    VK(vkCreateDescriptorPool(dev, &dpci, NULL, &dpool));
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                        .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VK(vkAllocateDescriptorSets(dev, &dai, &dset));
    VkDescriptorImageInfo dii = { smp, texv, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet wds = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset,
                                 .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                 .pImageInfo = &dii };
    vkUpdateDescriptorSets(dev, 1, &wds, 0, NULL);

    VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                        .setLayoutCount = 1, .pSetLayouts = &dsl,
                                        .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK(vkCreatePipelineLayout(dev, &plci, NULL, &playout));

    VkShaderModule fill_v = make_module(fill_vert, sizeof(fill_vert));
    VkShaderModule fill_f = make_module(fill_frag, sizeof(fill_frag));
    VkShaderModule tex_f = make_module(tex_frag, sizeof(tex_frag));
    VkShaderModule tri_v = make_module(tri_vert, sizeof(tri_vert));
    VkShaderModule draw_v = make_module(draw_vert, sizeof(draw_vert));
    pipe_fill = make_pipe(fill_v, fill_f, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, 0);
    pipe_blend = make_pipe(fill_v, fill_f, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, 1);
    pipe_tex = make_pipe(fill_v, tex_f, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, 0);
    pipe_tri = make_pipe(tri_v, fill_f, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0);
    pipe_draw = make_pipe(draw_v, fill_f, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 0);
}

// ------------------------------------------------------------- enregistrement
static void color_barrier(int first)
{
    // premier passage : UNDEFINED -> attachement ; ensuite : écriture -> écriture entre deux passes
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .srcAccessMask = first ? 0 : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT,
                               .oldLayout = first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCmdPipelineBarrier(cb, first ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}

static void begin_pass(VkPipeline p)
{
    VkRenderingAttachmentInfo att = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = imgv,
                                      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE };
    VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { W, H } },
                           .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &att };
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    VkViewport vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { W, H } };
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

static void push(uint32_t a)
{
    uint32_t pc[4] = { a, 0, 0, 0 };
    vkCmdPushConstants(cb, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
}

// n = nombre de passes (fill, blend, tex, tri) ou de draw calls (draw, drawpc)
static void rec_fill(uint32_t n)
{
    cmd_begin(1);
    for (uint32_t i = 0; i < n; i++) {
        color_barrier(i == 0);
        begin_pass(pipe_fill);
        push(0);
        vkCmdDraw(cb, 4, FILL_LAYERS, 0, 0);
        vkCmdEndRendering(cb);
    }
    cmd_end(1);
}

static void rec_blend(uint32_t n)
{
    cmd_begin(1);
    for (uint32_t i = 0; i < n; i++) {
        color_barrier(i == 0);
        begin_pass(pipe_blend);
        push(0);
        vkCmdDraw(cb, 4, FILL_LAYERS, 0, 0);
        vkCmdEndRendering(cb);
    }
    cmd_end(1);
}

static void rec_tex(uint32_t n)
{
    cmd_begin(1);
    for (uint32_t i = 0; i < n; i++) {
        color_barrier(i == 0);
        begin_pass(pipe_tex);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);
        push(0);
        vkCmdDraw(cb, 4, TEX_LAYERS, 0, 0);
        vkCmdEndRendering(cb);
    }
    cmd_end(1);
}

static void rec_tri(uint32_t n)
{
    cmd_begin(1);
    for (uint32_t i = 0; i < n; i++) {
        color_barrier(i == 0);
        begin_pass(pipe_tri);
        push(GRID);
        vkCmdDraw(cb, 6u * GRID * GRID, 1, 0, 0);
        vkCmdEndRendering(cb);
    }
    cmd_end(1);
}

static void rec_draw(uint32_t n)
{
    cmd_begin(1);
    color_barrier(1);
    begin_pass(pipe_draw);
    push(0x4040);
    for (uint32_t i = 0; i < n; i++) vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    cmd_end(1);
}

static void rec_drawpc(uint32_t n)
{
    cmd_begin(1);
    color_barrier(1);
    begin_pass(pipe_draw);
    for (uint32_t i = 0; i < n; i++) { push(i * 2654435761u); vkCmdDraw(cb, 3, 1, 0, 0); }
    vkCmdEndRendering(cb);
    cmd_end(1);
}

// ---------------------------------------------------------------------- mesure
typedef struct {
    const char *name;           // nom pour -T
    void (*rec)(uint32_t);
    double unit;                // unités de travail par n (pixels, échantillons, triangles ou draws)
    const char *metric;         // nom de la mesure GPU
    double scale;               // division pour l'unité affichée (1e9 = G, 1e6 = M)
    uint32_t max_n;
    int cpu;                    // 1 = mesurer aussi la vitesse d'enregistrement CPU
    const char *cpu_metric;
} Test;

// exécute une soumission ; renvoie la durée GPU en secondes, cpu_rec = durée d'enregistrement
static double run_once(void (*rec)(uint32_t), uint32_t n, double *cpu_rec)
{
    double t0 = now();
    rec(n);
    double t1 = now();
    if (cpu_rec) *cpu_rec = t1 - t0;
    double w0 = now();
    submit_wait();
    double w1 = now();
    if (ts_bits == 0) return w1 - w0;   // repli : horloge murale
    uint64_t ts[2] = { 0, 0 };
    VK(vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    uint64_t mask = (ts_bits >= 64) ? ~0ull : ((1ull << ts_bits) - 1);
    uint64_t d = (ts[1] - ts[0]) & mask;
    double g = (double)d * ts_period * 1e-9;
    return g > 0.0 ? g : (w1 - w0);
}

static void run_test(const Test *t)
{
    uint32_t n = 1;
    double cpu = 0.0, g = 0.0;
    run_once(t->rec, 1, NULL);                       // échauffement (compilation, caches)
    for (;;) {                                       // calibrage : ~50 ms par soumission
        g = run_once(t->rec, n, &cpu);
        if (g >= 0.02 || n >= t->max_n) break;
        double f = 0.05 / (g > 1e-6 ? g : 1e-6);
        if (f > 16.0) f = 16.0;
        if (f < 2.0) f = 2.0;
        uint64_t nn = (uint64_t)((double)n * f);
        n = nn > t->max_n ? t->max_n : (uint32_t)nn;
    }
    enum { MAXS = 64 };
    double rate[MAXS], crate[MAXS];
    int k = 0;
    double start = now();
    while (k < MAXS && (k < 3 || now() - start < budget)) {
        g = run_once(t->rec, n, &cpu);
        rate[k] = (double)n * t->unit / g / t->scale;
        crate[k] = cpu > 0.0 ? (double)n / cpu / 1e6 : 0.0;
        k++;
    }
    printf("%s %.4f\n", t->metric, median(rate, k));
    if (t->cpu) printf("%s %.4f\n", t->cpu_metric, median(crate, k));
    fflush(stdout);
}

// ------------------------------------------------- transferts CPU <-> GPU (xfer)
static void flag_str(VkMemoryPropertyFlags f, char *s)
{
    int k = 0;
    if (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)  s[k++] = 'D';
    if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)  s[k++] = 'V';
    if (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) s[k++] = 'C';
    if (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)   s[k++] = 'H';
    s[k] = 0;
}

// Débit médian (Go/s) d'un memcpy du CPU ; d ou s est de la mémoire mappée du GPU.
__attribute__((noinline))
static double copy_rate(void *d, const void *s, size_t n)
{
    double v[32];
    int k = 0;
    memcpy(d, s, n);                                  // première touche des pages
    __asm__ volatile("" ::: "memory");
    double t0 = now();
    while (k < 32 && (k < 3 || now() - t0 < budget * 0.5)) {
        double a = now();
        memcpy(d, s, n);
        __asm__ volatile("" ::: "memory");
        v[k++] = (double)n / (now() - a) / 1e9;
        if (now() - t0 > 3.0) break;                  // mémoire très lente : on s'arrête
    }
    return median(v, k);
}

static void bench_hostmem(void)
{
    const VkDeviceSize size = 32u << 20;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer b;
    VK(vkCreateBuffer(dev, &bci, NULL, &b));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, b, &r);
    char *ram = malloc(size);
    memset(ram, 0x5a, size);
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++) {
        VkMemoryPropertyFlags f = memprops.memoryTypes[i].propertyFlags;
        if (!(r.memoryTypeBits & (1u << i)) || !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                    .allocationSize = r.size, .memoryTypeIndex = i };
        VkDeviceMemory m;
        if (vkAllocateMemory(dev, &ai, NULL, &m) != VK_SUCCESS) continue;
        void *p = NULL;
        if (vkMapMemory(dev, m, 0, size, 0, &p) != VK_SUCCESS) { vkFreeMemory(dev, m, NULL); continue; }
        char fs[8];
        flag_str(f, fs);
        printf("hostmem_%s_t%u_cpu_write_GBps %.4f\n", fs, i, copy_rate(p, ram, size));
        printf("hostmem_%s_t%u_cpu_read_GBps %.4f\n", fs, i, copy_rate(ram, p, size));
        fflush(stdout);
        vkUnmapMemory(dev, m);
        vkFreeMemory(dev, m, NULL);
    }
    free(ram);
    vkDestroyBuffer(dev, b, NULL);
}

static void bench_submit(void)
{
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer c;
    VK(vkAllocateCommandBuffers(dev, &ai, &c));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT };
    VK(vkBeginCommandBuffer(c, &bi));
    VK(vkEndCommandBuffer(c));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c };
    enum { NW = 1000, NN = 5000 };
    double lat[32], thr[32];
    int k = 0;
    double t0 = now();
    while (k < 32 && (k < 3 || now() - t0 < budget)) {
        double a = now();
        for (int i = 0; i < NW; i++) {                // soumission + attente de fence à chaque fois
            VK(vkResetFences(dev, 1, &fence));
            VK(vkQueueSubmit(queue, 1, &si, fence));
            VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
        }
        lat[k] = (now() - a) / NW * 1e6;
        a = now();
        for (int i = 0; i < NN - 1; i++)              // soumissions à la chaîne, une seule attente
            VK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
        VK(vkResetFences(dev, 1, &fence));
        VK(vkQueueSubmit(queue, 1, &si, fence));
        VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
        thr[k] = (double)NN / (now() - a) / 1e3;
        k++;
    }
    printf("submit_roundtrip_us %.3f\n", median(lat, k));
    printf("submit_nowait_Ksub_s %.3f\n", median(thr, k));
    fflush(stdout);
    vkFreeCommandBuffers(dev, cpool, 1, &c);
}

// Envoi de nombreuses petites mises à jour (écriture CPU en mémoire visible + copie GPU), comme DXVK.
static void bench_upload(void)
{
    const VkDeviceSize total = 32u << 20;
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = total,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer stg, dl;
    VK(vkCreateBuffer(dev, &bci, NULL, &stg));
    VK(vkCreateBuffer(dev, &bci, NULL, &dl));
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev, stg, &r);
    VkDeviceMemory ms = alloc_mem(r, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkGetBufferMemoryRequirements(dev, dl, &r);
    VkDeviceMemory md = alloc_mem(r, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkBindBufferMemory(dev, stg, ms, 0));
    VK(vkBindBufferMemory(dev, dl, md, 0));
    char *p;
    VK(vkMapMemory(dev, ms, 0, total, 0, (void **)&p));
    static const uint32_t sizes[] = { 256, 4096, 65536, 1048576 };
    char *src = malloc(1u << 20);
    memset(src, 0x5a, 1u << 20);
    VkBufferCopy *reg = malloc(sizeof(VkBufferCopy) * 512);
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        uint32_t S = sizes[si], B = (uint32_t)(total / S);
        if (B > 512) B = 512;
        for (uint32_t i = 0; i < B; i++) reg[i] = (VkBufferCopy){ (VkDeviceSize)i * S, (VkDeviceSize)i * S, S };
        double v[32], w[32];
        int k = 0;
        double t0 = now();
        while (k < 32 && (k < 3 || now() - t0 < budget)) {
            double a = now();
            for (uint32_t i = 0; i < B; i++) memcpy(p + (size_t)i * S, src, S);
            __asm__ volatile("" ::: "memory");
            double b = now();
            cmd_begin(0);
            vkCmdCopyBuffer(cb, stg, dl, B, reg);
            cmd_end(0);
            submit_wait();
            double c = now();
            w[k] = (double)B * S / (b - a) / 1e9;
            v[k] = (double)B * S / (c - a) / 1e9;
            k++;
        }
        printf("upload_%uB_cpu_write_GBps %.4f\n", S, median(w, k));
        printf("upload_%uB_total_GBps %.4f\n", S, median(v, k));
        fflush(stdout);
    }
    free(reg);
    free(src);
    vkUnmapMemory(dev, ms);
    vkDestroyBuffer(dev, stg, NULL);
    vkDestroyBuffer(dev, dl, NULL);
    vkFreeMemory(dev, ms, NULL);
    vkFreeMemory(dev, md, NULL);
}

static void run_xfer(void)
{
    bench_hostmem();
    bench_submit();
    bench_upload();
}

static void usage(const char *p)
{
    fprintf(stderr,
        "Usage : %s [options]\n"
        "  -d N        indice du GPU (défaut 0)\n"
        "  -s WxH      taille de la cible (défaut 1920x1080)\n"
        "  -g N        taille de la grille de triangles (défaut 1024 => 2 M triangles)\n"
        "  -t SEC      durée de mesure par test (défaut 1.0)\n"
        "  -T LISTE    tests : fill,blend,tex,tri,draw,drawpc (défaut tous), xfer (transferts CPU/GPU, à part)\n"
        "  -l          liste les GPU\n", p);
}

int main(int argc, char **argv)
{
    uint32_t devindex = 0;
    const char *tests = "fill,blend,tex,tri,draw,drawpc";
    int opt, list = 0;
    while ((opt = getopt(argc, argv, "d:s:g:t:T:lh")) != -1) {
        switch (opt) {
        case 'd': devindex = (uint32_t)atoi(optarg); break;
        case 's': if (sscanf(optarg, "%ux%u", &W, &H) != 2 || !W || !H) { usage(argv[0]); return 1; } break;
        case 'g': GRID = (uint32_t)atoi(optarg); if (!GRID) GRID = 1024; break;
        case 't': budget = atof(optarg); break;
        case 'T': tests = optarg; break;
        case 'l': list = 1; break;
        default: usage(argv[0]); return 1;
        }
    }
    if (list) {
        VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3 };
        VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
        VkInstance i;
        VK(vkCreateInstance(&ici, NULL, &i));
        list_devices(i);
        return 0;
    }

    init_vulkan(devindex);
    init_resources();

    const Test all[] = {
        { "fill",   rec_fill,   (double)W * H * FILL_LAYERS,             "fill_opaque_Gpix_s",      1e9, 4096, 0, NULL },
        { "blend",  rec_blend,  (double)W * H * FILL_LAYERS,             "fill_blend_Gpix_s",       1e9, 4096, 0, NULL },
        { "tex",    rec_tex,    (double)W * H * TEX_LAYERS * TEX_SAMPLES, "texture_bilinear_Gtex_s", 1e9, 4096, 0, NULL },
        { "tri",    rec_tri,    2.0 * GRID * GRID,                       "triangles_Mtri_s",        1e6, 4096, 0, NULL },
        { "draw",   rec_draw,   1.0,                                     "drawcalls_gpu_Mdraw_s",   1e6, 1000000, 1, "drawcalls_cpu_Mdraw_s" },
        { "drawpc", rec_drawpc, 1.0,                                     "drawcalls_pushconst_gpu_Mdraw_s", 1e6, 1000000, 1,
          "drawcalls_pushconst_cpu_Mdraw_s" },
    };
    char *list_copy = strdup(tests);
    for (char *tok = strtok(list_copy, ","); tok; tok = strtok(NULL, ",")) {
        int found = 0;
        if (!strcmp(tok, "xfer")) { run_xfer(); continue; }
        for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++)
            if (!strcmp(tok, all[i].name)) { run_test(&all[i]); found = 1; }
        if (!found) fprintf(stderr, "vkbench: test inconnu \"%s\"\n", tok);
    }
    free(list_copy);

    vkDeviceWaitIdle(dev);
    return 0;
}
