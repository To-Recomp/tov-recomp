// Vulkan renderer for the Xenos command stream. Render targets live in host images keyed by their EDRAM base (no EDRAM
// emulation): draws render into them, a resolve copies the covered rectangle into a host image registered under the
// destination memory address, and textures fetched from that address sample the host image. Swap presents the resolved
// front buffer. State mapping follows Xenia's draw_util / pipeline cache (BSD 3-clause). GPL v3, see ../../LICENSE.
#include "index_copy.h"
#include "renderer.h"
#include "menu.h"
#include "settings.h"
#include "input.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <filesystem>
#include "host.h"
#include <unistd.h>
#include <sys/stat.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <bit>
#include <array>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstring>
#include <fstream>
#include <cstdarg>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "gpu_state.h"
#include "gpu_texture.h"
#include "guest.h"

extern char** environ;

namespace tov::gpu::renderer {
namespace {

using namespace xe::gpu;

constexpr uint32_t kFramesInFlight = 2;
constexpr VkDeviceSize kRingSize = 96ull << 20;
constexpr uint32_t kMaxSets = 4096;

#define VK_CHECK(x)                                                                           \
    do {                                                                                      \
        VkResult _r = (x);                                                                    \
        if (_r != VK_SUCCESS) {                                                               \
            fprintf(stderr, "[tov] Vulkan error %d at %s:%d (%s)\n", int(_r), __FILE__, __LINE__, #x); \
            _exit(6);                                                                         \
        }                                                                                     \
    } while (0)

struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, layers = 1;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    bool written = false;  // render targets: drawn or cleared since creation
    bool valid() const { return image != VK_NULL_HANDLE; }
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0;
};

struct Frame {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE, rendered = VK_NULL_HANDLE;
    Buffer ring;
    VkDeviceSize ring_offset = 0;
    VkDescriptorPool sampler_pool = VK_NULL_HANDLE;
    VkDescriptorSet set0 = VK_NULL_HANDLE;
    std::vector<Image> retired;
    bool submitted = false;
};

struct Texture {
    Image image;
    uint64_t hash = 0;
    uint64_t checked_frame = ~0ull;
    uint32_t fingerprint = 0;
};

// The fetch constant fields that decide a texture's content and view. A plain array: it is looked up for every
// texture of every draw.
using TextureKey = std::array<uint32_t, 13>;
struct TextureKeyHash {
    size_t operator()(const TextureKey& k) const {
        return std::hash<std::string_view>{}({reinterpret_cast<const char*>(k.data()), sizeof(k)});
    }
};

struct PipelineKey {
    uint64_t vs, ps;
    uint32_t topology, cull, front_cw, rect_list, restart;
    uint32_t depth_test, depth_write, depth_func, stencil_enable, stencil_front[4], stencil_back[4];
    uint32_t color_formats[4], depth_format;
    uint32_t blend[4][8];
    uint32_t write_mask[4];
};

struct RtKey {
    uint32_t base, pitch, format, msaa;
    bool operator<(const RtKey& o) const { return std::tie(base, pitch, format, msaa) < std::tie(o.base, o.pitch, o.format, o.msaa); }
};

// MSAA surfaces are kept as images of their *samples* (2x: twice the rows, 4x: twice the rows and columns). That is also how
// the EDRAM stores them, so a draw at 4x with pitch 640 and a resolve at 1x with pitch 1280 meet in the same image, as the game expects.
struct SampleScale { uint32_t x, y; };
inline SampleScale MsaaScale(uint32_t msaa) { return {msaa == 2 ? 2u : 1u, msaa >= 1 ? 2u : 1u}; }
inline RtKey MakeKey(uint32_t base, uint32_t pitch_px, uint32_t format, uint32_t msaa) { return {base, pitch_px * MsaaScale(msaa).x, format, 0}; }

// Debug switches that are looked at for every draw: getenv is not free, least of all on Windows.
bool Tracing() {
    static const bool on = getenv("TOV_GPU_TRACE") != nullptr;
    return on;
}
const char* DumpTextureDir() {
    static const char* dir = getenv("TOV_GPU_DUMP_TEX");
    return dir;
}
// ---- state ----------------------------------------------------------------------------------------------------------
SDL_Window* g_window = nullptr;
VkInstance g_instance = VK_NULL_HANDLE;
VkSurfaceKHR g_surface = VK_NULL_HANDLE;
VkPhysicalDevice g_gpu = VK_NULL_HANDLE;
VkPhysicalDeviceMemoryProperties g_mem_props;
VkPhysicalDeviceProperties g_props;
VkDevice g_dev = VK_NULL_HANDLE;
VkQueue g_queue = VK_NULL_HANDLE;
uint32_t g_family = 0;
VkSwapchainKHR g_swapchain = VK_NULL_HANDLE;
std::vector<VkImage> g_sc_images;
std::vector<VkImageView> g_sc_views;  // for the in-game menu
bool g_sc_vsync = true;               // what the swapchain was made with
VkFormat g_sc_format = VK_FORMAT_B8G8R8A8_UNORM;
VkExtent2D g_sc_extent{1280, 720};
VkCommandPool g_pool = VK_NULL_HANDLE;
Frame g_frames[kFramesInFlight];
uint32_t g_frame = 0;
uint64_t g_frame_counter = 0;
// Frame traced by TOV_GPU_TRACE=<frame> (default 150); TOV_GPU_TRACE_REQUEST=<file> moves it to the frame after the file is created.
uint64_t g_trace_override = 0;
uint64_t TraceFrame() {
    static const uint64_t f = [] { const char* e = getenv("TOV_GPU_TRACE"); return e && atoi(e) > 0 ? uint64_t(atoi(e)) : uint64_t(150); }();
    return g_trace_override ? g_trace_override : f;
}
bool g_frame_open = false;
VkDescriptorSetLayout g_set0_layout = VK_NULL_HANDLE, g_set1_layout = VK_NULL_HANDLE;
VkPipelineLayout g_pipeline_layout = VK_NULL_HANDLE;
VkDescriptorPool g_set0_pool = VK_NULL_HANDLE;
VkFormat g_depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
VkShaderModule g_rect_gs = VK_NULL_HANDLE;
bool g_ready = false;
bool g_init_failed = false;

std::unordered_map<uint64_t, VkShaderModule> g_vs_modules, g_ps_modules;
std::unordered_map<std::string, VkPipeline> g_pipelines;
std::map<RtKey, Image> g_color_rts, g_depth_rts;
std::map<uint32_t, RtKey> g_edram_owner;  // EDRAM tile base -> layout of the last draw or clear there
std::map<uint32_t, Image> g_resolved;      // by destination physical base address
uint32_t g_last_resolved = 0;
std::unordered_map<TextureKey, Texture, TextureKeyHash> g_textures;
std::unordered_map<uint64_t, VkSampler> g_samplers;
Image g_dummy_2d, g_dummy_3d, g_dummy_array;
VkSampler g_dummy_sampler = VK_NULL_HANDLE;

// Rendering state.
bool g_rendering = false;
RtKey g_cur_color_key[4]{};
Image* g_cur_color[4] = {};
Image* g_cur_depth = nullptr;
uint32_t g_cur_w = 0, g_cur_h = 0;

uint32_t MemType(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_mem_props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (g_mem_props.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

Buffer CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host) {
    Buffer b;
    b.size = size;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    VK_CHECK(vkCreateBuffer(g_dev, &ci, nullptr, &b.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_dev, b.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemType(req.memoryTypeBits, host ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)
                                                           : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(g_dev, &ai, nullptr, &b.memory));
    VK_CHECK(vkBindBufferMemory(g_dev, b.buffer, b.memory, 0));
    if (host) VK_CHECK(vkMapMemory(g_dev, b.memory, 0, size, 0, reinterpret_cast<void**>(&b.map)));
    return b;
}

Image CreateImage(VkFormat format, uint32_t w, uint32_t h, uint32_t depth_or_layers, VkImageUsageFlags usage, bool volume, VkImageViewType view_type,
                  VkImageAspectFlags aspect, VkComponentMapping swizzle = {},
                  uint32_t mip_levels = 1) {
    Image img;
    img.format = format;
    img.width = w;
    img.height = h;
    img.layers = depth_or_layers;
    img.aspect = aspect;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = {w, h, volume ? depth_or_layers : 1};
    ci.mipLevels = mip_levels;
    ci.arrayLayers = volume ? 1 : depth_or_layers;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vkCreateImage(g_dev, &ci, nullptr, &img.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(g_dev, img.image, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = MemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK_CHECK(vkAllocateMemory(g_dev, &ai, nullptr, &img.memory));
    VK_CHECK(vkBindImageMemory(g_dev, img.image, img.memory, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img.image;
    vi.viewType = view_type;
    vi.format = format;
    vi.components = swizzle;
    vi.subresourceRange = {aspect, 0, mip_levels, 0, volume ? 1u : depth_or_layers};
    VK_CHECK(vkCreateImageView(g_dev, &vi, nullptr, &img.view));
    return img;
}

void DestroyImage(Image& i) {
    if (i.view) vkDestroyImageView(g_dev, i.view, nullptr);
    if (i.image) vkDestroyImage(g_dev, i.image, nullptr);
    if (i.memory) vkFreeMemory(g_dev, i.memory, nullptr);
    i = Image{};
}

// ---- command recording -----------------------------------------------------------------------------------------------
VkCommandBuffer Cmd() { return g_frames[g_frame].cmd; }

void Barrier(Image& img, VkImageLayout to) {
    if (img.layout == to) return;
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = img.layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img.image;
    b.subresourceRange = {img.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(Cmd(), &d);
    img.layout = to;
}

void EndRendering() {
    if (!g_rendering) return;
    vkCmdEndRendering(Cmd());
    g_rendering = false;
}

// Ranges already uploaded to the frame ring, keyed by dword address, then size and endian mode (so ordered by address).
// An entry lives until a new frame or a coherency request over its bytes (InvalidateVertexUploads).
struct VertexUpload {
    VkDeviceSize offset;
    uint64_t source_hash;  // of the guest bytes, only with TOV_GPU_VERIFY_VERTICES
};
std::map<uint64_t, VertexUpload> g_vertex_uploads;
uint32_t g_largest_vertex_upload = 0;  // bytes; bounds how far below a range an overlapping entry can start

// TOV_GPU_VERIFY_VERTICES=1: every reuse compares the guest bytes with those that were copied; a stale reuse means vertex
// memory changed without a coherency request over it.
const bool g_verify_vertices = getenv("TOV_GPU_VERIFY_VERTICES") != nullptr;
uint64_t g_vertex_reuses = 0, g_stale_vertex_reuses = 0;
uint64_t HashWords(const uint32_t* p, size_t words) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < words; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// TOV_GPU_STATS=1: every 5 s, frames per second and, per frame, the draws, the vertex data copied and the time the
// command processor spends in draws (of which textures and vertex copies) and in swaps.
struct Stats {
    using Clock = std::chrono::steady_clock;
    const bool on = getenv("TOV_GPU_STATS") != nullptr;
    Clock::time_point since = Clock::now();
    uint64_t frames = 0, draws = 0, vertex_bytes = 0;
    Clock::duration draw{}, textures{}, vertices{}, swap{}, resolve{}, gpu_wait{};
    void EndFrame() {
        static uint64_t checked_frames = 0;
        if (g_verify_vertices && ++checked_frames % 600 == 0)
            fprintf(stderr, "[tov] vertex reuse check: %llu reuses, %llu stale\n", (unsigned long long)g_vertex_reuses, (unsigned long long)g_stale_vertex_reuses);
        if (!on) return;
        ++frames;
        const double s = std::chrono::duration<double>(Clock::now() - since).count();
        if (s < 5.0) return;
        const auto ms = [this](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count() / double(frames); };
        fprintf(stderr, "[tov] gpu stats: %.1f fps, per frame %llu draws, %.1f MB vertices, draw %.1f ms (textures %.1f, vertices %.1f), resolve %.1f ms, swap %.1f ms, waiting for the GPU %.1f ms\n",
                frames / s, (unsigned long long)(draws / frames), vertex_bytes / 1048576.0 / double(frames), ms(draw), ms(textures), ms(vertices), ms(resolve), ms(swap), ms(gpu_wait));
        since = Clock::now();
        frames = draws = vertex_bytes = 0;
        draw = textures = vertices = swap = resolve = gpu_wait = {};
    }
} g_stats;
// Adds the time until the end of the scope to one of the counters.
struct Timed {
    Stats::Clock::duration& total;
    const Stats::Clock::time_point start = g_stats.on ? Stats::Clock::now() : Stats::Clock::time_point{};
    ~Timed() { if (g_stats.on) total += Stats::Clock::now() - start; }
};

void BeginFrame() {
    if (g_frame_open) return;
    Frame& f = g_frames[g_frame];
    if (f.submitted) {
        {
            const Timed timed{g_stats.gpu_wait};
            VK_CHECK(vkWaitForFences(g_dev, 1, &f.fence, VK_TRUE, UINT64_MAX));
        }
        VK_CHECK(vkResetFences(g_dev, 1, &f.fence));
        for (Image& i : f.retired) DestroyImage(i);
        f.retired.clear();
        f.submitted = false;
    }
    VK_CHECK(vkResetDescriptorPool(g_dev, f.sampler_pool, 0));
    f.ring_offset = 0;
    g_vertex_uploads.clear();
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(f.cmd, &bi));
    g_frame_open = true;
}

// Submits the open frame (waiting for acquire/signalling present semaphores when `present_image` is valid).
void SubmitFrame(bool wait_acquire, bool signal_render) {
    Frame& f = g_frames[g_frame];
    EndRendering();
    VK_CHECK(vkEndCommandBuffer(f.cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (wait_acquire) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &f.acquired;
        si.pWaitDstStageMask = &wait_stage;
    }
    if (signal_render) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &f.rendered;
    }
    VK_CHECK(vkQueueSubmit(g_queue, 1, &si, f.fence));
    f.submitted = true;
    g_frame_open = false;
}

void FlushAndWait() {
    if (!g_frame_open) return;
    SubmitFrame(false, false);
    Frame& f = g_frames[g_frame];
    {
        const Timed timed{g_stats.gpu_wait};
        VK_CHECK(vkWaitForFences(g_dev, 1, &f.fence, VK_TRUE, UINT64_MAX));
    }
    VK_CHECK(vkResetFences(g_dev, 1, &f.fence));
    for (Image& i : f.retired) DestroyImage(i);
    f.retired.clear();
    f.submitted = false;
    // Everything recorded so far is done: restart the frame resources.
    g_rendering = false;
    BeginFrame();
}

// Vertex data of a draw, endian swapped into upload memory. The mode is a template argument so that the loop has no
// branch and vectorizes: a town scene copies some 50 MB a frame.
template <xenos::Endian E>
void CopySwappedAs(uint8_t* dst, const uint8_t* src, size_t words) {
    for (size_t i = 0; i < words; ++i) {
        uint32_t v;
        memcpy(&v, src + 4 * i, 4);
        v = xenos::GpuSwap(v, E);
        memcpy(dst + 4 * i, &v, 4);
    }
}
void CopySwapped(uint8_t* dst, const uint8_t* src, size_t words, xenos::Endian endian) {
    switch (endian) {
        case xenos::Endian::k8in16: return CopySwappedAs<xenos::Endian::k8in16>(dst, src, words);
        case xenos::Endian::k8in32: return CopySwappedAs<xenos::Endian::k8in32>(dst, src, words);
        case xenos::Endian::k16in32: return CopySwappedAs<xenos::Endian::k16in32>(dst, src, words);
        default: memcpy(dst, src, 4 * words);
    }
}

// Copies the float constants `shader` can read (all 256 of its stage when it indexes them dynamically) from the registers
// into the same places of the block; `first` is the stage's base.
void CopyFloatConstants(SystemConstants* sys, const xe::gpu::Shader& shader, uint32_t first) {
    const auto& map = shader.constant_register_map();
    for (uint32_t word = 0; word < 4; ++word)
        for (uint64_t bits = map.float_bitmap[word]; bits; bits &= bits - 1) {
            const uint32_t i = first + 64 * word + uint32_t(__builtin_ctzll(bits));
            memcpy(sys->float_constants[i], &g_regs[XE_GPU_REG_SHADER_CONSTANT_000_X + 4 * i], 16);
        }
}

uint8_t* RingAlloc(VkDeviceSize size, VkDeviceSize align, VkDeviceSize* offset) {
    Frame* f = &g_frames[g_frame];
    VkDeviceSize o = (f->ring_offset + align - 1) / align * align;
    if (o + size > f->ring.size) {
        FlushAndWait();
        f = &g_frames[g_frame];
        o = 0;
        if (size > f->ring.size) {
            fprintf(stderr, "[tov] upload of %llu bytes exceeds the per-frame ring\n", (unsigned long long)size);
            _exit(6);
        }
    }
    f->ring_offset = o + size;
    *offset = o;
    return f->ring.map + o;
}

// ---- shader compilation (glslang in the process, SPIR-V cached on disk) ----------------------------------------------
std::string CacheDir() {
    std::string dir;
    if (const char* x = getenv("XDG_CACHE_HOME")) dir = x;
    else dir = tov::host::UserCacheDir();
    dir += "/tov-recomp/shaders";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// GLSL text to SPIR-V for Vulkan 1.3. Returns false and prints the compiler's log on an error.
bool CompileGlsl(const std::string& glsl, const std::string& stage, const std::string& name, std::vector<uint32_t>& spirv) {
    static std::mutex mutex;  // glslang's process-wide state is set up once; one compile at a time is plenty
    std::lock_guard<std::mutex> lock(mutex);
    static const bool once = glslang::InitializeProcess();
    (void)once;
    const EShLanguage lang = stage == "vert" ? EShLangVertex : stage == "geom" ? EShLangGeometry : EShLangFragment;
    glslang::TShader shader(lang);
    const char* text = glsl.c_str();
    shader.setStrings(&text, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, lang, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_6);
    const TBuiltInResource* limits = GetDefaultResources();
    if (!shader.parse(limits, 450, false, EShMsgDefault)) {
        fprintf(stderr, "[tov] shader %s failed to compile:\n%s%s\n", name.c_str(), shader.getInfoLog(), shader.getInfoDebugLog());
        return false;
    }
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(EShMsgDefault)) {
        fprintf(stderr, "[tov] shader %s failed to link:\n%s\n", name.c_str(), program.getInfoLog());
        return false;
    }
    glslang::GlslangToSpv(*program.getIntermediate(lang), spirv);
    return !spirv.empty();
}

// A version number for what the cache holds: change it when glslang or the options above change. The file name also carries a hash of
// the GLSL text, so a shader translated differently never finds the SPIR-V of an older translator, and nothing is cached on failure.
constexpr uint64_t kShaderCacheVersion = 1;

VkShaderModule CompileModule(const std::string& glsl, const std::string& stage, const std::string& name) {
    static const std::string dir = CacheDir();
    uint64_t h = 1469598103934665603ull ^ kShaderCacheVersion;  // FNV-1a over the text
    for (unsigned char c : glsl) h = (h ^ c) * 1099511628211ull;
    char key[32];
    snprintf(key, sizeof(key), "_%016llx", (unsigned long long)h);
    const std::string spv = dir + "/" + name + "." + stage + key + ".spv";
    std::vector<uint32_t> code;
    {
        std::ifstream f(spv, std::ios::binary | std::ios::ate);
        const size_t n = f ? size_t(f.tellg()) : 0;
        if (n && n % 4 == 0) {
            code.resize(n / 4);
            f.seekg(0);
            f.read(reinterpret_cast<char*>(code.data()), n);
        }
    }
    if (code.empty()) {
        if (!CompileGlsl(glsl, stage, name, code)) return VK_NULL_HANDLE;
        const std::string tmp = spv + ".tmp";
        std::ofstream(tmp, std::ios::binary).write(reinterpret_cast<const char*>(code.data()), std::streamsize(code.size() * 4));
        rename(tmp.c_str(), spv.c_str());
    }
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = code.size() * 4;
    ci.pCode = code.data();
    VkShaderModule m;
    VK_CHECK(vkCreateShaderModule(g_dev, &ci, nullptr, &m));
    return m;
}

VkShaderModule ModuleFor(const TranslatedShader* s, bool pixel) {
    auto& cache = pixel ? g_ps_modules : g_vs_modules;
    auto it = cache.find(s->hash);
    if (it != cache.end()) return it->second;
    char name[64];
    snprintf(name, sizeof(name), "%s_%016llx", pixel ? "ps" : "vs", (unsigned long long)s->hash);
    VkShaderModule m = CompileModule(s->glsl, pixel ? "frag" : "vert", name);
    cache[s->hash] = m;
    return m;
}

std::string RectGeometryShader() {
    std::string s = "#version 450\nlayout(triangles) in;\nlayout(triangle_strip, max_vertices = 4) out;\n";
    for (int i = 0; i < 16; ++i) s += "layout(location = " + std::to_string(i) + ") in vec4 vo" + std::to_string(i) + "[3];\n";
    for (int i = 0; i < 16; ++i) s += "layout(location = " + std::to_string(i) + ") out vec4 go" + std::to_string(i) + ";\n";
    s += "void main() {\n";
    // The three vertices are three corners of an axis-aligned rectangle in any order: the corner is the vertex with the right
    // angle (k), the others (i, j) are its neighbours, and the fourth corner, opposite to k, is i + j - k.
    s += "  vec2 p0 = gl_in[0].gl_Position.xy / gl_in[0].gl_Position.w, p1 = gl_in[1].gl_Position.xy / gl_in[1].gl_Position.w, p2 = gl_in[2].gl_Position.xy / gl_in[2].gl_Position.w;\n";
    s += "  float d0 = abs(dot(p1 - p0, p2 - p0)) / (length(p1 - p0) * length(p2 - p0) + 1e-20);\n";
    s += "  float d1 = abs(dot(p0 - p1, p2 - p1)) / (length(p0 - p1) * length(p2 - p1) + 1e-20);\n";
    s += "  float d2 = abs(dot(p0 - p2, p1 - p2)) / (length(p0 - p2) * length(p1 - p2) + 1e-20);\n";
    s += "  int k = (d0 <= d1 && d0 <= d2) ? 0 : ((d1 <= d2) ? 1 : 2);\n";
    s += "  int i = (k == 0) ? 1 : 0;\n  int j = (k == 2) ? 1 : 2;\n";
    auto vert = [&](int kind) {  // 0: k, 1: i, 2: j, 3: the fourth corner
        auto at = [&](const std::string& what) {
            if (kind == 0) return what + "[k]";
            if (kind == 1) return what + "[i]";
            if (kind == 2) return what + "[j]";
            return what + "[i] + " + what + "[j] - " + what + "[k]";
        };
        std::string r = "  gl_Position = ";
        if (kind < 3) r += "gl_in[" + std::string(kind == 0 ? "k" : (kind == 1 ? "i" : "j")) + "].gl_Position;\n";
        else r += "gl_in[i].gl_Position + gl_in[j].gl_Position - gl_in[k].gl_Position;\n";
        for (int n = 0; n < 16; ++n) r += "  go" + std::to_string(n) + " = " + at("vo" + std::to_string(n)) + ";\n";
        return r + "  EmitVertex();\n";
    };
    // Strip order k, i, j, fourth: the triangles (k, i, j) and (i, j, fourth) share the diagonal i-j.
    for (int kind : {0, 1, 2, 3}) s += vert(kind);
    s += "  EndPrimitive();\n}\n";
    return s;
}

// ---- initialisation --------------------------------------------------------------------------------------------------
void CreateSwapchain() {
    VkSurfaceCapabilitiesKHR caps;
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_gpu, g_surface, &caps));
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    g_sc_extent = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                         : VkExtent2D{std::clamp<uint32_t>(w, caps.minImageExtent.width, caps.maxImageExtent.width),
                                                                      std::clamp<uint32_t>(h, caps.minImageExtent.height, caps.maxImageExtent.height)};
    if (!g_sc_extent.width || !g_sc_extent.height) return;  // minimised: keep the old swapchain until the window has a size again
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_gpu, g_surface, &n, formats.data());
    // The game's pixels are sRGB. A Wayland compositor with colour management offers the same format in wide
    // colour spaces too, and presenting in one of those oversaturates the whole window.
    VkSurfaceFormatKHR chosen = formats[0];
    for (auto& f : formats)
        if (f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
            (chosen.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR || f.format == VK_FORMAT_B8G8R8A8_UNORM))
            chosen = f;
    std::fprintf(stderr, "[tov] swapchain format %d, colour space %d (%u offered)\n", chosen.format, chosen.colorSpace, n);
    g_sc_format = chosen.format;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_gpu, g_surface, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_gpu, g_surface, &n, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    // V-Sync off presents at once (tearing), where the driver can.
    g_sc_vsync = settings::vsync;
    const VkPresentModeKHR wanted = g_sc_vsync ? VK_PRESENT_MODE_MAILBOX_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR;
    for (auto m : modes)
        if (m == wanted) mode = m;
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = g_surface;
    ci.minImageCount = std::max(caps.minImageCount + 1, 3u);
    if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = chosen.format;
    ci.imageColorSpace = chosen.colorSpace;
    ci.imageExtent = g_sc_extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = g_swapchain;
    VkSwapchainKHR sc;
    VK_CHECK(vkCreateSwapchainKHR(g_dev, &ci, nullptr, &sc));
    if (g_swapchain) vkDestroySwapchainKHR(g_dev, g_swapchain, nullptr);
    g_swapchain = sc;
    vkGetSwapchainImagesKHR(g_dev, g_swapchain, &n, nullptr);
    g_sc_images.resize(n);
    vkGetSwapchainImagesKHR(g_dev, g_swapchain, &n, g_sc_images.data());
    for (VkImageView view : g_sc_views) vkDestroyImageView(g_dev, view, nullptr);  // the device is idle
    g_sc_views.assign(n, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < n; ++i) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = g_sc_images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = g_sc_format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VK_CHECK(vkCreateImageView(g_dev, &vi, nullptr, &g_sc_views[i]));
    }
}

void UploadDummy(Image& img, VkImageViewType) {
    // Opaque white texels, uploaded through a throw-away staging buffer.
    BeginFrame();
    const uint32_t layers = img.layers;
    VkDeviceSize off;
    uint8_t* p = RingAlloc(4 * layers, 16, &off);
    memset(p, 0xFF, 4 * layers);
    Barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, img.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 1u : 1u};
    c.imageExtent = {1, 1, 1};
    if (img.image == g_dummy_3d.image) c.imageExtent = {1, 1, 1};
    else c.imageSubresource.layerCount = layers;
    vkCmdCopyBufferToImage(Cmd(), g_frames[g_frame].ring.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    Barrier(img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

bool Init() {
    if (g_ready) return true;
    if (g_init_failed) return false;
    g_init_failed = true;  // cleared on success
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "[tov] SDL_Init: %s\n", SDL_GetError());
        return false;
    }
    g_window = SDL_CreateWindow("Tales of Vesperia (recomp)", 1280, 720, SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (!g_window) {
        fprintf(stderr, "[tov] SDL_CreateWindow: %s\n", SDL_GetError());
        return false;
    }
    uint32_t ext_count = 0;
    const char* const* exts = SDL_Vulkan_GetInstanceExtensions(&ext_count);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "tov-recomp";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_count;
    ici.ppEnabledExtensionNames = exts;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &g_instance));
    if (!SDL_Vulkan_CreateSurface(g_window, g_instance, nullptr, &g_surface)) {
        fprintf(stderr, "[tov] SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
        return false;
    }
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(g_instance, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(g_instance, &n, gpus.data());
    int best = -1;
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(gpus[i], &p);
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qn, qf.data());
        for (uint32_t q = 0; q < qn; ++q) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(gpus[i], q, g_surface, &present);
            if ((qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
                if (best < 0 || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                    best = int(i);
                    g_family = q;
                }
                break;
            }
        }
    }
    if (best < 0) {
        fprintf(stderr, "[tov] no Vulkan device with graphics and present support\n");
        return false;
    }
    g_gpu = gpus[best];
    vkGetPhysicalDeviceProperties(g_gpu, &g_props);
    vkGetPhysicalDeviceMemoryProperties(g_gpu, &g_mem_props);
    fprintf(stderr, "[tov] Vulkan device: %s\n", g_props.deviceName);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = g_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &f13;
    f2.features.geometryShader = VK_TRUE;
    f2.features.samplerAnisotropy = VK_TRUE;
    f2.features.independentBlend = VK_TRUE;
    f2.features.textureCompressionBC = VK_TRUE;
    f2.features.shaderStorageImageExtendedFormats = VK_FALSE;
    const char* dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = dev_exts;
    VK_CHECK(vkCreateDevice(g_gpu, &dci, nullptr, &g_dev));
    vkGetDeviceQueue(g_dev, g_family, 0, &g_queue);
    {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_gpu, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) g_depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
    }
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = g_family;
    VK_CHECK(vkCreateCommandPool(g_dev, &pci, nullptr, &g_pool));
    CreateSwapchain();

    // Descriptor layouts.
    VkDescriptorSetLayoutBinding b0[2] = {};
    b0[0] = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    b0[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo l0{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    l0.bindingCount = 2;
    l0.pBindings = b0;
    VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &l0, nullptr, &g_set0_layout));
    std::vector<VkDescriptorSetLayoutBinding> b1(96);
    for (uint32_t i = 0; i < 96; ++i) b1[i] = {i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo l1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    l1.bindingCount = 96;
    l1.pBindings = b1.data();
    VK_CHECK(vkCreateDescriptorSetLayout(g_dev, &l1, nullptr, &g_set1_layout));
    VkDescriptorSetLayout layouts[2] = {g_set0_layout, g_set1_layout};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 2;
    plci.pSetLayouts = layouts;
    VK_CHECK(vkCreatePipelineLayout(g_dev, &plci, nullptr, &g_pipeline_layout));
    VkDescriptorPoolSize ps0[2] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kFramesInFlight}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kFramesInFlight}};
    VkDescriptorPoolCreateInfo dp0{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp0.maxSets = kFramesInFlight;
    dp0.poolSizeCount = 2;
    dp0.pPoolSizes = ps0;
    VK_CHECK(vkCreateDescriptorPool(g_dev, &dp0, nullptr, &g_set0_pool));

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = g_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    for (Frame& f : g_frames) {
        VK_CHECK(vkAllocateCommandBuffers(g_dev, &cbai, &f.cmd));
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VK_CHECK(vkCreateFence(g_dev, &fci, nullptr, &f.fence));
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK_CHECK(vkCreateSemaphore(g_dev, &sci, nullptr, &f.acquired));
        VK_CHECK(vkCreateSemaphore(g_dev, &sci, nullptr, &f.rendered));
        f.ring = CreateBuffer(kRingSize, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              true);
        VkDescriptorPoolSize sp{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxSets * 96};  // every set of the texture layout holds 96 bindings
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpi.maxSets = kMaxSets;
        dpi.poolSizeCount = 1;
        dpi.pPoolSizes = &sp;
        VK_CHECK(vkCreateDescriptorPool(g_dev, &dpi, nullptr, &f.sampler_pool));
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = g_set0_pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &g_set0_layout;
        VK_CHECK(vkAllocateDescriptorSets(g_dev, &dai, &f.set0));
        VkDescriptorBufferInfo bu{f.ring.buffer, 0, sizeof(SystemConstants)};
        VkDescriptorBufferInfo bs{f.ring.buffer, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        w[0].dstSet = f.set0;
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[0].pBufferInfo = &bu;
        w[1].dstSet = f.set0;
        w[1].dstBinding = 1;
        w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[1].pBufferInfo = &bs;
        vkUpdateDescriptorSets(g_dev, 2, w, 0, nullptr);
    }
    g_rect_gs = CompileModule(RectGeometryShader(), "geom", "rect_list_gs");
    if (!g_rect_gs) return false;

    // Dummy textures for descriptors that must be valid but are never meaningfully sampled.
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_CHECK(vkCreateSampler(g_dev, &sci, nullptr, &g_dummy_sampler));
    g_dummy_2d = CreateImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false, VK_IMAGE_VIEW_TYPE_2D,
                             VK_IMAGE_ASPECT_COLOR_BIT);
    g_dummy_3d = CreateImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, true, VK_IMAGE_VIEW_TYPE_3D,
                             VK_IMAGE_ASPECT_COLOR_BIT);
    g_dummy_array = CreateImage(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 6, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false,
                                VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_ASPECT_COLOR_BIT);
    UploadDummy(g_dummy_2d, VK_IMAGE_VIEW_TYPE_2D);
    UploadDummy(g_dummy_3d, VK_IMAGE_VIEW_TYPE_3D);
    UploadDummy(g_dummy_array, VK_IMAGE_VIEW_TYPE_2D_ARRAY);
    g_init_failed = false;
    menu::Init(g_window, {g_instance, g_gpu, g_dev, g_family, g_queue, g_sc_format, uint32_t(g_sc_images.size())});
    g_ready = true;
    return true;
}

// ---- state mapping ---------------------------------------------------------------------------------------------------
VkBlendFactor MapBlendFactor(xenos::BlendFactor f) {
    switch (f) {
        case xenos::BlendFactor::kZero: return VK_BLEND_FACTOR_ZERO;
        case xenos::BlendFactor::kOne: return VK_BLEND_FACTOR_ONE;
        case xenos::BlendFactor::kSrcColor: return VK_BLEND_FACTOR_SRC_COLOR;
        case xenos::BlendFactor::kOneMinusSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case xenos::BlendFactor::kSrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
        case xenos::BlendFactor::kOneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case xenos::BlendFactor::kDstColor: return VK_BLEND_FACTOR_DST_COLOR;
        case xenos::BlendFactor::kOneMinusDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case xenos::BlendFactor::kDstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
        case xenos::BlendFactor::kOneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case xenos::BlendFactor::kConstantColor: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case xenos::BlendFactor::kOneMinusConstantColor: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case xenos::BlendFactor::kConstantAlpha: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case xenos::BlendFactor::kOneMinusConstantAlpha: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        case xenos::BlendFactor::kSrcAlphaSaturate: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    }
    return VK_BLEND_FACTOR_ONE;
}
VkBlendOp MapBlendOp(xenos::BlendOp o) {
    switch (o) {
        case xenos::BlendOp::kAdd: return VK_BLEND_OP_ADD;
        case xenos::BlendOp::kSubtract: return VK_BLEND_OP_SUBTRACT;
        case xenos::BlendOp::kMin: return VK_BLEND_OP_MIN;
        case xenos::BlendOp::kMax: return VK_BLEND_OP_MAX;
        case xenos::BlendOp::kRevSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
    }
    return VK_BLEND_OP_ADD;
}

// TOV_GPU_CENSUS=1: log once per distinct value which optional GPU features the game asks for (texture formats, mip ranges,
// gamma, render target formats), to decide which approximations matter.
void Census(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void Census(const char* fmt, ...) {
    static const bool on = getenv("TOV_GPU_CENSUS") != nullptr;
    if (!on) return;
    char line[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    static std::set<std::string> seen;
    if (seen.insert(line).second) fprintf(stderr, "[census] %s\n", line);
}

VkFormat ColorFormatFor(xenos::ColorRenderTargetFormat f) {
    switch (f) {
        case xenos::ColorRenderTargetFormat::k_2_10_10_10:
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
        case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
        case xenos::ColorRenderTargetFormat::k_16_16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case xenos::ColorRenderTargetFormat::k_16_16:
        case xenos::ColorRenderTargetFormat::k_16_16_16_16: return VK_FORMAT_R16G16B16A16_UNORM;
        case xenos::ColorRenderTargetFormat::k_32_FLOAT:
        case xenos::ColorRenderTargetFormat::k_32_32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        default: return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

VkPrimitiveTopology TopologyFor(xenos::PrimitiveType t, bool* rect, bool* quad) {
    *rect = *quad = false;
    switch (t) {
        case xenos::PrimitiveType::kPointList: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case xenos::PrimitiveType::kLineList: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case xenos::PrimitiveType::kLineStrip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case xenos::PrimitiveType::kTriangleFan:
        case xenos::PrimitiveType::kPolygon: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
        case xenos::PrimitiveType::kTriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case xenos::PrimitiveType::kRectangleList: *rect = true; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case xenos::PrimitiveType::kQuadList: *quad = true; return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

// ---- render targets --------------------------------------------------------------------------------------------------
uint32_t TargetHeight() {
    const auto br = Reg<reg::PA_SC_WINDOW_SCISSOR_BR>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR);
    return std::clamp<uint32_t>((std::max<uint32_t>(br.br_y, 720) + 15) & ~15u, 16, 4096);
}

// A render target that must grow (a later draw covers more rows) keeps its contents: the old image is copied into the top of
// the new one.
void CarryOver(Image& old, Image& img, bool depth) {
    EndRendering();
    Barrier(old, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    Barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageSubresourceRange range{img.aspect, 0, 1, 0, 1};
    if (depth) {
        const VkClearDepthStencilValue v{1.0f, 0};
        vkCmdClearDepthStencilImage(Cmd(), img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
    } else {
        const VkClearColorValue v{};
        vkCmdClearColorImage(Cmd(), img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &range);
    }
    VkImageCopy c{};
    c.srcSubresource = {img.aspect, 0, 0, 1};
    c.dstSubresource = {img.aspect, 0, 0, 1};
    c.extent = {std::min(old.width, img.width), std::min(old.height, img.height), 1};
    vkCmdCopyImage(Cmd(), old.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    img.written = old.written;
    g_frames[g_frame].retired.push_back(old);
}

Image& ColorRt(const RtKey& key, uint32_t height) {
    auto it = g_color_rts.find(key);
    if (it != g_color_rts.end() && it->second.height >= height) return it->second;
    VkFormat vf = ColorFormatFor(xenos::ColorRenderTargetFormat(key.format));
    Image img = CreateImage(vf, key.pitch, height, 1,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            false, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT);
    if (it != g_color_rts.end()) {
        CarryOver(it->second, img, false);
        g_color_rts.erase(it);
    }
    return g_color_rts.emplace(key, img).first->second;
}

Image& DepthRt(const RtKey& key, uint32_t height) {
    auto it = g_depth_rts.find(key);
    if (it != g_depth_rts.end() && it->second.height >= height) return it->second;
    Image img = CreateImage(g_depth_format, key.pitch, height, 1,
                            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            false, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (it != g_depth_rts.end()) {
        CarryOver(it->second, img, true);
        g_depth_rts.erase(it);
    }
    return g_depth_rts.emplace(key, img).first->second;
}

struct TargetSet {
    Image* color[4] = {};
    RtKey color_key[4]{};
    Image* depth = nullptr;
    uint32_t w = 0, h = 0;          // in samples
    uint32_t px_w = 0, px_h = 0;    // in pixels (what the viewport and scissor registers use)
    uint32_t sx = 1, sy = 1;        // samples per pixel
    VkFormat color_formats[4] = {};
};

TargetSet CurrentTargets(uint32_t color_mask_bits /* which RTs the pixel shader writes */) {
    Census("render target color format %u, depth format %u", unsigned(Reg<reg::RB_COLOR_INFO>(XE_GPU_REG_RB_COLOR_INFO).color_format),
           unsigned(Reg<reg::RB_DEPTH_INFO>(XE_GPU_REG_RB_DEPTH_INFO).depth_format));
    TargetSet t;
    const auto surf = Reg<reg::RB_SURFACE_INFO>(XE_GPU_REG_RB_SURFACE_INFO);
    const uint32_t pitch = std::max<uint32_t>(surf.surface_pitch, 8);
    const uint32_t msaa = uint32_t(surf.msaa_samples);
    const SampleScale sc = MsaaScale(msaa);
    const uint32_t height = TargetHeight() * sc.y;
    t.px_w = pitch;
    t.px_h = TargetHeight();
    t.sx = sc.x;
    t.sy = sc.y;
    t.w = pitch * sc.x;
    t.h = height;
    for (uint32_t i = 0; i < 4; ++i) {
        if (!(color_mask_bits & (1u << i))) continue;
        const auto ci = Reg<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
        const RtKey key = MakeKey(uint32_t(ci.color_base | (ci.color_base_bit_11 << 11)), pitch, uint32_t(ci.color_format), msaa);
        Image& img = ColorRt(key, height);
        img.written = true;
        if (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
            auto o = g_edram_owner.find(key.base);
            if (o == g_edram_owner.end() || o->second.pitch != key.pitch)
                fprintf(stderr, "[tov] edram owner of base %u: sample pitch %u (draw, rt %u, mask %x)\n", key.base, key.pitch, i, color_mask_bits);
        }
        g_edram_owner[key.base] = key;
        t.color[i] = &img;
        t.color_key[i] = key;
        t.color_formats[i] = img.format;
    }
    const auto dc = Reg<reg::RB_DEPTHCONTROL>(XE_GPU_REG_RB_DEPTHCONTROL);
    if (dc.z_enable || dc.stencil_enable) {
        const auto di = Reg<reg::RB_DEPTH_INFO>(XE_GPU_REG_RB_DEPTH_INFO);
        const RtKey key = MakeKey(uint32_t(di.depth_base | (di.depth_base_bit_11 << 11)), pitch, uint32_t(di.depth_format), msaa);
        t.depth = &DepthRt(key, height);
    }
    for (Image* c : t.color)
        if (c) { t.w = std::min(t.w, c->width); t.h = std::min(t.h, c->height); }
    if (t.depth) { t.w = std::min(t.w, t.depth->width); t.h = std::min(t.h, t.depth->height); }
    return t;
}

void EnsureRendering(const TargetSet& t) {
    bool same = g_rendering && g_cur_depth == t.depth;
    for (int i = 0; i < 4 && same; ++i) same = g_cur_color[i] == t.color[i];
    if (same && g_cur_w == t.w && g_cur_h == t.h) return;
    EndRendering();
    VkRenderingAttachmentInfo colors[4] = {};
    VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    for (int i = 0; i < 4; ++i) {
        colors[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (t.color[i]) {
            const bool fresh = t.color[i]->layout == VK_IMAGE_LAYOUT_UNDEFINED;
            Barrier(*t.color[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            colors[i].imageView = t.color[i]->view;
            colors[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            colors[i].loadOp = fresh ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            colors[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            colors[i].clearValue.color = {{0, 0, 0, 0}};
        }
    }
    if (t.depth) {
        const bool fresh = t.depth->layout == VK_IMAGE_LAYOUT_UNDEFINED;
        Barrier(*t.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        depth.imageView = t.depth->view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.loadOp = fresh ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = {1.0f, 0};
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {t.w, t.h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 4;
    ri.pColorAttachments = colors;
    if (t.depth) {
        ri.pDepthAttachment = &depth;
        ri.pStencilAttachment = &depth;
    }
    vkCmdBeginRendering(Cmd(), &ri);
    g_rendering = true;
    for (int i = 0; i < 4; ++i) g_cur_color[i] = t.color[i];
    g_cur_depth = t.depth;
    g_cur_w = t.w;
    g_cur_h = t.h;
}

// ---- pipelines -------------------------------------------------------------------------------------------------------
VkPipeline PipelineFor(const PipelineKey& key, const TranslatedShader* vs, const TranslatedShader* ps) {
    const std::string k(reinterpret_cast<const char*>(&key), sizeof(key));
    auto it = g_pipelines.find(k);
    if (it != g_pipelines.end()) return it->second;
    VkShaderModule vsm = ModuleFor(vs, false), psm = ModuleFor(ps, true);
    if (!vsm || !psm) return g_pipelines[k] = VK_NULL_HANDLE;
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    stages.push_back({VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vsm, "main", nullptr});
    if (key.rect_list) stages.push_back({VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_GEOMETRY_BIT, g_rect_gs, "main", nullptr});
    stages.push_back({VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, psm, "main", nullptr});
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VkPrimitiveTopology(key.topology);
    ia.primitiveRestartEnable = key.restart;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VkCullModeFlags(key.cull);
    rs.frontFace = key.front_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    rs.depthClampEnable = VK_FALSE;
    rs.depthBiasEnable = VK_TRUE;  // the Xenos polygon offset, set per draw (zero when the draw has none)
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = key.depth_test;
    ds.depthWriteEnable = key.depth_write;
    ds.depthCompareOp = VkCompareOp(key.depth_func);
    ds.stencilTestEnable = key.stencil_enable;
    auto stencil = [](const uint32_t* s) {
        VkStencilOpState o{};
        o.compareOp = VkCompareOp(s[0]);
        o.failOp = VkStencilOp(s[1]);
        o.passOp = VkStencilOp(s[2]);
        o.depthFailOp = VkStencilOp(s[3]);
        return o;
    };
    ds.front = stencil(key.stencil_front);
    ds.back = stencil(key.stencil_back);
    VkPipelineColorBlendAttachmentState cb[4] = {};
    for (int i = 0; i < 4; ++i) {
        cb[i].colorWriteMask = key.write_mask[i];
        cb[i].blendEnable = key.blend[i][0];
        cb[i].srcColorBlendFactor = VkBlendFactor(key.blend[i][1]);
        cb[i].dstColorBlendFactor = VkBlendFactor(key.blend[i][2]);
        cb[i].colorBlendOp = VkBlendOp(key.blend[i][3]);
        cb[i].srcAlphaBlendFactor = VkBlendFactor(key.blend[i][4]);
        cb[i].dstAlphaBlendFactor = VkBlendFactor(key.blend[i][5]);
        cb[i].alphaBlendOp = VkBlendOp(key.blend[i][6]);
    }
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = 4;
    cbs.pAttachments = cb;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                  VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS};
    VkPipelineDynamicStateCreateInfo dys{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dys.dynamicStateCount = 7;
    dys.pDynamicStates = dyn;
    VkFormat formats[4];
    for (int i = 0; i < 4; ++i) formats[i] = VkFormat(key.color_formats[i]);
    VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rci.colorAttachmentCount = 4;
    rci.pColorAttachmentFormats = formats;
    rci.depthAttachmentFormat = VkFormat(key.depth_format);
    rci.stencilAttachmentFormat = VkFormat(key.depth_format);
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gp.pNext = &rci;
    gp.stageCount = uint32_t(stages.size());
    gp.pStages = stages.data();
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cbs;
    gp.pDynamicState = &dys;
    gp.layout = g_pipeline_layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &gp, nullptr, &p) != VK_SUCCESS) fprintf(stderr, "[tov] pipeline creation failed\n");
    g_pipelines[k] = p;
    return p;
}

// ---- textures --------------------------------------------------------------------------------------------------------
VkSamplerAddressMode MapClamp(xenos::ClampMode m) {
    switch (m) {
        case xenos::ClampMode::kRepeat: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case xenos::ClampMode::kMirroredRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case xenos::ClampMode::kClampToBorder:
        case xenos::ClampMode::kMirrorClampToBorder: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

VkSampler SamplerFor(const xenos::xe_gpu_texture_fetch_t& f) {
    const uint64_t key = (uint64_t(f.clamp_x) << 0) | (uint64_t(f.clamp_y) << 3) | (uint64_t(f.clamp_z) << 6) | (uint64_t(f.mag_filter) << 9) |
                         (uint64_t(f.min_filter) << 11) | (uint64_t(f.mip_filter) << 13) | (uint64_t(f.aniso_filter) << 15) | (uint64_t(f.border_color) << 18) |
                         (uint64_t(f.mip_min_level) << 20) | (uint64_t(f.mip_max_level) << 24) | (uint64_t(f.lod_bias & 0x3FF) << 28);
    auto it = g_samplers.find(key);
    if (it != g_samplers.end()) return it->second;
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.magFilter = f.mag_filter == xenos::TextureFilter::kPoint ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.minFilter = f.min_filter == xenos::TextureFilter::kPoint ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    ci.mipmapMode = f.mip_filter == xenos::TextureFilter::kLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU = MapClamp(f.clamp_x);
    ci.addressModeV = MapClamp(f.clamp_y);
    ci.addressModeW = MapClamp(f.clamp_z);
    // "Base map" keeps sampling level 0. The LOD bias has 5 fractional bits.
    const bool base_map = f.mip_filter == xenos::TextureFilter::kBaseMap;
    ci.minLod = base_map ? 0.0f : float(f.mip_min_level);
    ci.maxLod = base_map ? 0.0f : std::max(float(f.mip_max_level), ci.minLod);
    ci.mipLodBias = float(f.lod_bias) / 32.0f;
    ci.borderColor = f.border_color == xenos::BorderColor::k_ABGR_Black ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    VkSampler s;
    VK_CHECK(vkCreateSampler(g_dev, &ci, nullptr, &s));
    g_samplers[key] = s;
    return s;
}

uint64_t HashGuest(uint32_t addr, uint32_t bytes) {
    const uint64_t* p = Ptr<uint64_t>(addr);
    const size_t words = bytes / 8;
    const size_t step = words > (1u << 19) ? words / (1u << 19) : 1;
    constexpr uint64_t kSeed = 1469598103934665603ull, kPrime = 1099511628211ull;
    // Four independent FNV chains: one chain waits for each multiplication before the next, and this runs over every
    // texture of every frame.
    uint64_t h[4] = {kSeed, kSeed ^ 1, kSeed ^ 2, kSeed ^ 3};
    size_t i = 0;
    for (; i + 3 * step < words; i += 4 * step)
        for (size_t lane = 0; lane < 4; ++lane) h[lane] = (h[lane] ^ p[i + lane * step]) * kPrime;
    for (; i < words; i += step) h[0] = (h[0] ^ p[i]) * kPrime;
    for (size_t lane = 1; lane < 4; ++lane) h[0] = (h[0] ^ std::rotl(h[lane], int(16 * lane))) * kPrime;
    return h[0];
}

// replicate_r: the image holds one channel, which every guest colour component reads.
VkComponentMapping SwizzleFor(uint32_t sw, bool replicate_r = false) {
    auto m = [replicate_r](uint32_t v) {
        switch (v) {
            case 0: return VK_COMPONENT_SWIZZLE_R;
            case 1: return replicate_r ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_G;
            case 2: return replicate_r ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_B;
            case 3: return replicate_r ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_A;
            case 4: return VK_COMPONENT_SWIZZLE_ZERO;
            default: return VK_COMPONENT_SWIZZLE_ONE;
        }
    };
    return {m(sw & 7), m((sw >> 3) & 7), m((sw >> 6) & 7), m((sw >> 9) & 7)};
}

struct Bound {
    VkImageView view;
    VkSampler sampler;
};

// Image view and sampler for texture fetch constant `fc` used with sampler dimension `dim` (0 1D, 1 2D, 2 3D, 3 cube).
Bound TextureFor(uint32_t fc, uint32_t dim) {
    const Image& dummy = dim == 2 ? g_dummy_3d : (dim == 3 ? g_dummy_array : g_dummy_2d);
    Bound dummy_bound{dummy.view, g_dummy_sampler};
    xenos::xe_gpu_texture_fetch_t f;
    memcpy(&f, &g_regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + fc * 6], sizeof(f));
    if (f.type != xenos::FetchConstantType::kTexture) return dummy_bound;
    Census("texture fmt %u dim %u mips %u..%u mipfilter %u packed %u signs %u%u%u%u", unsigned(f.format), unsigned(f.dimension), f.mip_min_level,
           f.mip_max_level, unsigned(f.mip_filter), f.packed_mips, unsigned(f.sign_x), unsigned(f.sign_y), unsigned(f.sign_z), unsigned(f.sign_w));
    VkSampler sampler = SamplerFor(f);
    const uint32_t phys = (f.base_address << 12) & 0x1FFFFFFF;
    if (dim != 3 && dim != 2) {
        auto it = g_resolved.find(phys);
        if (it != g_resolved.end()) return {it->second.view, sampler};
    }
    // Memory-backed texture.
    const TextureKey key{f.base_address, f.mip_address, f.mip_max_level, f.packed_mips, uint32_t(f.format), uint32_t(f.dimension), f.size_2d.width,
                         f.size_2d.height, f.size_2d.stack_depth, f.pitch, f.tiled, uint32_t(f.endianness), f.swizzle};
    Texture& tex = g_textures[key];
    const TextureExtent bytes = TextureGuestBytes(f);
    if (!bytes.base) {
        static bool warned[64];
        const unsigned fmt = unsigned(f.format);
        if (fmt < 64 && !warned[fmt]) {
            warned[fmt] = true;
            fprintf(stderr, "[tov] texture format %u (fetch constant %u, 0x%08x) is not supported: sampled as the placeholder texture\n", fmt, fc, phys);
        }
        return dummy_bound;
    }
    if (tex.checked_frame != g_frame_counter || !tex.image.valid()) {
        const uint64_t h = HashGuest(GpuAddr(phys), bytes.base) ^ (bytes.mips ? HashGuest(GpuAddr(f.mip_address << 12), bytes.mips) * 3 : 0);
        tex.checked_frame = g_frame_counter;
        const bool force_dump = DumpTextureDir() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2;
        if (!tex.image.valid() || h != tex.hash || force_dump) {
            DecodedTexture d;
            if (Tracing())
                fprintf(stderr, "[tex] fc %u addr %08x fmt %u dim %u %ux%u pitch %u tiled %u endian %u swizzle %03x bytes %u\n", fc, phys, unsigned(f.format), unsigned(f.dimension),
                        f.size_2d.width + 1, f.size_2d.height + 1, f.pitch, f.tiled, unsigned(f.endianness), f.swizzle, bytes.base);
            if (!DecodeTexture(f, d)) {
                static uint32_t warned = 0;
                if (warned++ < 8) fprintf(stderr, "[tov] texture format %u not supported yet\n", unsigned(f.format));
                return dummy_bound;
            }
            EndRendering();
            if (tex.image.valid()) g_frames[g_frame].retired.push_back(tex.image);
            const bool volume = d.volume;
            const uint32_t layers = d.depth;
            const uint32_t levels = uint32_t(d.level_offsets.size());
            tex.image = CreateImage(d.format, d.width, d.height, layers, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, volume,
                                    volume ? VK_IMAGE_VIEW_TYPE_3D : (d.cube ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D), VK_IMAGE_ASPECT_COLOR_BIT,
                                    SwizzleFor(f.swizzle, d.replicate_r), levels);
            VkDeviceSize off;
            uint8_t* dst = RingAlloc(d.data.size(), 16, &off);
            memcpy(dst, d.data.data(), d.data.size());
            Barrier(tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            std::vector<VkBufferImageCopy> copies(levels);
            for (uint32_t l = 0; l < levels; ++l) {
                VkBufferImageCopy& c = copies[l];
                const uint32_t w = std::max(d.width >> l, 1u), h_ = std::max(d.height >> l, 1u);
                c.bufferOffset = off + d.level_offsets[l];
                c.bufferRowLength = ((w + d.block_width - 1) / d.block_width) * d.block_width;
                c.bufferImageHeight = ((h_ + d.block_height - 1) / d.block_height) * d.block_height;
                c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, volume ? 1u : layers};
                c.imageExtent = {w, h_, volume ? layers : 1};
            }
            vkCmdCopyBufferToImage(Cmd(), g_frames[g_frame].ring.buffer, tex.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, copies.data());
            Barrier(tex.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            tex.hash = h;
            // TOV_GPU_DUMP_TEX=<dir>: every texture of the traced frame as it is in guest memory, <addr>_f<format>_d<dim>_<w>x<h>_p<pitch>_t<tiled>_e<endian>_s<swizzle>.raw,
            // to try other decodings offline.
            if (const char* dump = DumpTextureDir(); dump && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
                char path[512];
                snprintf(path, sizeof(path), "%s/%08x_f%u_d%u_%ux%u_p%u_t%u_e%u_s%03x.raw", dump, phys, unsigned(f.format), unsigned(f.dimension), f.size_2d.width + 1,
                         f.size_2d.height + 1, f.pitch, f.tiled, unsigned(f.endianness), f.swizzle);
                if (FILE* fp = fopen(path, "wb")) {
                    fwrite(Ptr<uint8_t>(GpuAddr(phys)), 1, bytes.base, fp);
                    fclose(fp);
                }
            }
            // The same texture after detiling and endian swap, still in its Vulkan block format, one file per mip level (2D only):
            // <addr>_vk<VkFormat>_<w>x<h>_mip<level>.dec. tools/mip_check.py compares each level with the one above.
            if (const char* dump = DumpTextureDir(); dump && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
                for (uint32_t l = 0; l < levels; ++l) {
                    char path[512];
                    snprintf(path, sizeof(path), "%s/%08x_vk%u_%ux%u_mip%u.dec", dump, phys, unsigned(d.format), d.width, d.height, l);
                    if (FILE* fp = fopen(path, "wb")) {
                        const size_t end = l + 1 < levels ? d.level_offsets[l + 1] : d.data.size();
                        fwrite(d.data.data() + d.level_offsets[l], 1, end - d.level_offsets[l], fp);
                        fclose(fp);
                    }
                }
            }
            // TOV_GPU_DUMP_TEX=<dir>: decoded 8-bit RGBA textures of the traced frame as <addr>.ppm (colour) and <addr>_a.pgm (alpha).
            if (const char* dump = DumpTextureDir(); dump && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2 && !volume && layers == 1 &&
                                                                (d.format == VK_FORMAT_R8G8B8A8_UNORM || d.format == VK_FORMAT_B8G8R8A8_UNORM)) {
                char path[512];
                snprintf(path, sizeof(path), "%s/%08x_%ux%u.ppm", dump, phys, d.width, d.height);
                if (FILE* fp = fopen(path, "wb")) {
                    fprintf(fp, "P6\n%u %u\n255\n", d.width, d.height);
                    const bool bgra = d.format == VK_FORMAT_B8G8R8A8_UNORM;
                    for (size_t i = 0; i + 3 < d.data.size() && i / 4 < size_t(d.width) * d.height; i += 4) {
                        const uint8_t px[3] = {d.data[i + (bgra ? 2 : 0)], d.data[i + 1], d.data[i + (bgra ? 0 : 2)]};
                        fwrite(px, 1, 3, fp);
                    }
                    fclose(fp);
                }
                snprintf(path, sizeof(path), "%s/%08x_%ux%u_a.pgm", dump, phys, d.width, d.height);
                if (FILE* fp = fopen(path, "wb")) {
                    fprintf(fp, "P5\n%u %u\n255\n", d.width, d.height);
                    for (size_t i = 3; i < d.data.size() && i / 4 < size_t(d.width) * d.height; i += 4) fputc(d.data[i], fp);
                    fclose(fp);
                }
            }
            if (Tracing()) {
                fprintf(stderr, "[tex data] first texels:");
                for (size_t i = 0; i < 16 && i < d.data.size(); ++i) fprintf(stderr, " %02x", d.data[i]);
                size_t nz = 0;
                for (uint8_t b : d.data) nz += b != 0;
                fprintf(stderr, " | nonzero bytes %zu of %zu\n", nz, d.data.size());
            }
        }
    }
    return {tex.image.view, sampler};
}

// ---- constants -------------------------------------------------------------------------------------------------------
float F32(uint32_t bits) {
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

}  // namespace

// ---- public interface ------------------------------------------------------------------------------------------------
// Without EDRAM the surfaces that share an EDRAM base are separate images. A rect-list fill (the title's clear) drawn
// into one of them must also clear the others, otherwise a surface laid out differently keeps its previous frame:
// the colour of pixel (0,0) is stretched over every other target of the same base.
void ClearAliasedTargets(bool is_fill, const TargetSet& t) {
    if (!is_fill || !t.color[0]) return;
    const RtKey& k = t.color_key[0];
    std::vector<Image*> victims;
    for (auto& [other, img] : g_color_rts)
        if (other.base == k.base && &img != t.color[0] && (other.pitch != k.pitch || other.format != k.format)) victims.push_back(&img);
    if (victims.empty()) return;
    EndRendering();
    Image& src = *t.color[0];
    Barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    for (Image* v : victims) {
        Barrier(*v, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {1, 1, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {int32_t(v->width), int32_t(v->height), 1};
        vkCmdBlitImage(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
    }
}

uint32_t g_draw_in_frame = 0;
void Draw(const TranslatedShader* vs, const TranslatedShader* ps, uint32_t prim_type, uint32_t num_indices, const IndexBuffer* index) {
    if (!Init()) return;
    const Timed timed_draw{g_stats.draw};
    ++g_stats.draws;
    BeginFrame();
    // TOV_GPU_DRAWS=<frame>:<first>-<last>[+<step>] keeps only those draws (numbered from 0) of that frame, to bisect a wrong
    // image; with a step, each following frame allows <step> more draws at the end.
    static const char* sel = getenv("TOV_GPU_DRAWS");
    static unsigned sel_frame = 0, sel_a = 0, sel_b = 0, sel_step = 0;
    static const bool sel_ok = sel && sscanf(sel, "%u:%u-%u+%u", &sel_frame, &sel_a, &sel_b, &sel_step) >= 3;
    const uint32_t draw_no = g_draw_in_frame++;
    if (sel_ok && g_frame_counter >= sel_frame && (draw_no < sel_a || draw_no > sel_b + (g_frame_counter - sel_frame) * sel_step)) return;
    // TOV_GPU_DRAWS_FILE=<file>: the file holds "<first> <last>" (read again at the first draw of every frame): only those draws of every
    // frame run, so a wrong image of a running game can be bisected without restarting it. No file or empty file: all draws.
    static const char* sel_file = getenv("TOV_GPU_DRAWS_FILE");
    static unsigned file_a = 0, file_b = ~0u;
    if (sel_file && draw_no == 0) {
        file_a = 0;
        file_b = ~0u;
        if (FILE* f = fopen(sel_file, "r")) {
            unsigned a, b;
            if (fscanf(f, "%u %u", &a, &b) == 2) { file_a = a; file_b = b; }
            fclose(f);
        }
    }
    if (sel_file && (draw_no < file_a || draw_no > file_b)) return;
    // TOV_GPU_TWEAK_FILE=<file>, read again at the first draw of every frame, for experiments on a running game: "bias <constant> <slope>" adds
    // that depth bias to every draw (negative moves toward the camera), "nodepth <first> <last>" turns the depth test off for those draws.
    static const char* tweak_file = getenv("TOV_GPU_TWEAK_FILE");
    static float tweak_bias_c = 0, tweak_bias_s = 0;
    static unsigned tweak_nd_a = 1, tweak_nd_b = 0;
    if (tweak_file && draw_no == 0) {
        tweak_bias_c = tweak_bias_s = 0;
        tweak_nd_a = 1;
        tweak_nd_b = 0;
        if (FILE* f = fopen(tweak_file, "r")) {
            char word[32];
            while (fscanf(f, "%31s", word) == 1) {
                if (!strcmp(word, "bias")) { if (fscanf(f, "%f %f", &tweak_bias_c, &tweak_bias_s) != 2) break; }
                else if (!strcmp(word, "nodepth")) { if (fscanf(f, "%u %u", &tweak_nd_a, &tweak_nd_b) != 2) break; }
            }
            fclose(f);
        }
    }
    const auto prim = xenos::PrimitiveType(prim_type);
    bool rect = false, quad = false;
    const VkPrimitiveTopology topology = TopologyFor(prim, &rect, &quad);
    const bool unsupported = prim == xenos::PrimitiveType::kLineLoop || prim == xenos::PrimitiveType::kQuadStrip || uint32_t(prim) >= 0x10;
    if (unsupported || num_indices == 0) return;

    // Targets the pixel shader writes.
    uint32_t written = ps->shader->writes_color_targets();
    // Depth-only mode: the colour part of the EDRAM is left alone (the game clears depth with a rect list drawn in this mode).
    const bool depth_only = Reg<reg::RB_MODECONTROL>(XE_GPU_REG_RB_MODECONTROL).edram_mode == xenos::EdramMode::kDepthOnly;
    const uint32_t color_mask_reg = depth_only ? 0u : g_regs[XE_GPU_REG_RB_COLOR_MASK];
    for (uint32_t i = 0; i < 4; ++i)
        if (!((color_mask_reg >> (4 * i)) & 0xF)) written &= ~(1u << i);
    if (!written) written = 1;
    // Textures first: uploading ends any active rendering pass.
    static std::vector<std::pair<uint32_t, Bound>> bound;  // static, like the descriptor arrays below: no allocation per draw
    bound.clear();
    std::optional<Timed> timed_textures;
    timed_textures.emplace(g_stats.textures);
    for (const TranslatedShader* sh : {vs, ps})  // vertex shaders fetch textures too (displacement, skinning data)
        for (const auto& s : sh->samplers) {
            const uint32_t binding = s.dimension == 2 ? kSamplerBinding3D + s.fetch_constant : (s.dimension == 3 ? kSamplerBindingCube + s.fetch_constant : s.fetch_constant);
            bool seen = false;
            for (const auto& b : bound) seen = seen || b.first == binding;
            if (!seen) bound.push_back({binding, TextureFor(s.fetch_constant, s.dimension)});
            if (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 1) {
                xenos::xe_gpu_texture_fetch_t tf;
                memcpy(&tf, &g_regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + s.fetch_constant * 6], sizeof(tf));
                fprintf(stderr, "[drawtex #%u] fc %u addr %08x fmt %u %ux%u endian %u swz %03x\n", draw_no, s.fetch_constant, (tf.base_address << 12) & 0x1FFFFFFF, unsigned(tf.format),
                        tf.size_2d.width + 1, tf.size_2d.height + 1, unsigned(tf.endianness), tf.swizzle);
            }
        }
    timed_textures.reset();
    TargetSet targets = CurrentTargets(written);
    EnsureRendering(targets);

    // Pipeline key.
    PipelineKey key{};
    key.vs = vs->hash;
    key.ps = ps->hash;
    key.topology = uint32_t(topology);
    key.rect_list = rect;
    // Strips and fans end with the reset index (0xFFFF / 0xFFFFFFFF) when the title asks for it; Vulkan's fixed restart value matches.
    key.restart = Reg<reg::PA_SU_SC_MODE_CNTL>(XE_GPU_REG_PA_SU_SC_MODE_CNTL).multi_prim_ib_ena &&
                  (topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN || topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);
    const auto mode = Reg<reg::PA_SU_SC_MODE_CNTL>(XE_GPU_REG_PA_SU_SC_MODE_CNTL);
    key.cull = (mode.cull_front ? VK_CULL_MODE_FRONT_BIT : 0) | (mode.cull_back ? VK_CULL_MODE_BACK_BIT : 0);
    if (rect) key.cull = 0;
    key.front_cw = mode.face;
    const auto dc = Reg<reg::RB_DEPTHCONTROL>(XE_GPU_REG_RB_DEPTHCONTROL);
    key.depth_test = dc.z_enable && targets.depth && !(tweak_file && draw_no >= tweak_nd_a && draw_no <= tweak_nd_b);
    key.depth_write = dc.z_write_enable && targets.depth;
    key.depth_func = uint32_t(dc.zfunc);
    key.stencil_enable = dc.stencil_enable && targets.depth;
    key.stencil_front[0] = uint32_t(dc.stencilfunc);
    key.stencil_front[1] = uint32_t(dc.stencilfail);
    key.stencil_front[2] = uint32_t(dc.stencilzpass);
    key.stencil_front[3] = uint32_t(dc.stencilzfail);
    if (dc.backface_enable) {
        key.stencil_back[0] = uint32_t(dc.stencilfunc_bf);
        key.stencil_back[1] = uint32_t(dc.stencilfail_bf);
        key.stencil_back[2] = uint32_t(dc.stencilzpass_bf);
        key.stencil_back[3] = uint32_t(dc.stencilzfail_bf);
    } else {
        memcpy(key.stencil_back, key.stencil_front, sizeof(key.stencil_back));
    }
    key.depth_format = targets.depth ? uint32_t(g_depth_format) : uint32_t(VK_FORMAT_UNDEFINED);
    for (int i = 0; i < 4; ++i) {
        key.color_formats[i] = targets.color[i] ? uint32_t(targets.color_formats[i]) : uint32_t(VK_FORMAT_UNDEFINED);
        key.write_mask[i] = targets.color[i] ? ((color_mask_reg >> (4 * i)) & 0xF) : 0;
        const auto bc = Reg<reg::RB_BLENDCONTROL>(reg::RB_BLENDCONTROL::rt_register_indices[i]);
        const bool noop = bc.color_srcblend == xenos::BlendFactor::kOne && bc.color_destblend == xenos::BlendFactor::kZero &&
                          bc.color_comb_fcn == xenos::BlendOp::kAdd && bc.alpha_srcblend == xenos::BlendFactor::kOne &&
                          bc.alpha_destblend == xenos::BlendFactor::kZero && bc.alpha_comb_fcn == xenos::BlendOp::kAdd;
        key.blend[i][0] = !noop;
        key.blend[i][1] = MapBlendFactor(bc.color_srcblend);
        key.blend[i][2] = MapBlendFactor(bc.color_destblend);
        key.blend[i][3] = MapBlendOp(bc.color_comb_fcn);
        key.blend[i][4] = MapBlendFactor(bc.alpha_srcblend);
        key.blend[i][5] = MapBlendFactor(bc.alpha_destblend);
        key.blend[i][6] = MapBlendOp(bc.alpha_comb_fcn);
    }
    VkPipeline pipeline = PipelineFor(key, vs, ps);
    if (!pipeline) return;

    // Viewport and scissor.
    const auto vte = Reg<reg::PA_CL_VTE_CNTL>(XE_GPU_REG_PA_CL_VTE_CNTL);
    const float xs = F32(g_regs[XE_GPU_REG_PA_CL_VPORT_XSCALE]), xo = F32(g_regs[XE_GPU_REG_PA_CL_VPORT_XOFFSET]);
    const float ys = F32(g_regs[XE_GPU_REG_PA_CL_VPORT_YSCALE]), yo = F32(g_regs[XE_GPU_REG_PA_CL_VPORT_YOFFSET]);
    const float zs = F32(g_regs[XE_GPU_REG_PA_CL_VPORT_ZSCALE]), zo = F32(g_regs[XE_GPU_REG_PA_CL_VPORT_ZOFFSET]);
    VkViewport vp{0, 0, float(targets.px_w), float(targets.px_h), 0.0f, 1.0f};
    float ndc_scale[3] = {1, 1, 1}, ndc_off[3] = {0, 0, 0};
    if (vte.vport_x_scale_ena && vte.vport_y_scale_ena) {
        const float ax = std::fabs(xs), ay = std::fabs(ys);
        vp.x = xo - ax;
        vp.width = 2 * ax;
        if (ys < 0) { vp.y = yo + ay; vp.height = -2 * ay; }
        else { vp.y = yo - ay; vp.height = 2 * ay; }
    } else {
        ndc_scale[0] = 2.0f / targets.px_w;
        ndc_scale[1] = 2.0f / targets.px_h;
        ndc_off[0] = ndc_off[1] = -1.0f;
    }
    if (mode.vtx_window_offset_enable) {  // predicated tiling: the window offset turns screen coordinates into tile-local ones
        const auto wo = Reg<reg::PA_SC_WINDOW_OFFSET>(XE_GPU_REG_PA_SC_WINDOW_OFFSET);
        if (vte.vport_x_scale_ena && vte.vport_y_scale_ena) {  // the offset moves the viewport, or, for screen-space vertices, the vertices
            vp.x += wo.window_x_offset;
            vp.y += wo.window_y_offset;
        } else {
            ndc_off[0] += 2.0f * wo.window_x_offset / targets.px_w;
            ndc_off[1] += 2.0f * wo.window_y_offset / targets.px_h;
        }
    }
    if (vte.vport_z_scale_ena) {
        vp.minDepth = std::clamp(zo, 0.0f, 1.0f);
        vp.maxDepth = std::clamp(zo + zs, 0.0f, 1.0f);
    }
    const auto sc_tl = Reg<reg::PA_SC_WINDOW_SCISSOR_TL>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL);
    const auto sc_br = Reg<reg::PA_SC_WINDOW_SCISSOR_BR>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR);
    VkRect2D scissor;
    int32_t sx0 = int32_t(sc_tl.tl_x), sy0 = int32_t(sc_tl.tl_y), sx1 = int32_t(sc_br.br_x), sy1 = int32_t(sc_br.br_y);
    if (mode.vtx_window_offset_enable && !sc_tl.window_offset_disable) {
        const auto wo = Reg<reg::PA_SC_WINDOW_OFFSET>(XE_GPU_REG_PA_SC_WINDOW_OFFSET);
        sx0 += wo.window_x_offset; sx1 += wo.window_x_offset; sy0 += wo.window_y_offset; sy1 += wo.window_y_offset;
    }
    sx0 = std::clamp<int32_t>(sx0, 0, targets.px_w);
    sy0 = std::clamp<int32_t>(sy0, 0, targets.px_h);
    sx1 = std::clamp<int32_t>(sx1, sx0, targets.px_w);
    sy1 = std::clamp<int32_t>(sy1, sy0, targets.px_h);
    scissor = {{int32_t(sx0 * targets.sx), int32_t(sy0 * targets.sy)}, {uint32_t((sx1 - sx0) * targets.sx), uint32_t((sy1 - sy0) * targets.sy)}};
    vp.x *= targets.sx; vp.width *= targets.sx; vp.y *= targets.sy; vp.height *= targets.sy;

    // Constants.
    VkDeviceSize ubo_off;
    auto* sys = reinterpret_cast<SystemConstants*>(RingAlloc(sizeof(SystemConstants), 256, &ubo_off));
    // Only what the shaders read is written: the whole block is 10 KB, 25 MB a frame in a town.
    CopyFloatConstants(sys, *vs->shader, 0);
    CopyFloatConstants(sys, *ps->shader, kFloatConstantsPerStage);
    memcpy(sys->bool_constants, &g_regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031], sizeof(sys->bool_constants));
    memcpy(sys->loop_constants, &g_regs[XE_GPU_REG_SHADER_CONSTANT_LOOP_00], sizeof(sys->loop_constants));
    for (int i = 0; i < 3; ++i) { sys->ndc_scale[i] = ndc_scale[i]; sys->ndc_offset[i] = ndc_off[i]; }
    sys->ndc_scale[3] = 1.0f;
    sys->ndc_offset[3] = 0.0f;
    const auto cc = Reg<reg::RB_COLORCONTROL>(XE_GPU_REG_RB_COLORCONTROL);
    sys->flags[0] = (cc.alpha_test_enable ? 0x100u : 0u) | uint32_t(cc.alpha_func);
    sys->flags[1] = sys->flags[2] = sys->flags[3] = 0;
    if (Reg<reg::SQ_PROGRAM_CNTL>(XE_GPU_REG_SQ_PROGRAM_CNTL).param_gen) {
        sys->flags[0] |= 0x200u | (uint32_t(Reg<reg::SQ_CONTEXT_MISC>(XE_GPU_REG_SQ_CONTEXT_MISC).param_gen_pos) << 16);
        if (mode.vtx_window_offset_enable) {
            const auto wo = Reg<reg::PA_SC_WINDOW_OFFSET>(XE_GPU_REG_PA_SC_WINDOW_OFFSET);
            sys->flags[1] = uint32_t(int32_t(wo.window_x_offset));
            sys->flags[2] = uint32_t(int32_t(wo.window_y_offset));
        }
        sys->flags[3] = targets.sx | (targets.sy << 8);
    }
    sys->alpha_ref[0] = F32(g_regs[XE_GPU_REG_RB_ALPHA_REF]);
    sys->alpha_ref[1] = sys->alpha_ref[2] = sys->alpha_ref[3] = 0.0f;
    // Vertex buffers: each fetch constant the vertex shader reads is copied (endian swapped) into the frame ring.
    for (const auto& vb : vs->shader->vertex_bindings()) {
        xenos::xe_gpu_vertex_fetch_t vf;
        memcpy(&vf, &g_regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + vb.fetch_constant * 2], sizeof(vf));
        if (vf.type != xenos::FetchConstantType::kVertex || !vf.size) continue;
        const uint32_t base = GpuAddr(vf.address * 4);
        const uint64_t range = (uint64_t(vf.address) << 32) | (uint64_t(vf.size) << 2) | uint64_t(vf.endian);
        auto upload = g_vertex_uploads.find(range);
        if (upload == g_vertex_uploads.end()) {
            VkDeviceSize at;
            uint8_t* dst = RingAlloc(vf.size * 4ull, 16, &at);  // may flush the ring, which empties g_vertex_uploads
            const Timed timed{g_stats.vertices};
            g_stats.vertex_bytes += vf.size * 4ull;
            CopySwapped(dst, Ptr<uint8_t>(base), vf.size, vf.endian);
            g_largest_vertex_upload = std::max(g_largest_vertex_upload, uint32_t(vf.size) * 4);
            upload = g_vertex_uploads.emplace(range, VertexUpload{at, g_verify_vertices ? HashWords(Ptr<uint32_t>(base), vf.size) : 0}).first;
        } else if (g_verify_vertices) {
            ++g_vertex_reuses;
            if (upload->second.source_hash != HashWords(Ptr<uint32_t>(base), vf.size) && g_stale_vertex_reuses++ < 20)
                fprintf(stderr, "[tov] stale vertex reuse: frame %llu address %08x %u bytes\n", (unsigned long long)g_frame_counter, unsigned(vf.address) * 4, unsigned(vf.size) * 4);
        }
        const VkDeviceSize off = upload->second.offset;
        const uint8_t* dst = g_frames[g_frame].ring.map + off;  // read only by the trace below
        if (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
            fprintf(stderr, "[vb f150] fc %u addr %08x size %u endian %u:", vb.fetch_constant, vf.address * 4, unsigned(vf.size), unsigned(vf.endian));
            for (uint32_t w = 0; w < std::min<uint32_t>(vf.size, 96); ++w) { float fl; memcpy(&fl, dst + 4 * w, 4); fprintf(stderr, " %g", fl); }
            fprintf(stderr, "\n");
            fprintf(stderr, "[consts f150] c0 %g %g %g %g | c1 %g %g %g %g | c2 %g %g %g %g | c3 %g %g %g %g\n",
                    F32(g_regs[0x4000]), F32(g_regs[0x4001]), F32(g_regs[0x4002]), F32(g_regs[0x4003]), F32(g_regs[0x4004]), F32(g_regs[0x4005]), F32(g_regs[0x4006]), F32(g_regs[0x4007]),
                    F32(g_regs[0x4008]), F32(g_regs[0x4009]), F32(g_regs[0x400a]), F32(g_regs[0x400b]), F32(g_regs[0x400c]), F32(g_regs[0x400d]), F32(g_regs[0x400e]), F32(g_regs[0x400f]));
        }
        sys = reinterpret_cast<SystemConstants*>(g_frames[g_frame].ring.map + ubo_off);  // ring may have been flushed
        sys->vertex_fetch[vb.fetch_constant][0] = vf.address;
        sys->vertex_fetch[vb.fetch_constant][1] = vf.size;
        sys->vertex_fetch[vb.fetch_constant][2] = uint32_t(off / 4);
    }

    // Indices.
    VkDeviceSize idx_off = 0;
    uint32_t draw_count = num_indices;
    bool indexed = index != nullptr;
    VkIndexType idx_type = VK_INDEX_TYPE_UINT16;
    if (indexed && !quad && !index->is_32bit) {
        const uint32_t base = GpuAddr(index->guest_base);
        const uint32_t n = std::min(num_indices, index->length / 2);
        uint16_t* dst = reinterpret_cast<uint16_t*>(RingAlloc(num_indices * 2ull, 4, &idx_off));
        const uint16_t reset = key.restart ? uint16_t(g_regs[XE_GPU_REG_VGT_MULTI_PRIM_IB_RESET_INDX]) : uint16_t(0xFFFF);
        CopyIndices16(dst, Ptr<uint8_t>(base), base, n, uint32_t(index->endian), reset);
        std::fill(dst + n, dst + num_indices, uint16_t(0));
        sys = reinterpret_cast<SystemConstants*>(g_frames[g_frame].ring.map + ubo_off);
    } else if (indexed || quad) {
        // 32-bit indices, and quad lists, which become triangle lists.
        static std::vector<uint32_t> src, out;
        src.assign(num_indices, 0);
        if (indexed) {
            const uint32_t base = GpuAddr(index->guest_base);
            const uint32_t n = std::min(num_indices, index->length / (index->is_32bit ? 4u : 2u));
            if (index->is_32bit) {
                CopySwapped(reinterpret_cast<uint8_t*>(src.data()), Ptr<uint8_t>(base), n, xenos::Endian(index->endian));
            } else {
                static std::vector<uint16_t> halves;
                halves.resize(n);
                CopyIndices16(halves.data(), Ptr<uint8_t>(base), base, n, uint32_t(index->endian), 0xFFFF);
                std::copy(halves.begin(), halves.end(), src.begin());
            }
        } else {
            for (uint32_t i = 0; i < num_indices; ++i) src[i] = i;
        }
        if (key.restart && index) {  // Vulkan restarts a 32-bit strip on 0xFFFFFFFF only
            const uint32_t reset = g_regs[XE_GPU_REG_VGT_MULTI_PRIM_IB_RESET_INDX] & (index->is_32bit ? 0xFFFFFFFFu : 0xFFFFu);
            for (auto& v : src)
                if (v == reset) v = 0xFFFFFFFFu;
        }
        if (quad) {
            out.clear();
            for (uint32_t q = 0; q + 3 < num_indices; q += 4) {
                const uint32_t a = src[q], b = src[q + 1], c = src[q + 2], d = src[q + 3];
                out.insert(out.end(), {a, b, c, a, c, d});
            }
        }
        const std::vector<uint32_t>& list = quad ? out : src;
        idx_type = VK_INDEX_TYPE_UINT32;
        draw_count = uint32_t(list.size());
        uint8_t* dst = RingAlloc(list.size() * 4ull, 4, &idx_off);
        memcpy(dst, list.data(), list.size() * 4);
        indexed = true;
        sys = reinterpret_cast<SystemConstants*>(g_frames[g_frame].ring.map + ubo_off);
    }
    (void)sys;

    // Descriptor set 1 (textures).
    VkDescriptorSet set1 = VK_NULL_HANDLE;
    if (!bound.empty()) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = g_frames[g_frame].sampler_pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &g_set1_layout;
        if (vkAllocateDescriptorSets(g_dev, &ai, &set1) != VK_SUCCESS) { static int w = 0; if (w++ < 3) fprintf(stderr, "[tov] texture descriptor pool exhausted, draw dropped\n"); return; }
        static std::vector<VkDescriptorImageInfo> infos;
        static std::vector<VkWriteDescriptorSet> writes;
        infos.resize(bound.size());
        writes.resize(bound.size());
        for (size_t i = 0; i < bound.size(); ++i) {
            infos[i] = {bound[i].second.sampler, bound[i].second.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = set1;
            writes[i].dstBinding = bound[i].first;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &infos[i];
        }
        vkUpdateDescriptorSets(g_dev, uint32_t(writes.size()), writes.data(), 0, nullptr);
    }

    VkCommandBuffer cmd = Cmd();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    const float blend_const[4] = {F32(g_regs[XE_GPU_REG_RB_BLEND_RED]), F32(g_regs[XE_GPU_REG_RB_BLEND_GREEN]), F32(g_regs[XE_GPU_REG_RB_BLEND_BLUE]),
                                  F32(g_regs[XE_GPU_REG_RB_BLEND_ALPHA])};
    vkCmdSetBlendConstants(cmd, blend_const);
    // Polygon offset (PA_SU_POLY_OFFSET_*): the title draws decals (eyes, brows, mouths of the battle models) in the plane of the skin and
    // relies on it to win the depth test. As Xenia does, the front face's offset is preferred, then the back face's; points and lines use
    // the front offset when poly_offset_para_enable is set. The host depth is a 32-bit float, so the constant factor counts float32 ULPs:
    // one float24 ULP (2^-21 in the worst range) is 8 of them; the slope scale is in 1/16 of the guest's unit.
    {
        float scale = 0.0f, offset = 0.0f;
        const bool polygonal = topology != VK_PRIMITIVE_TOPOLOGY_POINT_LIST && topology != VK_PRIMITIVE_TOPOLOGY_LINE_LIST && topology != VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        const auto m = Reg<reg::PA_SU_SC_MODE_CNTL>(XE_GPU_REG_PA_SU_SC_MODE_CNTL);
        if (polygonal) {
            if (m.poly_offset_front_enable && !m.cull_front) {
                scale = F32(g_regs[XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE]);
                offset = F32(g_regs[XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET]);
            }
            if (m.poly_offset_back_enable && !m.cull_back && !scale && !offset) {
                scale = F32(g_regs[XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE]);
                offset = F32(g_regs[XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET]);
            }
        } else if (m.poly_offset_para_enable) {
            scale = F32(g_regs[XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE]);
            offset = F32(g_regs[XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET]);
        }
        const float constant = std::copysign(std::ceil(std::fabs(offset) * float(1 << 21)) * 8.0f, offset);
        const float slope = scale * (1.0f / 16.0f);
        static const bool trace_offset = getenv("TOV_GPU_TRACE") != nullptr;
        if (trace_offset && (scale || offset) && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
            fprintf(stderr, "[polyoffset f%llu] scale %g offset %g -> slope %g constant %g\n", (unsigned long long)g_frame_counter, scale, offset, slope, constant);
        vkCmdSetDepthBias(cmd, constant + tweak_bias_c, 0.0f, slope + tweak_bias_s);
    }
    if (rect && Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
        fprintf(stderr, "[rbctl f%llu] colorcontrol %08x depthcontrol %08x modecontrol %08x colorinfo0 %08x surface %08x blendctl0 %08x scmode %08x clip %08x\n", (unsigned long long)g_frame_counter,
                g_regs[XE_GPU_REG_RB_COLORCONTROL], g_regs[XE_GPU_REG_RB_DEPTHCONTROL], g_regs[XE_GPU_REG_RB_MODECONTROL], g_regs[XE_GPU_REG_RB_COLOR_INFO],
                g_regs[XE_GPU_REG_RB_SURFACE_INFO], g_regs[XE_GPU_REG_RB_BLENDCONTROL0], g_regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL], g_regs[XE_GPU_REG_PA_CL_CLIP_CNTL]);
    if (rect && Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
        fprintf(stderr, "[vte f%llu] x_ena %u y_ena %u z_ena %u xs %g xo %g ys %g yo %g px %ux%u\n", (unsigned long long)g_frame_counter, unsigned(vte.vport_x_scale_ena), unsigned(vte.vport_y_scale_ena),
                unsigned(vte.vport_z_scale_ena), xs, xo, ys, yo, targets.px_w, targets.px_h);
    if (rect && Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
        fprintf(stderr, "[blendconst f%llu] %g %g %g %g\n", (unsigned long long)g_frame_counter, blend_const[0], blend_const[1], blend_const[2], blend_const[3]);
    const auto sr = Reg<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK);
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, sr.stencilref);
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, sr.stencilmask);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, sr.stencilwritemask);
    static const bool trace = getenv("TOV_GPU_TRACE") != nullptr;
    if (trace && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
        fprintf(stderr, "[draw f%llu] rt0 base %u pitch %u fmt %u msaa %u | ", (unsigned long long)g_frame_counter, targets.color_key[0].base, targets.color_key[0].pitch,
                targets.color_key[0].format, targets.color_key[0].msaa);
    if (trace && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
        fprintf(stderr, "[draw f%llu #%u] vs %016llx ps %016llx prim %u n %u idx %d rt %ux%u written %x viewport %.0f,%.0f %.0fx%.0f z %.2f-%.2f scissor %d,%d %ux%u cull %u blend0 %u mask %x depth %d/%d func %u cmask %08x samplers %zu src %u dst %u pgen %u\n",
                (unsigned long long)g_frame_counter, draw_no, (unsigned long long)vs->hash, (unsigned long long)ps->hash, prim_type, num_indices, index ? 1 : 0, targets.w, targets.h,
                written, vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth, scissor.offset.x, scissor.offset.y, scissor.extent.width, scissor.extent.height, key.cull,
                key.blend[0][0], key.write_mask[0], key.depth_test, key.depth_write, key.depth_func, g_regs[XE_GPU_REG_RB_COLOR_MASK], bound.size(), key.blend[0][1], key.blend[0][2], unsigned(Reg<reg::SQ_PROGRAM_CNTL>(XE_GPU_REG_SQ_PROGRAM_CNTL).param_gen));
    if (trace && rect && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
        fprintf(stderr, "[rect f%llu] ps c0 %g %g %g %g c1 %g %g %g %g blend src %u dst %u fn %u\n", (unsigned long long)g_frame_counter,
                F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X]), F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 1]), F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 2]),
                F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 3]), F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 4]), F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 5]),
                F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 6]), F32(g_regs[XE_GPU_REG_SHADER_CONSTANT_256_X + 7]), key.blend[0][1], key.blend[0][2], key.blend[0][3]);
    if (trace && rect && ps->samplers.empty() && vs->hash == 0xd586ad25909212f7ull && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
        xenos::xe_gpu_vertex_fetch_t vf;
        memcpy(&vf, &g_regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + 2 * 95], sizeof(vf));
        fprintf(stderr, "[rectvb f%llu] size %u:", (unsigned long long)g_frame_counter, unsigned(vf.size));
        for (uint32_t i = 0; i < std::min<uint32_t>(vf.size, 24); ++i) {
            uint32_t raw = xenos::GpuSwap(__builtin_bswap32(Load32(GpuAddr(vf.address * 4) + 4 * i)), vf.endian);
            float f; memcpy(&f, &raw, 4);
            fprintf(stderr, " %g", f);
        }
        fprintf(stderr, "\n");
    }
    const uint32_t dyn_off = uint32_t(ubo_off);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeline_layout, 0, 1, &g_frames[g_frame].set0, 1, &dyn_off);
    if (set1) vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipeline_layout, 1, 1, &set1, 0, nullptr);
    const int32_t vertex_offset = int32_t(g_regs[XE_GPU_REG_VGT_INDX_OFFSET]);
    if (indexed) {
        vkCmdBindIndexBuffer(cmd, g_frames[g_frame].ring.buffer, idx_off, idx_type);
        vkCmdDrawIndexed(cmd, draw_count, 1, 0, vertex_offset, 0);
    } else {
        vkCmdDraw(cmd, draw_count, 1, uint32_t(vertex_offset), 0);
    }
    ClearAliasedTargets(rect && ps->samplers.empty() && !depth_only, targets);
}

void InvalidateVertexUploads(uint32_t address, uint32_t bytes) {
    if (!bytes) return;
    const uint32_t lo = address & 0x1FFFFFFF, hi = lo + bytes;
    const uint32_t from = lo > g_largest_vertex_upload ? lo - g_largest_vertex_upload : 0;
    for (auto it = g_vertex_uploads.lower_bound(uint64_t(from / 4) << 32); it != g_vertex_uploads.end();) {
        const uint32_t start = uint32_t(it->first >> 32) * 4, size = uint32_t((it->first >> 2) & 0x3FFFFFFF) * 4;
        if (start >= hi) break;
        it = start + size > lo ? g_vertex_uploads.erase(it) : std::next(it);
    }
}

void Resolve() {
    const Timed timed{g_stats.resolve};
    if (!Init()) return;
    BeginFrame();
    const auto ctl = Reg<reg::RB_COPY_CONTROL>(XE_GPU_REG_RB_COPY_CONTROL);
    const auto surf = Reg<reg::RB_SURFACE_INFO>(XE_GPU_REG_RB_SURFACE_INFO);
    // Resolve rectangle from the three vertices of fetch constant 0 (a rectangle list).
    xenos::xe_gpu_vertex_fetch_t vf;
    memcpy(&vf, &g_regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], sizeof(vf));
    if (vf.type != xenos::FetchConstantType::kVertex || vf.size < 6) return;
    float v[6];
    for (int i = 0; i < 6; ++i) {
        uint32_t raw = xenos::GpuSwap(__builtin_bswap32(Load32(GpuAddr(vf.address * 4) + 4 * i)), vf.endian);
        memcpy(&v[i], &raw, 4);
    }
    const auto vtx = Reg<reg::PA_SU_VTX_CNTL>(XE_GPU_REG_PA_SU_VTX_CNTL);
    const float half = vtx.pix_center == xenos::PixelCenter::kD3DZero ? 0.5f : 0.0f;
    auto fixed = [&](float f) { return int32_t(std::lrintf((f + half) * 256.0f)); };
    int32_t x0 = std::min({fixed(v[0]), fixed(v[2]), fixed(v[4])}), y0 = std::min({fixed(v[1]), fixed(v[3]), fixed(v[5])});
    int32_t x1 = std::max({fixed(v[0]), fixed(v[2]), fixed(v[4])}), y1 = std::max({fixed(v[1]), fixed(v[3]), fixed(v[5])});
    x0 = (x0 + 127) >> 8; y0 = (y0 + 127) >> 8; x1 = (x1 + 127) >> 8; y1 = (y1 + 127) >> 8;
    const auto mode = Reg<reg::PA_SU_SC_MODE_CNTL>(XE_GPU_REG_PA_SU_SC_MODE_CNTL);
    if (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
        const auto wo = Reg<reg::PA_SC_WINDOW_OFFSET>(XE_GPU_REG_PA_SC_WINDOW_OFFSET);
        const auto tl = Reg<reg::PA_SC_WINDOW_SCISSOR_TL>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL);
        const auto br = Reg<reg::PA_SC_WINDOW_SCISSOR_BR>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR);
        fprintf(stderr, "[resolve raw f%llu] verts %g,%g %g,%g %g,%g -> %d,%d %d,%d; winoff en %u %d,%d (disable %u); scissor %d,%d..%d,%d\n", (unsigned long long)g_frame_counter,
                v[0], v[1], v[2], v[3], v[4], v[5], x0, y0, x1, y1, unsigned(mode.vtx_window_offset_enable), int(wo.window_x_offset), int(wo.window_y_offset),
                unsigned(tl.window_offset_disable), int(tl.tl_x), int(tl.tl_y), int(br.br_x), int(br.br_y));
    }
    // The vertices are in screen coordinates, as is the window scissor; the window offset moves screen to EDRAM-local
    // coordinates (predicated tiling renders the right tile of the screen at local x = screen x - 576).
    const auto sc_tl = Reg<reg::PA_SC_WINDOW_SCISSOR_TL>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL);
    const auto sc_br = Reg<reg::PA_SC_WINDOW_SCISSOR_BR>(XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR);
    x0 = std::clamp<int32_t>(x0, sc_tl.tl_x, sc_br.br_x); x1 = std::clamp<int32_t>(x1, sc_tl.tl_x, sc_br.br_x);
    y0 = std::clamp<int32_t>(y0, sc_tl.tl_y, sc_br.br_y); y1 = std::clamp<int32_t>(y1, sc_tl.tl_y, sc_br.br_y);
    int32_t off_x = 0, off_y = 0;
    if (mode.vtx_window_offset_enable) {
        const auto wo = Reg<reg::PA_SC_WINDOW_OFFSET>(XE_GPU_REG_PA_SC_WINDOW_OFFSET);
        off_x = wo.window_x_offset; off_y = wo.window_y_offset;
    }
    x0 &= ~7; y0 &= ~7; x1 = (x1 + 7) & ~7; y1 = (y1 + 7) & ~7;
    const int32_t pitch_aligned = int32_t(surf.surface_pitch & ~7u);
    x1 = std::min(x1, pitch_aligned - off_x);
    if (x0 >= x1 || y0 >= y1) return;
    const uint32_t width = uint32_t(x1 - x0), height = uint32_t(y1 - y0);
    const uint32_t pitch = std::max<uint32_t>(surf.surface_pitch, 8);
    const bool is_depth = ctl.copy_src_select >= 4;
    if (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2) {
        const auto ci = Reg<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[ctl.copy_src_select & 3]);
        fprintf(stderr, "[resolve f%llu] src %u rt base %u pitch %u fmt %u msaa %u rect %d,%d %ux%u dest %08x colorclear %u depthclear %u cmd %u destpitch %u destheight %u destfmt %u\n", (unsigned long long)g_frame_counter,
                unsigned(ctl.copy_src_select), unsigned(ci.color_base), pitch, unsigned(ci.color_format), unsigned(surf.msaa_samples), x0, y0, width, height,
                g_regs[XE_GPU_REG_RB_COPY_DEST_BASE] & 0x1FFFFFFF, unsigned(ctl.color_clear_enable), unsigned(ctl.depth_clear_enable), unsigned(ctl.copy_command),
                unsigned(Reg<reg::RB_COPY_DEST_PITCH>(XE_GPU_REG_RB_COPY_DEST_PITCH).copy_dest_pitch), unsigned(Reg<reg::RB_COPY_DEST_PITCH>(XE_GPU_REG_RB_COPY_DEST_PITCH).copy_dest_height),
                unsigned(Reg<reg::RB_COPY_DEST_INFO>(XE_GPU_REG_RB_COPY_DEST_INFO).copy_dest_format));
    }
    const uint32_t target_height = TargetHeight();

    const uint32_t dest_reg = g_regs[XE_GPU_REG_RB_COPY_DEST_BASE] & 0x1FFFFFFF;
    // The destination address is that of the window scissor's top-left corner inside a tiled (32x32, 4 bytes/pixel)
    // surface of copy_dest_pitch x copy_dest_height: tiles of one surface arrive as several resolves, each into its part.
    const auto dp = Reg<reg::RB_COPY_DEST_PITCH>(XE_GPU_REG_RB_COPY_DEST_PITCH);
    // A copy narrower than the destination pitch is a part of a wider surface whose origin lies before the base address
    // (the tile at the scissor corner); a copy as wide as the pitch is a surface of its own, based at the address itself.
    const bool part = dp.copy_dest_pitch > uint32_t(x1 - x0) && dest_reg >= (((sc_tl.tl_y >> 5) * ((dp.copy_dest_pitch + 31) / 32) + (sc_tl.tl_x >> 5)) * 4096);
    const int32_t corner_x = part ? 0 : int32_t(sc_tl.tl_x), corner_y = part ? 0 : int32_t(sc_tl.tl_y);
    const uint32_t surf_w = std::max<uint32_t>(dp.copy_dest_pitch, uint32_t(x1 - corner_x));
    const uint32_t surf_h = std::max<uint32_t>(dp.copy_dest_height, uint32_t(y1 - corner_y));
    const uint32_t tiles_per_row = (surf_w + 31) / 32;
    const uint32_t tile_offset = part ? ((sc_tl.tl_y >> 5) * tiles_per_row + (sc_tl.tl_x >> 5)) * 4096 : 0;
    const uint32_t dest = dest_reg - tile_offset;

    if (!is_depth && (ctl.copy_command == xenos::CopyCommand::kRaw || ctl.copy_command == xenos::CopyCommand::kConvert)) {
        const auto ci = Reg<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[ctl.copy_src_select]);
        const RtKey key = MakeKey(uint32_t(ci.color_base | (ci.color_base_bit_11 << 11)), pitch, uint32_t(ci.color_format), uint32_t(surf.msaa_samples));
        const SampleScale ss = MsaaScale(uint32_t(surf.msaa_samples));
        Image& src = ColorRt(key, target_height * ss.y);
        // The EDRAM is not emulated: a surface that nothing was drawn to under this layout (base, pitch, MSAA) holds, on the
        // console, whatever another layout left there; copying our empty image would wipe a good earlier copy.
        const auto owner = g_edram_owner.find(key.base);
        if (!src.written || owner == g_edram_owner.end() || owner->second.pitch != key.pitch || owner->second.format != key.format) {
            static std::set<uint32_t> warned;
            if (warned.insert(dest).second || (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2))
                fprintf(stderr, "[tov] resolve to 0x%08x skipped: nothing was drawn to rt base %u pitch %u msaa %u (written %d)\n", dest, key.base, key.pitch, key.msaa, int(src.written));
        } else {
        if (Tracing() && g_frame_counter >= TraceFrame() && g_frame_counter < TraceFrame() + 2)
            fprintf(stderr, "[tov] resolve to 0x%08x executed from rt base %u pitch %u msaa %u (owner pitch %u msaa %u)\n", dest, key.base, key.pitch, key.msaa, owner->second.pitch, owner->second.msaa);
        Image& dst = [&]() -> Image& {
            auto it = g_resolved.find(dest);
            if (it != g_resolved.end() && it->second.width == surf_w && it->second.height == surf_h && it->second.format == src.format) return it->second;
            if (it != g_resolved.end()) {
                EndRendering();
                g_frames[g_frame].retired.push_back(it->second);
                g_resolved.erase(it);
            }
            Image img = CreateImage(src.format, surf_w, surf_h, 1,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, false, VK_IMAGE_VIEW_TYPE_2D,
                                    VK_IMAGE_ASPECT_COLOR_BIT);
            return g_resolved.emplace(dest, img).first->second;
        }();
        EndRendering();
        Barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        Barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[0] = {int32_t((x0 + off_x) * ss.x), int32_t((y0 + off_y) * ss.y), 0};
        blit.srcOffsets[1] = {int32_t((x1 + off_x) * ss.x), int32_t((y1 + off_y) * ss.y), 1};
        blit.dstOffsets[0] = {x0 - corner_x, y0 - corner_y, 0};
        blit.dstOffsets[1] = {x1 - corner_x, y1 - corner_y, 1};
        vkCmdBlitImage(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, (ss.x > 1 || ss.y > 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        Barrier(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        g_last_resolved = dest;
        }
    }

    // A depth resolve keeps the depth aspect in a depth image that shaders sample like a texture (fog, depth of field).
    if (is_depth && (ctl.copy_command == xenos::CopyCommand::kRaw || ctl.copy_command == xenos::CopyCommand::kConvert)) {
        const auto di = Reg<reg::RB_DEPTH_INFO>(XE_GPU_REG_RB_DEPTH_INFO);
        const RtKey key = MakeKey(uint32_t(di.depth_base | (di.depth_base_bit_11 << 11)), pitch, uint32_t(di.depth_format), uint32_t(surf.msaa_samples));
        const SampleScale ss = MsaaScale(uint32_t(surf.msaa_samples));
        auto sit = g_depth_rts.find(key);
        if (sit != g_depth_rts.end() && sit->second.height >= target_height * ss.y) {
            Image& src = sit->second;
            Image& dst = [&]() -> Image& {
                auto it = g_resolved.find(dest);
                if (it != g_resolved.end() && it->second.width == surf_w && it->second.height == surf_h && it->second.format == g_depth_format) return it->second;
                if (it != g_resolved.end()) {
                    EndRendering();
                    g_frames[g_frame].retired.push_back(it->second);
                    g_resolved.erase(it);
                }
                Image img = CreateImage(g_depth_format, surf_w, surf_h, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false, VK_IMAGE_VIEW_TYPE_2D,
                                        VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
                // Sampling needs a view of one aspect.
                vkDestroyImageView(g_dev, img.view, nullptr);
                VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                vi.image = img.image;
                vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                vi.format = g_depth_format;
                vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                VK_CHECK(vkCreateImageView(g_dev, &vi, nullptr, &img.view));
                return g_resolved.emplace(dest, img).first->second;
            }();
            EndRendering();
            Barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            Barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            blit.srcOffsets[0] = {int32_t((x0 + off_x) * ss.x), int32_t((y0 + off_y) * ss.y), 0};
            blit.srcOffsets[1] = {int32_t((x1 + off_x) * ss.x), int32_t((y1 + off_y) * ss.y), 1};
            blit.dstOffsets[0] = {x0 - corner_x, y0 - corner_y, 0};
            blit.dstOffsets[1] = {x1 - corner_x, y1 - corner_y, 1};
            vkCmdBlitImage(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
            Barrier(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }

    // Clears performed together with the copy.
    if (ctl.color_clear_enable || ctl.depth_clear_enable) {
        TargetSet t;
        const SampleScale cs = MsaaScale(uint32_t(surf.msaa_samples));
        t.sx = cs.x; t.sy = cs.y;
        t.w = pitch * cs.x;
        t.h = target_height * cs.y;
        uint32_t color_clear_rt = ctl.copy_src_select < 4 ? ctl.copy_src_select : 0;
        if (ctl.color_clear_enable && !is_depth) {
            const auto ci = Reg<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[color_clear_rt]);
            const RtKey key = MakeKey(uint32_t(ci.color_base | (ci.color_base_bit_11 << 11)), pitch, uint32_t(ci.color_format), uint32_t(surf.msaa_samples));
            t.color[color_clear_rt] = &ColorRt(key, t.h);
            t.color[color_clear_rt]->written = true;
            g_edram_owner[key.base] = key;
        }
        if (ctl.depth_clear_enable) {
            const auto di = Reg<reg::RB_DEPTH_INFO>(XE_GPU_REG_RB_DEPTH_INFO);
            const RtKey key = MakeKey(uint32_t(di.depth_base | (di.depth_base_bit_11 << 11)), pitch, uint32_t(di.depth_format), uint32_t(surf.msaa_samples));
            t.depth = &DepthRt(key, t.h);
        }
        for (Image* c : t.color) if (c) { t.w = std::min(t.w, c->width); t.h = std::min(t.h, c->height); }
        if (t.depth) { t.w = std::min(t.w, t.depth->width); t.h = std::min(t.h, t.depth->height); }
        EnsureRendering(t);
        VkClearAttachment ca[2] = {};
        uint32_t n = 0;
        if (t.color[color_clear_rt] && ctl.color_clear_enable) {
            const uint32_t c = g_regs[XE_GPU_REG_RB_COLOR_CLEAR];
            ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            ca[n].colorAttachment = color_clear_rt;
            ca[n].clearValue.color = {{((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f, ((c >> 24) & 0xFF) / 255.0f}};
            ++n;
        }
        if (t.depth && ctl.depth_clear_enable) {
            const uint32_t d = g_regs[XE_GPU_REG_RB_DEPTH_CLEAR];
            ca[n].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            ca[n].clearValue.depthStencil = {(d >> 8) / 16777215.0f, d & 0xFF};
            ++n;
        }
        VkClearRect rect{{{int32_t((x0 + off_x) * cs.x), int32_t((y0 + off_y) * cs.y)}, {width * cs.x, height * cs.y}}, 0, 1};
        if (n) vkCmdClearAttachments(Cmd(), n, ca, 1, &rect);
    }
}

uint64_t FrameCounter() { return g_frame_counter; }

// TOV_KEY_REQUEST=<file>: its lines are SDL key names ("F1", "Down", "Return"); the file is read and deleted, and each key
// is pressed and released through SDL's event queue, as typed in the window; "+M" only presses it (the game reads its
// controller between frames, so a key must be held for it to see it) and "-M" releases it. For tests: synthetic X11 keys
// do not reach SDL.
void PushRequestedKeys() {
    static const char* path = getenv("TOV_KEY_REQUEST");
    if (!path) return;
    FILE* f = fopen(path, "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        const char held = line[0] == '+' || line[0] == '-' ? line[0] : 0;
        const SDL_Scancode code = SDL_GetScancodeFromName(line + (held != 0));
        if (code == SDL_SCANCODE_UNKNOWN) continue;
        SDL_Event key{};
        key.key.windowID = SDL_GetWindowID(g_window);
        key.key.scancode = code;
        key.key.key = SDL_GetKeyFromScancode(code, SDL_KMOD_NONE, false);
        for (const bool down : {true, false}) {
            if (held && down != (held == '+')) continue;
            key.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
            key.key.down = down;
            SDL_PushEvent(&key);
        }
    }
    fclose(f);
    remove(path);
}

void Swap(uint32_t front_phys, uint32_t, uint32_t) {
    g_stats.EndFrame();
    const Timed timed_swap{g_stats.swap};
    if (!Init()) return;
    // Pump window events; closing the window ends the process. F11 toggles fullscreen.
    PushRequestedKeys();
    bool resized = false;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        const bool menu = menu::OnEvent(ev);
        input::OnEvent(ev);
        if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) _exit(0);
        // Wayland never reports the swapchain out of date on a resize, so follow the window's size event.
        if (ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) resized = true;
        if (!menu && ev.type == SDL_EVENT_KEY_DOWN && ev.key.scancode == SDL_SCANCODE_F11 && !ev.key.repeat)
            SDL_SetWindowFullscreen(g_window, !(SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN));
    }
    if (resized || g_sc_vsync != settings::vsync) {
        vkDeviceWaitIdle(g_dev);
        CreateSwapchain();
    }
    BeginFrame();
    EndRendering();
    Frame& f = g_frames[g_frame];
    auto it = g_resolved.find(front_phys & 0x1FFFFFFF);
    if (it == g_resolved.end()) it = g_resolved.find(g_last_resolved);
    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(g_dev, g_swapchain, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        // Nothing was acquired; recreate the swapchain and skip this frame.
        FlushAndWait();
        vkDeviceWaitIdle(g_dev);
        CreateSwapchain();
        return;
    }
    if (r != VK_SUBOPTIMAL_KHR) VK_CHECK(r);  // suboptimal: draw it, recreate after presenting
    VkImage sc = g_sc_images[index];
    auto sc_barrier = [&](VkImageLayout from, VkImageLayout to) {
        VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.oldLayout = from;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = sc;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.imageMemoryBarrierCount = 1;
        d.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(Cmd(), &d);
    };
    sc_barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    static const char* shot_path = getenv("TOV_SCREENSHOT");
    static const uint64_t shot_frame = getenv("TOV_SCREENSHOT_FRAME") ? strtoull(getenv("TOV_SCREENSHOT_FRAME"), nullptr, 10) : 120;
    // TOV_SCREENSHOT_EVERY=N also captures every N-th frame from TOV_SCREENSHOT_FRAME on; a "%u" in the path takes the frame number.
    static const uint64_t shot_every = getenv("TOV_SCREENSHOT_EVERY") ? strtoull(getenv("TOV_SCREENSHOT_EVERY"), nullptr, 10) : 0;
    // TOV_SCREENSHOT_REQUEST=<file>: creating that file captures the next frame (the file is deleted), for steering a running game by hand.
    static const char* shot_request = getenv("TOV_SCREENSHOT_REQUEST");
    const bool requested = shot_path && shot_request && access(shot_request, F_OK) == 0 && unlink(shot_request) == 0;
    static const char* trace_request = getenv("TOV_GPU_TRACE_REQUEST");
    if (trace_request && access(trace_request, F_OK) == 0 && unlink(trace_request) == 0) g_trace_override = g_frame_counter + 1;
    // TOV_GPU_SWAP_SLEEP_MS=N with TOV_GPU_SWAP_SLEEP_EVERY=M: every M-th presented frame the command processor sleeps N ms, the delay of a screenshot without
    // its readback and file write (to tell a slow command processor from the capture itself).
    static const uint64_t sleep_ms = getenv("TOV_GPU_SWAP_SLEEP_MS") ? strtoull(getenv("TOV_GPU_SWAP_SLEEP_MS"), nullptr, 10) : 0;
    static const uint64_t sleep_every = getenv("TOV_GPU_SWAP_SLEEP_EVERY") ? strtoull(getenv("TOV_GPU_SWAP_SLEEP_EVERY"), nullptr, 10) : 60;
    static const bool burn = getenv("TOV_GPU_SWAP_SLEEP_BURN") != nullptr;  // spin instead of sleeping
    if (sleep_ms && sleep_every && g_frame_counter > 100 && g_frame_counter % sleep_every == 0) {
        if (burn) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(sleep_ms);
            while (std::chrono::steady_clock::now() < until) {}
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleep_ms));
        }
    }
    const bool shot_now = shot_path && (requested || g_frame_counter == shot_frame || (shot_every && g_frame_counter > shot_frame && g_frame_counter % shot_every == 0));
    // TOV_GPU_DUMP_RESOLVED=<dir>: with the screenshot frame, also write every resolved surface (by destination address).
    static const char* dump_dir = getenv("TOV_GPU_DUMP_RESOLVED");
    struct Dumped { uint32_t phys, w, h; VkDeviceSize off; };
    std::vector<Dumped> dumped;
    if (dump_dir && shot_now) {
        EndRendering();
        for (auto& [rk, img] : g_color_rts) {  // render targets: the name carries base/pitch/format/msaa as phys = base<<8|msaa
            if (img.format != VK_FORMAT_R8G8B8A8_UNORM) continue;
            Barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkDeviceSize off;
            RingAlloc(VkDeviceSize(img.width) * img.height * 4, 16, &off);
            VkBufferImageCopy c{};
            c.bufferOffset = off;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {img.width, img.height, 1};
            vkCmdCopyImageToBuffer(Cmd(), img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_frames[g_frame].ring.buffer, 1, &c);
            Barrier(img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            dumped.push_back({0xF0000000u | (rk.base << 12) | (rk.msaa << 8) | (rk.pitch & 0xFF), img.width, img.height, off});
        }
        for (auto& [phys, img] : g_resolved) {
            if (img.format != VK_FORMAT_R8G8B8A8_UNORM && img.format != VK_FORMAT_B8G8R8A8_UNORM) continue;
            Barrier(img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkDeviceSize off;
            RingAlloc(VkDeviceSize(img.width) * img.height * 4, 16, &off);
            VkBufferImageCopy c{};
            c.bufferOffset = off;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {img.width, img.height, 1};
            vkCmdCopyImageToBuffer(Cmd(), img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_frames[g_frame].ring.buffer, 1, &c);
            Barrier(img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            dumped.push_back({phys, img.width, img.height, off});
        }
    }
    VkDeviceSize shot_off = 0;
    uint32_t shot_w = 0, shot_h = 0;
    bool shot_rgba = true;
    if (it != g_resolved.end()) {
        Image& src = it->second;
        Barrier(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if (shot_now) {
            shot_w = src.width; shot_h = src.height;
            uint8_t* p = RingAlloc(VkDeviceSize(shot_w) * shot_h * 4, 16, &shot_off);
            (void)p;
            VkBufferImageCopy c{};
            c.bufferOffset = shot_off;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {shot_w, shot_h, 1};
            vkCmdCopyImageToBuffer(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_frames[g_frame].ring.buffer, 1, &c);
            shot_rgba = src.format == VK_FORMAT_R8G8B8A8_UNORM;
        }
        // Scale to the window keeping the picture's proportions, black bars around it.
        const uint64_t ww = g_sc_extent.width, wh = g_sc_extent.height;
        uint32_t dw = g_sc_extent.width, dh = g_sc_extent.height;
        if (settings::stretch)
            ;  // the whole window
        else if (ww * src.height > wh * src.width)
            dw = uint32_t(wh * src.width / src.height);
        else
            dh = uint32_t(ww * src.height / src.width);
        const int32_t dx = int32_t((g_sc_extent.width - dw) / 2), dy = int32_t((g_sc_extent.height - dh) / 2);
        if (dx || dy) {
            const VkClearColorValue bars{{0.0f, 0.0f, 0.0f, 1.0f}};
            const VkImageSubresourceRange all{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(Cmd(), sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &bars, 1, &all);
            sc_barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        }
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {int32_t(src.width), int32_t(src.height), 1};
        blit.dstOffsets[0] = {dx, dy, 0};
        blit.dstOffsets[1] = {dx + int32_t(dw), dy + int32_t(dh), 1};
        vkCmdBlitImage(Cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        Barrier(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        VkClearColorValue black{{0.02f, 0.02f, 0.05f, 1.0f}};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(Cmd(), sc, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }
    sc_barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    menu::Draw(Cmd(), g_sc_views[index], g_sc_extent);
    sc_barrier(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    SubmitFrame(true, true);
    if (!dumped.empty()) {
        VK_CHECK(vkWaitForFences(g_dev, 1, &f.fence, VK_TRUE, UINT64_MAX));
        for (const auto& d : dumped) {
            char name[512];
            snprintf(name, sizeof name, "%s/res_%08x_%ux%u.ppm", dump_dir, d.phys, d.w, d.h);
            if (FILE* o = fopen(name, "wb")) {
                fprintf(o, "P6\n%u %u\n255\n", d.w, d.h);
                for (uint32_t i = 0; i < d.w * d.h; ++i) fwrite(f.ring.map + d.off + 4 * i, 1, 3, o);
                fclose(o);
            }
        }
    }
    if (shot_w) {
        const auto shot_begin = std::chrono::steady_clock::now();
        VK_CHECK(vkWaitForFences(g_dev, 1, &f.fence, VK_TRUE, UINT64_MAX));
        char shot_name[512];
        snprintf(shot_name, sizeof shot_name, shot_path, (unsigned)g_frame_counter);
        // TOV_SCREENSHOT_NOWRITE=1: take the capture (copy and fence wait) but do not write the file, to tell the capture from the file write.
        static const bool nowrite = getenv("TOV_SCREENSHOT_NOWRITE") != nullptr;
        FILE* o = nowrite ? nullptr : fopen(shot_name, "wb");
        if (o) {
            fprintf(o, "P6\n%u %u\n255\n", shot_w, shot_h);
            // One burst read of the uncached upload memory, then the conversion from ordinary memory.
            std::vector<uint8_t> rgba(size_t(shot_w) * shot_h * 4), rgb(size_t(shot_w) * shot_h * 3);
            memcpy(rgba.data(), f.ring.map + shot_off, rgba.size());
            for (size_t i = 0, n = size_t(shot_w) * shot_h; i < n; ++i) memcpy(&rgb[3 * i], &rgba[4 * i], 3);
            fwrite(rgb.data(), 1, rgb.size(), o);
            fclose(o);
            fprintf(stderr, "[tov] screenshot of frame %llu written to %s (%ux%u%s), %lld ms\n", (unsigned long long)g_frame_counter, shot_name, shot_w, shot_h, shot_rgba ? "" : ", not RGBA8",
                    (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - shot_begin).count());
        }
    }
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &f.rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &index;
    r = vkQueuePresentKHR(g_queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
        vkDeviceWaitIdle(g_dev);
        CreateSwapchain();
    }
    ++g_frame_counter;
    g_draw_in_frame = 0;
    g_frame = (g_frame + 1) % kFramesInFlight;
}

}  // namespace tov::gpu::renderer
