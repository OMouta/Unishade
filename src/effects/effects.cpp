#include "effects/effects.h"
#include "app/log.h"
#include "app/watchdog.h"
#include "effects/uimask.h"

#include <effect_codegen.hpp>
#include <effect_parser.hpp>
#include <effect_preprocessor.hpp>

#include <stb_image_resize2.h>

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#ifdef __APPLE__
#include <pthread.h>
#include <sys/qos.h>
#else
#include <sys/syscall.h>
#endif
#endif

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <limits>
#include <numeric>
#include <random>
#include <set>
#include <tuple>
#include <utility>

// A hash of ReShade's compiler sources, from cmake/libraries.cmake, so a new or changed compiler starts a new cache.
#ifndef UNISHADE_COMPILER_ID
#define UNISHADE_COMPILER_ID "unknown"
#endif

namespace fx
{
// Everything a compiled effect needs on the graphics card.
struct PassGpu
{
    bool compute = false;
    bool toBackbuffer = false;
    bool clear = false;
    bool mipmaps = false;
    bool stencil = false;      // uses the stencil attachment
    bool clearStencil = false; // the technique's first pass that does
    uint32_t targetCount = 0;
    std::vector<const GpuImage*> written; // render targets and storage, for their mipmaps
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayouts[3]{};
    VkDescriptorSet sets[3]{};
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t vertices = 3;
    uint32_t dispatch[3]{ 1, 1, 1 };
};

struct EffectGpu
{
    GpuBuffer uniforms;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::unordered_map<std::string, VkShaderModule> modules;
    std::vector<std::vector<PassGpu>> techniques; // by the module's technique index
    uint32_t updatedFrame = UINT32_MAX;
};

Effect::Effect() = default;
Effect::Effect(Effect&&) noexcept = default;
Effect& Effect::operator=(Effect&&) noexcept = default;
Effect::~Effect() = default;

namespace
{
constexpr const char* kCompatibilityMacros =
    // The conversions ReShade adds for effects written for older versions.
    "#define tex2Doffset(s, coords, offset) tex2D(s, coords, offset)\n"
    "#define tex2Dlodoffset(s, coords, offset) tex2Dlod(s, coords, offset)\n"
    "#define tex2Dgather(s, t, c) tex2Dgather##c(s, t)\n"
    "#define tex2Dgatheroffset(s, t, o, c) tex2Dgather##c(s, t, o)\n"
    "#define tex2Dgather0 tex2DgatherR\n"
    "#define tex2Dgather1 tex2DgatherG\n"
    "#define tex2Dgather2 tex2DgatherB\n"
    "#define tex2Dgather3 tex2DgatherA\n";

// A new size waits this long for the next before effects are compiled for it.
constexpr auto kResizeDelay = std::chrono::milliseconds(250);
// How often the effect files are looked at for changes.
constexpr auto kWatchInterval = std::chrono::seconds(1);
// How long Update may spend preparing effects on the graphics card, between individual effects.
constexpr auto kPrepareBudget = std::chrono::milliseconds(8);
// The compile cache drops the entries used longest ago beyond these, down to three quarters. Effects the preset
// uses have a folder and a share of their own, so compiling the rest of the effects for another size cannot push
// them out. The rest of the effects have the larger share, since a large collection takes about 150 MB for one
// size, and what is left after pruning should still hold that.
constexpr uintmax_t kPresetCacheLimit = 32 * 1024 * 1024;
constexpr uintmax_t kLibraryCacheLimit = 224 * 1024 * 1024;
// Threads for the effects the preset does not use. They compile at low priority, after the preset's.
constexpr unsigned kLibraryThreads = 2;

const reshadefx::annotation* FindAnnotation(const std::vector<reshadefx::annotation>& annotations, std::string_view name)
{
    for (const reshadefx::annotation& annotation : annotations)
        if (annotation.name == name)
            return &annotation;
    return nullptr;
}

std::string AnnotationString(const std::vector<reshadefx::annotation>& annotations, std::string_view name)
{
    const reshadefx::annotation* annotation = FindAnnotation(annotations, name);
    return annotation && annotation->type.base == reshadefx::type::t_string ? annotation->value.string_data : std::string();
}

float AnnotationFloat(const std::vector<reshadefx::annotation>& annotations, std::string_view name, float fallback, size_t index = 0)
{
    const reshadefx::annotation* annotation = FindAnnotation(annotations, name);
    if (!annotation || index >= 16)
        return fallback;
    if (annotation->type.is_floating_point())
        return annotation->value.as_float[index];
    if (annotation->type.is_signed())
        return static_cast<float>(annotation->value.as_int[index]);
    if (annotation->type.is_numeric())
        return static_cast<float>(annotation->value.as_uint[index]);
    return fallback;
}

int AnnotationInt(const std::vector<reshadefx::annotation>& annotations, std::string_view name, int fallback)
{
    const reshadefx::annotation* annotation = FindAnnotation(annotations, name);
    if (!annotation)
        return fallback;
    if (annotation->type.is_floating_point())
        return static_cast<int>(annotation->value.as_float[0]);
    return annotation->type.is_numeric() ? annotation->value.as_int[0] : fallback;
}

std::string Uppercase(std::string text)
{
    for (char& c : text)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    return text;
}

VkFormat TextureFormat(reshadefx::texture_format format)
{
    using reshadefx::texture_format;
    switch (format)
    {
    case texture_format::r8: return VK_FORMAT_R8_UNORM;
    case texture_format::r16: return VK_FORMAT_R16_UNORM;
    case texture_format::r16f: return VK_FORMAT_R16_SFLOAT;
    case texture_format::r32f: return VK_FORMAT_R32_SFLOAT;
    case texture_format::r32u: return VK_FORMAT_R32_UINT;
    case texture_format::r32i: return VK_FORMAT_R32_SINT;
    case texture_format::rg8: return VK_FORMAT_R8G8_UNORM;
    case texture_format::rg16: return VK_FORMAT_R16G16_UNORM;
    case texture_format::rg16f: return VK_FORMAT_R16G16_SFLOAT;
    case texture_format::rg32f: return VK_FORMAT_R32G32_SFLOAT;
    case texture_format::rgba8: return VK_FORMAT_R8G8B8A8_UNORM;
    case texture_format::rgba16: return VK_FORMAT_R16G16B16A16_UNORM;
    case texture_format::rgba16f: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case texture_format::rgba32f: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case texture_format::rgba32u: return VK_FORMAT_R32G32B32A32_UINT;
    case texture_format::rgba32i: return VK_FORMAT_R32G32B32A32_SINT;
    case texture_format::rgb10a2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case texture_format::rg11b10f: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    default: return VK_FORMAT_UNDEFINED;
    }
}

VkImageType ImageType(reshadefx::texture_type type)
{
    switch (type)
    {
    case reshadefx::texture_type::texture_1d: return VK_IMAGE_TYPE_1D;
    case reshadefx::texture_type::texture_3d: return VK_IMAGE_TYPE_3D;
    default: return VK_IMAGE_TYPE_2D;
    }
}

VkBlendFactor BlendFactor(reshadefx::blend_factor factor)
{
    using reshadefx::blend_factor;
    switch (factor)
    {
    case blend_factor::zero: return VK_BLEND_FACTOR_ZERO;
    case blend_factor::source_color: return VK_BLEND_FACTOR_SRC_COLOR;
    case blend_factor::one_minus_source_color: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case blend_factor::dest_color: return VK_BLEND_FACTOR_DST_COLOR;
    case blend_factor::one_minus_dest_color: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case blend_factor::source_alpha: return VK_BLEND_FACTOR_SRC_ALPHA;
    case blend_factor::one_minus_source_alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case blend_factor::dest_alpha: return VK_BLEND_FACTOR_DST_ALPHA;
    case blend_factor::one_minus_dest_alpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

VkBlendOp BlendOp(reshadefx::blend_op op)
{
    using reshadefx::blend_op;
    switch (op)
    {
    case blend_op::subtract: return VK_BLEND_OP_SUBTRACT;
    case blend_op::reverse_subtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case blend_op::min: return VK_BLEND_OP_MIN;
    case blend_op::max: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

VkStencilOp StencilOp(reshadefx::stencil_op op)
{
    using reshadefx::stencil_op;
    switch (op)
    {
    case stencil_op::zero: return VK_STENCIL_OP_ZERO;
    case stencil_op::replace: return VK_STENCIL_OP_REPLACE;
    case stencil_op::increment_saturate: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case stencil_op::decrement_saturate: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case stencil_op::invert: return VK_STENCIL_OP_INVERT;
    case stencil_op::increment: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case stencil_op::decrement: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

VkCompareOp CompareOp(reshadefx::stencil_func func)
{
    using reshadefx::stencil_func;
    switch (func)
    {
    case stencil_func::never: return VK_COMPARE_OP_NEVER;
    case stencil_func::less: return VK_COMPARE_OP_LESS;
    case stencil_func::equal: return VK_COMPARE_OP_EQUAL;
    case stencil_func::less_equal: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case stencil_func::greater: return VK_COMPARE_OP_GREATER;
    case stencil_func::not_equal: return VK_COMPARE_OP_NOT_EQUAL;
    case stencil_func::greater_equal: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkPrimitiveTopology Topology(reshadefx::primitive_topology topology)
{
    using reshadefx::primitive_topology;
    switch (topology)
    {
    case primitive_topology::point_list: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case primitive_topology::line_list: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case primitive_topology::line_strip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case primitive_topology::triangle_strip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

VkSamplerAddressMode AddressMode(reshadefx::texture_address_mode mode)
{
    using reshadefx::texture_address_mode;
    switch (mode)
    {
    case texture_address_mode::wrap: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case texture_address_mode::mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case texture_address_mode::border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

struct CompileJob
{
    fs::path path;
    Definitions definitions;
    bool preset = false; // the preset uses it, so it compiles first and its images are decoded right away
};

// For threads that compile effects the preset does not use, so the game and the preset's effects go first. The
// priority stays moderate, since shutting down waits for the step a compile is on.
void LowerThreadPriority()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#elif defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#else
    // Linux sets the nice value of a single thread through its thread ID.
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#endif
}

// Every .fx file in the effect folders.
std::vector<fs::path> FindEffectFiles(const std::vector<fs::path>& roots)
{
    std::vector<fs::path> files;
    for (const fs::path& root : roots)
    {
        std::error_code error;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end; it != end; it.increment(error))
        {
            if (error)
                break;
            if (it->is_regular_file(error) && Lowercase(it->path().extension().string()) == ".fx")
                files.push_back(it->path());
        }
    }
    return files;
}

// Windows has only rand, which ReShade uses there, and whose largest value is the default maximum of random uniforms.
long Random()
{
#ifdef _WIN32
    return std::rand();
#else
    return random();
#endif
}

UniformSource SourceKind(const std::string& source)
{
    static const std::unordered_map<std::string, UniformSource> kinds = {
        { "frametime", UniformSource::FrameTime },
        { "framecount", UniformSource::FrameCount },
        { "timer", UniformSource::Timer },
        { "date", UniformSource::Date },
        { "random", UniformSource::Random },
        { "pingpong", UniformSource::PingPong },
        { "key", UniformSource::Key },
        { "mousebutton", UniformSource::MouseButton },
        { "mousepoint", UniformSource::MousePoint },
        { "mousedelta", UniformSource::MouseDelta },
        { "mousewheel", UniformSource::MouseWheel },
        { "overlay_open", UniformSource::OverlayOpen },
        { "ui_open", UniformSource::OverlayOpen },
        { "overlay_active", UniformSource::OverlayActive },
        { "ui_active", UniformSource::OverlayActive },
        { "overlay_hovered", UniformSource::OverlayHovered },
        { "ui_hovered", UniformSource::OverlayHovered },
        { "screenshot", UniformSource::Screenshot },
        { "bufready_depth", UniformSource::DepthReady },
    };
    if (source.empty())
        return UniformSource::None;
    const auto found = kinds.find(source);
    return found == kinds.end() ? UniformSource::Other : found->second;
}

// The annotations each source reads, with the defaults ReShade 6.8 gives them.
SourceSettings ReadSourceSettings(UniformSource kind, const std::vector<reshadefx::annotation>& annotations)
{
    SourceSettings settings;
    switch (kind)
    {
    case UniformSource::Random:
        settings.randomMin = AnnotationInt(annotations, "min", 0);
        settings.randomMax = AnnotationInt(annotations, "max", 32767);
        break;
    case UniformSource::PingPong:
        settings.min = AnnotationFloat(annotations, "min", 0.0f);
        settings.max = AnnotationFloat(annotations, "max", 1.0f);
        settings.step[0] = AnnotationFloat(annotations, "step", 0.0f, 0);
        settings.step[1] = AnnotationFloat(annotations, "step", 0.0f, 1);
        settings.smoothing = AnnotationFloat(annotations, "smoothing", 0.0f);
        break;
    case UniformSource::MouseWheel:
        settings.min = AnnotationFloat(annotations, "min", 0.0f);
        settings.max = AnnotationFloat(annotations, "max", 0.0f);
        settings.step[0] = AnnotationFloat(annotations, "step", 0.0f);
        if (settings.step[0] == 0.0f)
            settings.step[0] = 1.0f;
        break;
    case UniformSource::Key:
    case UniformSource::MouseButton:
    {
        settings.keycode = AnnotationInt(annotations, "keycode", 0);
        const std::string mode = AnnotationString(annotations, "mode");
        settings.toggle = mode == "toggle" || AnnotationInt(annotations, "toggle", 0) != 0;
        settings.press = !settings.toggle && mode == "press";
        break;
    }
    default:
        break;
    }
    return settings;
}

void BuildUniforms(Effect& effect)
{
    effect.uniforms.clear();
    effect.uniformData.assign((effect.module.total_uniform_size + 15) & ~15u, 0);
    for (size_t i = 0; i < effect.module.uniforms.size(); ++i)
    {
        const reshadefx::uniform& declared = effect.module.uniforms[i];
        const auto& annotations = declared.annotations;
        Uniform uniform;
        uniform.name = declared.name;
        uniform.type = declared.type;
        uniform.offset = declared.offset;
        uniform.size = declared.size;
        uniform.declaration = i;
        uniform.label = AnnotationString(annotations, "ui_label");
        if (uniform.label.empty())
            uniform.label = declared.name;
        uniform.tooltip = AnnotationString(annotations, "ui_tooltip");
        uniform.uiType = AnnotationString(annotations, "ui_type");
        uniform.category = AnnotationString(annotations, "ui_category");
        uniform.text = AnnotationString(annotations, "ui_text");
        uniform.units = AnnotationString(annotations, "ui_units");
        uniform.spacing = AnnotationInt(annotations, "ui_spacing", 0);
        uniform.categoryClosed = AnnotationInt(annotations, "ui_category_closed", 0) != 0;
        uniform.noReset = AnnotationInt(annotations, "noreset", 0) != 0;
        uniform.source = AnnotationString(annotations, "source");
        uniform.sourceKind = SourceKind(uniform.source);
        uniform.sourceSettings = ReadSourceSettings(uniform.sourceKind, annotations);
        uniform.items = AnnotationString(annotations, "ui_items");
        if (!uniform.items.empty())
        {
            // Combo boxes need the list to end with an empty item.
            if (uniform.items.back() != '\0')
                uniform.items.push_back('\0');
            uniform.items.push_back('\0');
        }
        // Without a range, drags are unbounded, as in ReShade.
        const bool floating = declared.type.is_floating_point();
        uniform.min = AnnotationFloat(annotations, "ui_min", std::numeric_limits<float>::lowest());
        uniform.max = AnnotationFloat(annotations, "ui_max", std::numeric_limits<float>::max());
        uniform.step = AnnotationFloat(annotations, "ui_step", floating ? 0.001f : 1.0f);
        uniform.hidden = AnnotationInt(annotations, "hidden", 0) != 0 || !uniform.source.empty() || !declared.type.is_numeric();
        effect.uniforms.push_back(std::move(uniform));
    }
}

// The compile cache

uint64_t Hash(std::string_view data, uint64_t hash = 0xcbf29ce484222325)
{
    for (const unsigned char c : data)
        hash = (hash ^ c) * 0x100000001b3;
    return hash;
}

// Also hashes where each piece ends, so "ab" + "c" and "a" + "bc" differ.
uint64_t HashPiece(std::string_view data, uint64_t hash)
{
    const uint64_t size = data.size();
    return Hash(data, Hash(std::string_view(reinterpret_cast<const char*>(&size), sizeof(size)), hash));
}

// Bump when what the cache stores changes.
constexpr uint32_t kCacheFormat = 2;
constexpr char kCacheMagic[8] = "UNIFXC1";

bool ReadText(const fs::path& path, std::string& text)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return false;
    text.assign(std::istreambuf_iterator<char>(input), {});
    return !input.bad();
}

// Writes through a file of its own, so two processes or threads writing the same entry cannot mix their data.
bool WriteCacheFile(const fs::path& path, const std::string& contents)
{
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    const fs::path temporary = path.string() + "." + std::to_string(getpid()) + "-" +
                               std::to_string(std::hash<std::thread::id>()(std::this_thread::get_id())) + ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << contents;
        if (!output.flush())
        {
            output.close();
            fs::remove(temporary, error);
            return false;
        }
    }
    fs::rename(temporary, path, error);
    if (error)
    {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        return false;
    }
    return true;
}

// Writes an effect for the cache and reads it back with the same Visit functions, so the two cannot drift apart.
struct Writer
{
    std::string data;
    template <class T>
    void Raw(T& value) { data.append(reinterpret_cast<const char*>(&value), sizeof(T)); }
    void Text(std::string& value)
    {
        uint64_t size = value.size();
        Raw(size);
        data += value;
    }
    void Bytes(const void* bytes, size_t size) { data.append(static_cast<const char*>(bytes), size); }
    template <class T>
    bool Count(std::vector<T>& values, size_t = 1)
    {
        uint64_t size = values.size();
        Raw(size);
        return true;
    }
};

struct Reader
{
    std::string_view data;
    size_t at = 0;
    bool ok = true;

    template <class T>
    void Raw(T& value)
    {
        if (!ok || data.size() - at < sizeof(T))
        {
            ok = false;
            value = T();
            return;
        }
        std::memcpy(&value, data.data() + at, sizeof(T));
        at += sizeof(T);
    }
    void Text(std::string& value)
    {
        uint64_t size = 0;
        Raw(size);
        if (!ok || data.size() - at < size)
        {
            ok = false;
            return;
        }
        value.assign(data.substr(at, size));
        at += size;
    }
    void Bytes(void* bytes, size_t size)
    {
        if (!ok || data.size() - at < size)
        {
            ok = false;
            return;
        }
        std::memcpy(bytes, data.data() + at, size);
        at += size;
    }
    // Every element takes at least a byte, which stops a damaged count from asking for too much memory.
    template <class T>
    bool Count(std::vector<T>& values, size_t elementSize = 1)
    {
        uint64_t size = 0;
        Raw(size);
        if (!ok || size > (data.size() - at) / elementSize)
            return ok = false;
        values.resize(size);
        return true;
    }
};

template <class A, class T>
    requires std::is_arithmetic_v<T> || std::is_enum_v<T>
void Visit(A& archive, T& value)
{
    archive.Raw(value);
}

template <class A>
void Visit(A& archive, std::string& value)
{
    archive.Text(value);
}

template <class A, class T, size_t N>
void Visit(A& archive, T (&values)[N])
{
    for (T& value : values)
        Visit(archive, value);
}

template <class A, class T, class U>
void Visit(A& archive, std::pair<T, U>& value)
{
    Visit(archive, value.first);
    Visit(archive, value.second);
}

template <class A, class T>
void Visit(A& archive, std::vector<T>& values)
{
    if (archive.Count(values))
        for (T& value : values)
            Visit(archive, value);
}

// Numbers in one piece, which SPIR-V is mostly made of.
template <class A, class T>
    requires std::is_arithmetic_v<T>
void Visit(A& archive, std::vector<T>& values)
{
    if (archive.Count(values, sizeof(T)))
        archive.Bytes(values.data(), values.size() * sizeof(T));
}

template <class A>
void Visit(A& archive, reshadefx::type& type)
{
    uint32_t base = type.base, rows = type.rows, cols = type.cols, qualifiers = type.qualifiers;
    Visit(archive, base);
    Visit(archive, rows);
    Visit(archive, cols);
    Visit(archive, qualifiers);
    type.base = static_cast<reshadefx::type::datatype>(base);
    type.rows = rows;
    type.cols = cols;
    type.qualifiers = qualifiers;
    Visit(archive, type.array_length);
    Visit(archive, type.struct_definition);
}

template <class A>
void Visit(A& archive, reshadefx::constant& value)
{
    Visit(archive, value.as_uint);
    Visit(archive, value.string_data);
    Visit(archive, value.array_data);
}

template <class A>
void Visit(A& archive, reshadefx::annotation& annotation)
{
    Visit(archive, annotation.type);
    Visit(archive, annotation.name);
    Visit(archive, annotation.value);
}

template <class A>
void Visit(A& archive, reshadefx::texture& texture)
{
    Visit(archive, texture.width);
    Visit(archive, texture.height);
    Visit(archive, texture.depth);
    Visit(archive, texture.levels);
    Visit(archive, texture.type);
    Visit(archive, texture.format);
    Visit(archive, texture.id);
    Visit(archive, texture.name);
    Visit(archive, texture.unique_name);
    Visit(archive, texture.semantic);
    Visit(archive, texture.annotations);
    Visit(archive, texture.render_target);
    Visit(archive, texture.storage_access);
    Visit(archive, texture.semantic_binding);
}

template <class A>
void Visit(A& archive, reshadefx::sampler& sampler)
{
    Visit(archive, sampler.filter);
    Visit(archive, sampler.address_u);
    Visit(archive, sampler.address_v);
    Visit(archive, sampler.address_w);
    Visit(archive, sampler.min_lod);
    Visit(archive, sampler.max_lod);
    Visit(archive, sampler.lod_bias);
    Visit(archive, sampler.type);
    Visit(archive, sampler.id);
    Visit(archive, sampler.name);
    Visit(archive, sampler.unique_name);
    Visit(archive, sampler.texture_name);
    Visit(archive, sampler.annotations);
    Visit(archive, sampler.srgb);
}

template <class A>
void Visit(A& archive, reshadefx::storage& storage)
{
    Visit(archive, storage.level);
    Visit(archive, storage.type);
    Visit(archive, storage.id);
    Visit(archive, storage.name);
    Visit(archive, storage.unique_name);
    Visit(archive, storage.texture_name);
}

template <class A>
void Visit(A& archive, reshadefx::uniform& uniform)
{
    Visit(archive, uniform.type);
    Visit(archive, uniform.name);
    Visit(archive, uniform.unique_name);
    Visit(archive, uniform.size);
    Visit(archive, uniform.offset);
    Visit(archive, uniform.annotations);
    Visit(archive, uniform.has_initializer_value);
    Visit(archive, uniform.initializer_value);
}

template <class A>
void Visit(A& archive, reshadefx::texture_binding& binding)
{
    Visit(archive, binding.index);
    Visit(archive, binding.entry_point_binding);
    Visit(archive, binding.srgb);
}

template <class A>
void Visit(A& archive, reshadefx::sampler_binding& binding)
{
    Visit(archive, binding.index);
    Visit(archive, binding.entry_point_binding);
}

template <class A>
void Visit(A& archive, reshadefx::storage_binding& binding)
{
    Visit(archive, binding.index);
    Visit(archive, binding.entry_point_binding);
}

template <class A>
void Visit(A& archive, reshadefx::pass& pass)
{
    Visit(archive, pass.name);
    Visit(archive, pass.render_target_names);
    Visit(archive, pass.vs_entry_point);
    Visit(archive, pass.ps_entry_point);
    Visit(archive, pass.cs_entry_point);
    Visit(archive, pass.generate_mipmaps);
    Visit(archive, pass.clear_render_targets);
    Visit(archive, pass.blend_enable);
    Visit(archive, pass.source_color_blend_factor);
    Visit(archive, pass.dest_color_blend_factor);
    Visit(archive, pass.color_blend_op);
    Visit(archive, pass.source_alpha_blend_factor);
    Visit(archive, pass.dest_alpha_blend_factor);
    Visit(archive, pass.alpha_blend_op);
    Visit(archive, pass.srgb_write_enable);
    Visit(archive, pass.render_target_write_mask);
    Visit(archive, pass.stencil_enable);
    Visit(archive, pass.stencil_read_mask);
    Visit(archive, pass.stencil_write_mask);
    Visit(archive, pass.stencil_reference_value);
    Visit(archive, pass.stencil_comparison_func);
    Visit(archive, pass.stencil_pass_op);
    Visit(archive, pass.stencil_fail_op);
    Visit(archive, pass.stencil_depth_fail_op);
    Visit(archive, pass.topology);
    Visit(archive, pass.num_vertices);
    Visit(archive, pass.viewport_width);
    Visit(archive, pass.viewport_height);
    Visit(archive, pass.viewport_dispatch_z);
    Visit(archive, pass.texture_bindings);
    Visit(archive, pass.sampler_bindings);
    Visit(archive, pass.storage_bindings);
}

template <class A>
void Visit(A& archive, reshadefx::technique& technique)
{
    Visit(archive, technique.name);
    Visit(archive, technique.passes);
    Visit(archive, technique.annotations);
}

template <class A>
void Visit(A& archive, reshadefx::effect_module& module)
{
    Visit(archive, module.textures);
    Visit(archive, module.samplers);
    Visit(archive, module.storages);
    Visit(archive, module.uniforms);
    Visit(archive, module.spec_constants);
    Visit(archive, module.total_uniform_size);
    Visit(archive, module.techniques);
    Visit(archive, module.entry_points);
}

// The compiled part of an effect: its module, SPIR-V, warnings and the definitions it checks.
template <class A>
void VisitCompiled(A& archive, Effect& effect)
{
    Visit(archive, effect.module);
    std::vector<std::pair<std::string, std::vector<uint32_t>>> spirv(effect.spirv.begin(), effect.spirv.end());
    Visit(archive, spirv);
    effect.spirv = { spirv.begin(), spirv.end() };
    Visit(archive, effect.errors);
    Visit(archive, effect.definitions);
}

// One entry per effect, set of macros and include folders. It lists the files the effect was compiled from,
// which must still have the text they had then.
fs::path CacheEntry(const CompileOptions& options, const fs::path& path, const Definitions& macros)
{
    uint64_t hash = HashPiece(UNISHADE_COMPILER_ID, Hash({}));
    hash = HashPiece(path.string(), hash);
    for (const auto& [name, value] : macros)
        hash = HashPiece(value, HashPiece(name, hash));
    for (const fs::path& include : options.includePaths)
        hash = HashPiece(include.string(), hash);
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.bin", static_cast<unsigned long long>(hash));
    return options.cacheDirectory / (path.stem().string() + "-" + name);
}

bool ReadCache(Effect& effect, const fs::path& entry, const Definitions& macros)
{
    std::string data;
    if (!ReadText(entry, data))
        return false;
    Reader in{ data };
    char magic[sizeof(kCacheMagic)]{};
    uint32_t format = 0;
    uint64_t key = 0, checksum = 0;
    std::vector<std::string> paths;
    Visit(in, magic);
    Visit(in, format);
    Visit(in, key);
    Visit(in, paths);
    Visit(in, checksum);
    if (!in.ok || std::memcmp(magic, kCacheMagic, sizeof(magic)) != 0 || format != kCacheFormat || paths.empty() ||
        Hash(std::string_view(data).substr(in.at)) != checksum)
        return false;
    std::vector<std::string> files(paths.size());
    for (size_t i = 0; i < paths.size(); ++i)
        if (!ReadText(paths[i], files[i]))
            return false;
    if (CompileKey(macros, files) != key)
        return false;
    VisitCompiled(in, effect);
    if (!in.ok || in.at != data.size())
        return false;
    effect.files.assign(paths.begin(), paths.end());
    // The entry was used now, which keeps it when the cache is pruned.
    std::error_code error;
    fs::last_write_time(entry, fs::file_time_type::clock::now(), error);
    return true;
}

// A file changed after the compile started may not be what the effect was compiled from, so then nothing is kept.
void WriteCache(Effect& effect, const fs::path& entry, const Definitions& macros, std::vector<std::string> paths, fs::file_time_type started)
{
    std::vector<std::string> files(paths.size());
    std::error_code error;
    for (size_t i = 0; i < paths.size(); ++i)
        if (!ReadText(paths[i], files[i]) || fs::last_write_time(paths[i], error) > started || error)
            return;
    Writer payload;
    VisitCompiled(payload, effect);
    Writer out;
    char magic[sizeof(kCacheMagic)];
    std::memcpy(magic, kCacheMagic, sizeof(magic));
    uint32_t format = kCacheFormat;
    uint64_t key = CompileKey(macros, files), checksum = Hash(payload.data);
    Visit(out, magic);
    Visit(out, format);
    Visit(out, key);
    Visit(out, paths);
    Visit(out, checksum);
    WriteCacheFile(entry, out.data + payload.data);
}

// Keeps a folder of the compile cache under its limit, dropping the entries used longest ago.
void PruneCache(const fs::path& directory, uintmax_t limit)
{
    std::vector<std::tuple<fs::file_time_type, uintmax_t, fs::path>> entries;
    uintmax_t total = 0;
    std::error_code error;
    for (const fs::directory_entry& entry : fs::directory_iterator(directory, error))
    {
        if (!entry.is_regular_file(error) || entry.path().extension() != ".bin")
            continue;
        const uintmax_t size = entry.file_size(error);
        const fs::file_time_type time = entry.last_write_time(error);
        if (error)
            continue;
        entries.emplace_back(time, size, entry.path());
        total += size;
    }
    if (total <= limit)
        return;
    std::sort(entries.begin(), entries.end());
    for (const auto& [time, size, path] : entries)
    {
        if (total <= limit / 4 * 3)
            break;
        if (fs::remove(path, error))
            total -= size;
    }
}

// Texture images

using TextureIndex = std::vector<std::pair<std::string, fs::path>>; // lowercase relative path, full path

TextureIndex ScanTextures(const std::vector<fs::path>& roots)
{
    TextureIndex files;
    for (const fs::path& root : roots)
    {
        std::error_code error;
        for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error), end; it != end; it.increment(error))
            if (!error && it->is_regular_file(error))
                files.emplace_back(Lowercase(it->path().lexically_relative(root).generic_string()), it->path());
    }
    return files;
}

fs::path FindTextureIn(const TextureIndex& files, const std::string& source)
{
    std::string wanted = Lowercase(source);
    std::replace(wanted.begin(), wanted.end(), '\\', '/');
    for (const auto& [relative, path] : files)
        if (relative == wanted)
            return path;
    // Effects in subfolders often name textures without the folder they are in.
    const std::string name = fs::path(wanted).filename().string();
    for (const auto& [relative, path] : files)
        if (fs::path(relative).filename() == name)
            return path;
    return {};
}

// Loads an image into a texture's format and size, the way ReShade does: formats with 8 or 32-bit float
// channels, DDS files, and stb_image_resize2's default filter for images of another size.
TextureImage DecodeTexture(const reshadefx::texture_desc& texture, const fs::path& file)
{
    TextureImage result;
    using reshadefx::texture_format;
    uint32_t channels = 4;
    const bool floating = texture.format == texture_format::r32f || texture.format == texture_format::rg32f || texture.format == texture_format::rgba32f;
    switch (texture.format)
    {
    case texture_format::r8:
    case texture_format::r32f:
        channels = 1;
        break;
    case texture_format::rg8:
    case texture_format::rg32f:
        channels = 2;
        break;
    case texture_format::rgba8:
    case texture_format::rgba32f:
        break;
    default:
        result.error = "images load only into R8, RG8, RGBA8 and 32-bit float textures";
        return result;
    }
    const size_t componentSize = floating ? 4 : 1, pixelSize = channels * componentSize;
    const uint32_t textureHeight = texture.type == reshadefx::texture_type::texture_1d ? 1 : texture.height;
    size_t outputBytes = 0;
    if (!image::ByteSize(texture.width, textureHeight, std::max<unsigned>(1, texture.depth), pixelSize, outputBytes))
    {
        result.error = "texture dimensions exceed the image size limit";
        return result;
    }
    image::Pixels pixels = image::Read(file, floating);
    if (!pixels.data)
    {
        result.error = std::move(pixels.error);
        return result;
    }
    const int width = pixels.width, height = pixels.height, depth = pixels.depth;
    const size_t count = size_t(width) * height * depth;
    if (depth != std::max<int>(1, texture.depth) || (depth > 1 && (uint32_t(width) != texture.width || uint32_t(height) != texture.height)))
    {
        result.error = "3D images cannot be resized";
        return result;
    }
    // Only the channels the format has.
    auto* source = static_cast<uint8_t*>(pixels.data.get());
    for (size_t i = 0; i < count; ++i)
        std::memmove(source + i * pixelSize, source + i * 4 * componentSize, pixelSize);

    if (!result.memory.Resize(outputBytes))
    {
        result.error = "image memory limit reached";
        return result;
    }
    try
    {
        result.pixels.resize(outputBytes);
    }
    catch (const std::bad_alloc&)
    {
        result.memory.Resize(0);
        result.error = "out of memory";
        return result;
    }
    if (uint32_t(width) == texture.width && uint32_t(height) == textureHeight)
        std::memcpy(result.pixels.data(), source, result.pixels.size());
    else
    {
        const stbir_pixel_layout layout = channels == 1 ? STBIR_1CHANNEL : channels == 2 ? STBIR_2CHANNEL : STBIR_RGBA;
        if (!stbir_resize(source, width, height, 0, result.pixels.data(), int(texture.width), int(textureHeight), 0, layout,
                          floating ? STBIR_TYPE_FLOAT : STBIR_TYPE_UINT8, STBIR_EDGE_CLAMP, STBIR_FILTER_DEFAULT))
        {
            result.pixels.clear();
            result.error = "it could not be resized";
        }
    }
    return result;
}

void DecodeImages(Effect& effect, const TextureIndex& files, const std::function<bool()>& cancelled)
{
    for (const reshadefx::texture& texture : effect.module.textures)
    {
        if (cancelled && cancelled())
            return;
        const std::string source = AnnotationString(texture.annotations, "source");
        if (!source.empty() && texture.semantic.empty())
            effect.images[texture.unique_name] = DecodeTexture(texture, FindTextureIn(files, source));
    }
}

std::array<unsigned, 4> ParseKey(const std::string& text)
{
    std::array<unsigned, 4> key{};
    const std::vector<std::string> items = PresetIni::Split(text);
    for (size_t i = 0; i < key.size() && i < items.size(); ++i)
        key[i] = static_cast<unsigned>(std::strtoul(items[i].c_str(), nullptr, 10));
    return key;
}

std::string FormatKey(const std::array<unsigned, 4>& key)
{
    return std::to_string(key[0]) + "," + std::to_string(key[1]) + "," + std::to_string(key[2]) + "," + std::to_string(key[3]);
}

std::string FormatFloat(float value)
{
    return std::to_string(value);
}

fs::path CacheDirectory()
{
    return DataDirectory() / "cache";
}
} // namespace

std::string TechniqueKey(const Technique& technique, const Effect& effect)
{
    return technique.name + "@" + effect.file;
}

void OrderTechniques(std::vector<Technique>& techniques, const std::vector<Effect>& effects, const std::vector<std::string>& sorting)
{
    std::unordered_map<std::string, size_t> listed;
    for (size_t i = 0; i < sorting.size(); ++i)
        listed.emplace(sorting[i], i);
    struct Order
    {
        size_t rank;
        std::string group;
        size_t effect;
        size_t index;
    };
    std::vector<Order> order(techniques.size());
    // An effect's techniques at one rank stay together, in the file's order, behind the label of the first. That
    // keeps the order the same however the sort compares them.
    std::map<std::pair<size_t, size_t>, std::pair<size_t, std::string>> groups;
    for (size_t i = 0; i < techniques.size(); ++i)
    {
        const Technique& technique = techniques[i];
        auto found = listed.find(TechniqueKey(technique, effects[technique.effect]));
        if (found == listed.end())
            found = listed.find(technique.name);
        order[i] = { found == listed.end() ? sorting.size() : found->second, {}, technique.effect, technique.index };
        const std::string label = Uppercase(technique.label.empty() ? technique.name : technique.label);
        const auto [group, added] = groups.try_emplace({ technique.effect, order[i].rank }, technique.index, label);
        if (!added && technique.index < group->second.first)
            group->second = { technique.index, label };
    }
    for (Order& entry : order)
        entry.group = groups.at({ entry.effect, entry.rank }).second;
    std::vector<size_t> sorted(techniques.size());
    std::iota(sorted.begin(), sorted.end(), size_t(0));
    std::sort(sorted.begin(), sorted.end(), [&order](size_t a, size_t b) {
        return std::tie(order[a].rank, order[a].group, order[a].effect, order[a].index) <
               std::tie(order[b].rank, order[b].group, order[b].effect, order[b].index);
    });
    std::vector<Technique> result;
    result.reserve(techniques.size());
    for (size_t i : sorted)
        result.push_back(std::move(techniques[i]));
    techniques = std::move(result);
}

std::vector<std::string> MergeSorting(const std::vector<std::string>& order, const std::vector<std::string>& previous,
                                      const std::function<bool(const std::string&)>& pending)
{
    // Each key of previous that is loaded brings along the loaded keys before it, so pending keys land after the
    // loaded ones that preceded them, and the loaded keys keep their own order.
    std::vector<std::string> merged;
    std::set<std::string> taken;
    size_t at = 0;
    for (const std::string& key : previous)
    {
        if (std::find(order.begin(), order.end(), key) != order.end())
        {
            if (taken.count(key))
                continue;
            for (; at < order.size(); ++at)
            {
                const std::string& loaded = order[at];
                if (!taken.insert(loaded).second)
                    continue;
                merged.push_back(loaded);
                if (loaded == key)
                {
                    ++at;
                    break;
                }
            }
        }
        else if (pending(key) && taken.insert(key).second)
            merged.push_back(key);
    }
    for (; at < order.size(); ++at)
        if (taken.insert(order[at]).second)
            merged.push_back(order[at]);
    return merged;
}

size_t ComponentOffset(const Uniform& uniform, size_t i)
{
    const reshadefx::type& type = uniform.type;
    if (type.is_matrix())
    {
        const size_t element = i / type.components(), rest = i % type.components();
        return uniform.offset + (element * type.rows * 4 + (rest / type.cols) * 4 + rest % type.cols) * 4;
    }
    if (type.is_array())
        return uniform.offset + ((i / type.rows) * 4 + i % type.rows) * 4;
    return uniform.offset + i * 4;
}

size_t ComponentCount(const Uniform& uniform)
{
    return uniform.type.components() * (uniform.type.is_array() ? uniform.type.array_length : 1u);
}

Definitions EffectMacros(const Definitions& definitions, const CompileOptions& options)
{
    // ReShade 6.8, running on Vulkan. The first definition of a name wins, so these cannot be replaced.
    Definitions macros = {
        { "__RESHADE__", "60800" },
        { "__RESHADE_PERMUTATION__", "0" },
        { "__RESHADE_PERFORMANCE_MODE__", "0" },
        { "__VENDOR__", std::to_string(options.vendor) },
        { "__DEVICE__", std::to_string(options.device) },
        { "__RENDERER__", "131072" }, // 0x20000, Vulkan
        { "__APPLICATION__", "0" },
        { "BUFFER_WIDTH", std::to_string(options.width) },
        { "BUFFER_HEIGHT", std::to_string(options.height) },
        { "BUFFER_RCP_WIDTH", "(1.0 / BUFFER_WIDTH)" },
        { "BUFFER_RCP_HEIGHT", "(1.0 / BUFFER_HEIGHT)" },
        { "BUFFER_COLOR_SPACE", options.hdr ? "2" : "1" },    // scRGB or sRGB
        { "BUFFER_COLOR_FORMAT", options.hdr ? "10" : "87" }, // R16G16B16A16_FLOAT or B8G8R8A8_UNORM, in ReShade's numbering
        { "BUFFER_COLOR_BIT_DEPTH", options.hdr ? "16" : "8" },
    };
    for (const auto& [name, value] : definitions)
        if (!name.empty())
            macros.emplace_back(name, value.empty() ? "1" : value);
    return macros;
}

uint64_t CompileKey(const Definitions& macros, const std::vector<std::string>& files)
{
    uint64_t hash = HashPiece(UNISHADE_COMPILER_ID, Hash({}));
    const uint32_t format = kCacheFormat;
    hash = Hash(std::string_view(reinterpret_cast<const char*>(&format), sizeof(format)), hash);
    for (const auto& [name, value] : macros)
        hash = HashPiece(value, HashPiece(name, hash));
    for (const std::string& file : files)
        hash = HashPiece(file, hash);
    return hash;
}

bool CompileEffect(Effect& effect, const fs::path& path, const Definitions& definitions, const CompileOptions& options,
                   const std::function<bool()>& cancelled)
{
    effect.path = path;
    effect.file = path.filename().string();
    const Definitions macros = EffectMacros(definitions, options);
    fs::path entry;
    if (!options.cacheDirectory.empty())
    {
        entry = CacheEntry(options, path, macros);
        std::error_code error;
        if (!options.otherCacheDirectory.empty() && !fs::exists(entry, error))
        {
            // Moved rather than copied, so an entry is in one folder and counts against one limit.
            const fs::path other = options.otherCacheDirectory / entry.filename();
            if (fs::exists(other, error))
            {
                fs::create_directories(entry.parent_path(), error);
                fs::rename(other, entry, error);
            }
        }
        if (ReadCache(effect, entry, macros))
        {
            BuildUniforms(effect);
            effect.compiled = effect.cached = true;
            return true;
        }
        effect = {};
        effect.path = path;
        effect.file = path.filename().string();
    }

    const fs::file_time_type started = fs::file_time_type::clock::now();
    reshadefx::preprocessor pp;
    for (const auto& [name, value] : macros)
        pp.add_macro_definition(name, value);
    pp.add_include_path(path.parent_path());
    for (const fs::path& include : options.includePaths)
        pp.add_include_path(include);
    pp.append_string(kCompatibilityMacros);

    const bool preprocessed = pp.append_file(path);
    effect.errors = pp.errors();
    effect.files = { path };
    for (const fs::path& included : pp.included_files())
        effect.files.push_back(included);
    if (!preprocessed || (cancelled && cancelled()))
        return false;
    // Left out as in ReShade: short names, and the ones ReShade or the effect's includes set.
    for (auto [name, value] : pp.used_macro_definitions())
    {
        if (name.size() < 8 || name[0] == '_' || name.starts_with("BUFFER_") || name.starts_with("RESHADE_") ||
            name.find("INCLUDE_") != std::string::npos)
            continue;
        value.erase(0, value.find_first_not_of(" \t"));
        value.erase(value.find_last_not_of(" \t") + 1);
        effect.definitions.emplace_back(std::move(name), std::move(value));
    }
    std::sort(effect.definitions.begin(), effect.definitions.end());

    // Vulkan's clip space is upside down compared to Direct3D's, which effects are written for.
    std::unique_ptr<reshadefx::codegen> codegen(reshadefx::create_codegen_spirv(true, false, false, false, true));
    reshadefx::parser parser;
    const bool parsed = parser.parse(pp.output(), codegen.get());
    effect.errors += parser.errors();
    if (!parsed)
        return false;
    effect.module = codegen->module();

    for (const auto& [name, type] : effect.module.entry_points)
    {
        if (cancelled && cancelled())
            return false;
        std::string binary, assembly, errors;
        if (!codegen->assemble_code_for_entry_point(name, binary, assembly, errors))
        {
            effect.errors += errors;
            return false;
        }
        std::vector<uint32_t>& code = effect.spirv[name];
        code.resize(binary.size() / 4);
        std::memcpy(code.data(), binary.data(), code.size() * 4);
    }
    BuildUniforms(effect);
    effect.compiled = true;

    if (!entry.empty())
    {
        std::vector<std::string> paths{ path.string() };
        for (const fs::path& included : pp.included_files())
            paths.push_back(included.string());
        std::sort(paths.begin() + 1, paths.end());
        WriteCache(effect, entry, macros, std::move(paths), started);
    }
    return true;
}

Runtime::~Runtime()
{
    StopWatcher();
    StopLoader();
    JoinLoaders(true);
}

bool Runtime::Init(const Settings& initial)
{
    settings = initial;
    // The smallest format with stencil, which effects such as SMAA use to skip pixels. Depth goes unused.
    for (VkFormat format : { VK_FORMAT_S8_UINT, VK_FORMAT_D16_UNORM_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT })
        if (gpu.Supports(format, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        {
            stencilFormat = format;
            break;
        }

    // Pipelines made before, so effects start faster. Data from another driver or graphics card is left out:
    // drivers should ignore it, but not all do.
    std::string data;
    ReadText(CacheDirectory() / "pipelines.bin", data);
    uint32_t header[4]{};
    if (data.size() >= sizeof(header) + VK_UUID_SIZE)
        std::memcpy(header, data.data(), sizeof(header));
    if (header[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || header[2] != gpu.properties.vendorID || header[3] != gpu.properties.deviceID ||
        std::memcmp(data.data() + sizeof(header), gpu.properties.pipelineCacheUUID, VK_UUID_SIZE) != 0)
        data.clear();
    VkPipelineCacheCreateInfo cacheInfo{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    cacheInfo.initialDataSize = data.size();
    cacheInfo.pInitialData = data.data();
    if (vkCreatePipelineCache(gpu.device, &cacheInfo, nullptr, &pipelineCache) != VK_SUCCESS)
        pipelineCache = VK_NULL_HANDLE;

    // Timestamps for how long each technique takes, where the queue has them. MoltenVK's depend on the Mac, so
    // support is asked for rather than assumed.
    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physicalDevice, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu.physicalDevice, &familyCount, families.data());
    const uint32_t validBits = gpu.queueFamily < familyCount ? families[gpu.queueFamily].timestampValidBits : 0;
    if (validBits && gpu.properties.limits.timestampPeriod > 0)
    {
        VkQueryPoolCreateInfo queryInfo{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
        queryInfo.queryCount = kTimedFrames * kTimedTechniques * 2;
        if (vkCreateQueryPool(gpu.device, &queryInfo, nullptr, &timestamps) != VK_SUCCESS)
            timestamps = VK_NULL_HANDLE;
        timestampMask = validBits >= 64 ? ~uint64_t(0) : (uint64_t(1) << validBits) - 1;
        tickMs = gpu.properties.limits.timestampPeriod / 1e6;
    }

    return CreateEmpty(blank, 1, 1, VK_FORMAT_R8G8B8A8_UNORM) && CreateDepth();
}

// An image effects only read, cleared to zero.
bool Runtime::CreateEmpty(GpuImage& image, uint32_t imageWidth, uint32_t imageHeight, VkFormat format)
{
    if (!gpu.CreateImage(image, imageWidth, imageHeight, 1, format, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return false;
    VkCommandBuffer commands = gpu.BeginCommands();
    if (!commands)
        return false;
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    InitLayout(commands, image);
    vkCmdClearColorImage(commands, image.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    return gpu.SubmitAndWait(commands);
}

bool Runtime::CreateDepth()
{
    gpu.DestroyImage(depth);
    if (depthProvided && width && height)
        return CreateEmpty(depth, width, height, VK_FORMAT_R32_SFLOAT);
    return CreateEmpty(depth, 1, 1, VK_FORMAT_R8G8B8A8_UNORM);
}

void Runtime::ProvideDepth(bool provided)
{
    if (provided == depthProvided)
        return;
    depthProvided = provided;
    // Effects hold the image they read as DEPTH, and are prepared again with the new one.
    DestroyAllGpu();
    if (!CreateDepth())
        Log(LogLevel::Error, "Could not create a %ux%u image for depth.", width, height);
}

void Runtime::Shutdown()
{
    StopWatcher();
    StopLoader();
    JoinLoaders(true);
    if (!gpu.device)
        return;
    vkDeviceWaitIdle(gpu.device);
    uimask::Release();
    DestroyAllGpu();
    SavePipelineCache();
    if (pipelineCache)
        vkDestroyPipelineCache(gpu.device, pipelineCache, nullptr);
    pipelineCache = VK_NULL_HANDLE;
    if (timestamps)
        vkDestroyQueryPool(gpu.device, timestamps, nullptr);
    timestamps = VK_NULL_HANDLE;
    for (std::vector<TimedTechnique>& list : timedTechniques)
        list.clear();
    for (auto& [desc, sampler] : samplers)
        vkDestroySampler(gpu.device, sampler, nullptr);
    samplers.clear();
    for (GpuImage* image : { &backbuffer, &color, &depth, &blank, &stencil, &scaled })
        gpu.DestroyImage(*image);
    gpu.DestroyBuffer(staging);
    gpu.DestroyBuffer(scaledStaging);
    gpu.DestroyBuffer(readback);
}

void Runtime::SavePipelineCache()
{
    size_t size = 0;
    if (!pipelineCache || vkGetPipelineCacheData(gpu.device, pipelineCache, &size, nullptr) != VK_SUCCESS || !size)
        return;
    std::string data(size, '\0');
    if (vkGetPipelineCacheData(gpu.device, pipelineCache, &size, data.data()) == VK_SUCCESS)
        WriteCacheFile(CacheDirectory() / "pipelines.bin", data.substr(0, size));
}

// Does not wait for the loader: it stops after the step it is on, and Update joins it once it has.
void Runtime::StopLoader()
{
    std::lock_guard lock(finishedMutex);
    ++generation;
    loaderRunning = false;
    presetLoaderRunning = false;
    summaryPending = false;
    presetSummaryPending = false;
    finished.clear();
}

void Runtime::JoinLoaders(bool wait)
{
    std::erase_if(loaders, [wait](const std::unique_ptr<Loader>& loader) {
        if (!wait && !loader->done)
            return false;
        loader->thread.join();
        return true;
    });
}

bool Runtime::CreateTargets()
{
    vkDeviceWaitIdle(gpu.device);
    uimask::Release();
    for (GpuImage* image : { &backbuffer, &color, &stencil })
        gpu.DestroyImage(*image);
    gpu.DestroyBuffer(staging);
    const VkImageUsageFlags transfer = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkFormat format = hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM;
    // Sampled by FSR, which reads the output when it upscales.
    if (!gpu.CreateImage(backbuffer, width, height, 1, format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | transfer) ||
        !gpu.CreateImage(color, width, height, 1, format, VK_IMAGE_USAGE_SAMPLED_BIT | transfer) ||
        !gpu.CreateBuffer(staging, VkDeviceSize(width) * height * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
    {
        Log(LogLevel::Error, "Could not create %ux%u images for effects.", width, height);
        return false;
    }
    // Without it, passes that use stencil run on every pixel, which ReShade accepts too.
    if (stencilFormat != VK_FORMAT_UNDEFINED && !gpu.CreateImage(stencil, width, height, 1, stencilFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        Log(LogLevel::Warning, "Could not create a %ux%u stencil image for effects.", width, height);
    if (depthProvided && !CreateDepth())
    {
        Log(LogLevel::Error, "Could not create a %ux%u image for depth.", width, height);
        return false;
    }
    VkCommandBuffer commands = gpu.BeginCommands();
    if (!commands)
        return false;
    for (const GpuImage* image : { &backbuffer, &color, &stencil })
        if (image->image)
            InitLayout(commands, *image);
    return gpu.SubmitAndWait(commands);
}

void Runtime::SetSize(uint32_t newSourceWidth, uint32_t newSourceHeight, uint32_t newWidth, uint32_t newHeight)
{
    const bool sourceChanged = newSourceWidth != sourceWidth || newSourceHeight != sourceHeight;
    sourceWidth = newSourceWidth;
    sourceHeight = newSourceHeight;
    if (newWidth == pictureWidth && newHeight == pictureHeight)
    {
        // Only the picture's own size changed, so the effects stay and it is scaled to them from its new size.
        if (sourceChanged && width && height && !CreateScaled())
        {
            // Sizes are tried again from the start, by the next SetSize.
            StopLoader();
            width = height = pictureWidth = pictureHeight = 0;
            resizePending = replacing = false;
        }
        return;
    }
    pictureWidth = newWidth;
    pictureHeight = newHeight;
    // A load for another size is no use anymore, and the one it stopped has to run again.
    const bool stopped = replacing;
    if (replacing)
    {
        StopLoader();
        replacing = false;
    }
    // The first size applies right away. After that the effects for the size before go on, on the picture scaled
    // to it, until the size has stayed the same for a moment, so dragging a window's corner does not compile every
    // effect for every size on the way.
    if (width && height && CreateScaled())
    {
        resizePending = stopped || pictureWidth != width || pictureHeight != height;
        resizeTime = std::chrono::steady_clock::now();
        return;
    }
    DestroyAllGpu();
    if (FitPicture())
        ReloadNow();
}

// The picture at its own size, while that differs from the size the effects have.
bool Runtime::CreateScaled()
{
    vkDeviceWaitIdle(gpu.device);
    gpu.DestroyImage(scaled);
    gpu.DestroyBuffer(scaledStaging);
    if (sourceWidth == width && sourceHeight == height)
        return true;
    if (!gpu.CreateImage(scaled, sourceWidth, sourceHeight, 1, backbuffer.format, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        !gpu.CreateBuffer(scaledStaging, VkDeviceSize(sourceWidth) * sourceHeight * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
    {
        Log(LogLevel::Warning, "Could not create a %ux%u image to scale the picture from.", sourceWidth, sourceHeight);
        return false;
    }
    VkCommandBuffer commands = gpu.BeginCommands();
    if (!commands)
        return false;
    InitLayout(commands, scaled);
    return gpu.SubmitAndWait(commands);
}

void Runtime::SetHdr(bool on, float white)
{
    sdrWhite = white;
    if (on == hdr)
        return;
    hdr = on;
    Log(LogLevel::Info, "The game's picture is %s now, so effects compile again for it.", on ? "HDR, in scRGB" : "SDR");
    if (!width || !height)
        return;
    // Unlike for a new size, the effects there are cannot go on meanwhile, since their images have the other format.
    // So the images are made again at once, at the picture's size, and the picture shows without effects until the
    // new ones are in.
    StopLoader();
    replacing = false;
    KeepChanges();
    ClearEffects();
    gpu.DestroyImage(scaled);
    gpu.DestroyBuffer(scaledStaging);
    width = pictureWidth;
    height = pictureHeight;
    if (!CreateTargets() || !CreateScaled())
    {
        width = height = pictureWidth = pictureHeight = 0;
        resizePending = false;
        return;
    }
    ReloadNow();
}

// Gives the images effects work on the picture's size, once no effect uses the ones for the size before.
bool Runtime::FitPicture()
{
    // A picture of another size needs scaled, which SetSize may have failed to make.
    if (pictureWidth == width && pictureHeight == height && (scaled.image || (sourceWidth == width && sourceHeight == height)))
        return true;
    vkDeviceWaitIdle(gpu.device);
    gpu.DestroyImage(scaled);
    gpu.DestroyBuffer(scaledStaging);
    width = pictureWidth;
    height = pictureHeight;
    if (CreateTargets() && CreateScaled())
        return true;
    // Sizes are tried again from the start, by the next SetSize.
    StopLoader();
    width = height = pictureWidth = pictureHeight = 0;
    resizePending = replacing = false;
    return false;
}

void Runtime::ClearEffects()
{
    vkDeviceWaitIdle(gpu.device);
    DestroyAllGpu();
    SavePipelineCache();
    effects.clear();
    techniques.clear();
    ++effectsGeneration;
    sharedTextures.clear();
    textureFilesScanned = false;
    std::lock_guard lock(watchMutex);
    watching = {};
    filesChanged = false;
}

void Runtime::ReloadNow(bool replace)
{
    reloadRequested = false;
    resizePending = false;
    replacing = false;
    StopLoader();
    if (!width || !height)
        return;
    if (replace)
        KeepChanges();
    else
    {
        ClearEffects();
        if (!FitPicture())
            return;
    }

    // Effects the preset uses compile first, so the picture has its effects as soon as possible. So does the one
    // whose definition changed, since Update checks it compiled once those are done.
    std::set<std::string> used;
    for (const std::string& file : PresetEffectFiles(presetIni))
        used.insert(Lowercase(file));
    if (definitionChange)
        used.insert(Lowercase(definitionChange->file));

    std::vector<CompileJob> jobs;
    std::set<std::string> seen;
    loadStarted = fs::file_time_type::clock::now();
    foundEffects = FindEffectFiles(settings.effectPaths);
    for (const fs::path& path : foundEffects)
    {
        const std::string file = path.filename().string();
        // Presets name effects by file, so the first file of a name wins, as in ReShade.
        if (!seen.insert(Lowercase(file)).second)
            continue;
        CompileJob job{ path, {}, used.count(Lowercase(file)) != 0 };
        // The first definition of a name wins, so the effect's own come first.
        if (const auto found = presetDefinitions.effects.find(file); found != presetDefinitions.effects.end())
            job.definitions = found->second;
        job.definitions.insert(job.definitions.end(), presetDefinitions.global.begin(), presetDefinitions.global.end());
        job.definitions.insert(job.definitions.end(), settings.definitions.begin(), settings.definitions.end());
        jobs.push_back(std::move(job));
    }
    std::stable_sort(jobs.begin(), jobs.end(), [](const CompileJob& a, const CompileJob& b) { return a.preset > b.preset; });
    const size_t presetJobs = std::count_if(jobs.begin(), jobs.end(), [](const CompileJob& job) { return job.preset; });

    // Each phase keeps its entries in a folder of its own, and takes an entry from the other's when the preset
    // starts or stops using an effect.
    CompileOptions presetOptions;
    presetOptions.width = pictureWidth;
    presetOptions.height = pictureHeight;
    presetOptions.vendor = gpu.properties.vendorID;
    presetOptions.device = gpu.properties.deviceID;
    presetOptions.hdr = hdr;
    presetOptions.includePaths = settings.effectPaths;
    presetOptions.cacheDirectory = CacheDirectory() / "preset-effects";
    presetOptions.otherCacheDirectory = CacheDirectory() / "effects";
    CompileOptions libraryOptions = presetOptions;
    std::swap(libraryOptions.cacheDirectory, libraryOptions.otherCacheDirectory);

    loadedCount = 0;
    totalCount = jobs.size();
    presetEffectCount = presetJobs;
    if (jobs.empty())
    {
        // Nothing to wait for, so the effects there are go now.
        if (replace)
        {
            ClearEffects();
            if (!FitPicture())
                return;
        }
        effectsComplete = true;
        WatchEffects();
        Log(LogLevel::Warning, "No effects were found. Install them from the launcher.");
        return;
    }
    // The effects being replaced are complete or not until the new ones are swapped in.
    if (!replace)
        effectsComplete = false;
    replacing = replace;
    Log(LogLevel::Info, "Compiling %zu effects for %ux%u, %zu of them for the preset first...", jobs.size(), pictureWidth, pictureHeight, presetJobs);
    const uint64_t current = generation;
    loaderRunning = true;
    presetLoaderRunning = true;
    summaryPending = true;
    presetSummaryPending = true;
    Loader& loader = *loaders.emplace_back(std::make_unique<Loader>());
    loader.thread = std::thread([this, &loader, jobs = std::move(jobs), presetJobs, presetOptions, libraryOptions,
                                 texturePaths = settings.texturePaths, current] {
        const auto cancelled = [this, current] { return generation != current; };
        try
        {
            const TextureIndex textureIndex = ScanTextures(texturePaths);
            std::atomic<size_t> next = 0;
            // Compiles jobs up to end on count threads, which take the next job until none is left.
            const auto compile = [&](size_t end, unsigned count, const CompileOptions& options, bool background) {
                std::vector<std::future<void>> workers;
                for (unsigned i = 0; i < count; ++i)
                    workers.emplace_back(std::async(std::launch::async, [&] {
                        if (background)
                            LowerThreadPriority();
                        for (size_t index; !cancelled() && (index = next++) < end;)
                        {
                            Effect effect;
                            try
                            {
                                CompileEffect(effect, jobs[index].path, jobs[index].definitions, options, cancelled);
                                if (effect.compiled && jobs[index].preset)
                                    DecodeImages(effect, textureIndex, cancelled);
                            }
                            catch (const std::bad_alloc&)
                            {
                                effect.compiled = false;
                                effect.errors = "out of memory";
                            }
                            catch (const std::exception& e)
                            {
                                effect.compiled = false;
                                effect.errors = e.what();
                            }
                            std::lock_guard lock(finishedMutex);
                            if (cancelled())
                                return;
                            ++loadedCount;
                            finished.push_back(std::move(effect));
                        }
                    }));
                for (std::future<void>& worker : workers)
                    worker.get();
            };
            const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
            if (presetJobs)
                compile(presetJobs, static_cast<unsigned>(std::min<size_t>({ cores, 8u, presetJobs })), presetOptions, false);
            {
                std::lock_guard lock(finishedMutex);
                if (!cancelled())
                    presetLoaderRunning = false;
            }
            if (!cancelled())
                PruneCache(presetOptions.cacheDirectory, kPresetCacheLimit);
            // The first phase's workers each took a number past its end.
            next = presetJobs;
            if (!cancelled() && presetJobs < jobs.size())
                compile(jobs.size(), std::min(cores, kLibraryThreads), libraryOptions, true);
            if (!cancelled())
                PruneCache(libraryOptions.cacheDirectory, kLibraryCacheLimit);
        }
        catch (const std::exception& e)
        {
            if (!cancelled())
                Report(LogLevel::Error, "Could not load effects: %s", e.what());
        }
        {
            std::lock_guard lock(finishedMutex);
            if (!cancelled())
                presetLoaderRunning = loaderRunning = false;
        }
        loader.done = true;
    });
}

void Runtime::Update()
{
    JoinLoaders(false);
    if (resizePending && std::chrono::steady_clock::now() - resizeTime >= kResizeDelay)
        ReloadNow(true);
    if (reloadRequested)
        ReloadNow();
    if (!holdFileChanges && filesChanged.exchange(false))
    {
        Log(LogLevel::Info, "Effect files changed, so effects load again.");
        ReloadNow(true);
    }
    std::deque<Effect> arrived;
    bool running, presetRunning;
    {
        std::lock_guard lock(finishedMutex);
        running = loaderRunning;
        presetRunning = presetLoaderRunning;
        // Effects being replaced stay until every new one the preset uses has arrived, so none is missing a frame.
        if (!replacing || !presetRunning)
            arrived.swap(finished);
    }
    const bool swapped = replacing && !presetRunning;
    if (swapped)
    {
        replacing = false;
        KeepChanges();
        ClearEffects();
        if (FitPicture())
            effectsComplete = false;
        else
            arrived.clear();
    }
    for (Effect& effect : arrived)
        AddEffect(std::move(effect));
    if (!arrived.empty())
        SortTechniques();
    const auto summary = [this](const char* what, size_t count) {
        size_t failed = 0, cached = 0;
        for (size_t i = 0; i < count; ++i)
        {
            failed += !effects[i].compiled;
            cached += effects[i].cached;
        }
        Log(LogLevel::Info, "%s: %zu compiled (%zu from the cache), %zu failed.", what, count - failed, cached, failed);
    };
    // A phase is done once it stops running and everything it finished has been taken. What concerns the preset
    // only needs its effects, which come first.
    if (presetSummaryPending && !presetRunning)
    {
        presetSummaryPending = false;
        if (presetEffectCount)
            summary("Effects the preset uses loaded", std::min(presetEffectCount, effects.size()));
        // An effect that stops compiling would also leave the menu, and its definitions with it.
        bool reverted = false;
        if (const std::optional<DefinitionChange> change = std::exchange(definitionChange, std::nullopt))
        {
            const auto effect = std::find_if(effects.begin(), effects.end(), [&](const Effect& loaded) { return Lowercase(loaded.file) == Lowercase(change->file); });
            if (effect != effects.end() && !effect->compiled)
            {
                PutDefinition(change->file, change->name, change->previous.value_or(""));
                Log(LogLevel::Warning, "%s did not compile with that value of %s, so it went back to the one before.", change->file.c_str(),
                    change->name.c_str());
                dirty = true;
                Reload();
                reverted = true;
            }
        }
        // Not again for effects that only loaded again, for a new size or a changed file.
        if (!reverted && !swapped)
            for (const std::string& missing : MissingTechniques())
                Report(LogLevel::Warning, "The preset uses %s, which is not installed.", missing.c_str());
    }
    if (summaryPending && !running)
    {
        summaryPending = false;
        effectsComplete = true;
        summary("Effects loaded", effects.size());
        WatchEffects();
    }
    // Swapped in effects are all prepared before the frame, which has no others.
    PrepareEffects(swapped ? std::chrono::steady_clock::duration::max() : kPrepareBudget);
}

// Effects that changed on disk load again: the watcher sees their files and the effect folders.
void Runtime::WatchEffects()
{
    WatchList list;
    list.roots = settings.effectPaths;
    list.found = foundEffects;
    list.since = loadStarted;
    for (const Effect& effect : effects)
        list.files.insert(list.files.end(), effect.files.begin(), effect.files.end());
    {
        std::lock_guard lock(watchMutex);
        list.generation = ++watchGeneration;
        watching = std::move(list);
    }
    if (!watcher.joinable())
        watcher = std::thread([this] { WatchFiles(); });
}

// Compares the effect files from one look to the next. A change counts once a look finds nothing new since the one
// before, so an editor saving in two steps, or several files saved together, give one reload, and never one of a
// file half written. Effects still loading are not watched: the next load reads the files again.
void Runtime::WatchFiles()
{
    LowerThreadPriority();
    uint64_t seen = 0;
    std::map<fs::path, fs::file_time_type> previous;
    bool changed = false;
    std::unique_lock lock(watchMutex);
    while (!watchStop)
    {
        watchWake.wait_for(lock, kWatchInterval, [this] { return watchStop; });
        if (watchStop || !watching.generation)
            continue;
        const WatchList list = watching;
        lock.unlock();

        std::vector<fs::path> found = FindEffectFiles(list.roots);
        // A file that is gone reads as the earliest time.
        std::map<fs::path, fs::file_time_type> times;
        std::error_code error;
        for (const fs::path& file : found)
            times.emplace(file, fs::last_write_time(file, error));
        for (const fs::path& file : list.files)
            times.emplace(file, fs::last_write_time(file, error));
        bool settled = false;
        if (list.generation != seen)
        {
            // The first look compares with the files as the load found them. Times ahead of the clock, as files
            // copied from a computer whose clock was ahead can have, would count on every load and are left out.
            seen = list.generation;
            std::vector<fs::path> before = list.found;
            std::sort(found.begin(), found.end());
            std::sort(before.begin(), before.end());
            const fs::file_time_type now = fs::file_time_type::clock::now();
            changed = found != before || std::any_of(times.begin(), times.end(), [&list, now](const auto& entry) {
                          return (entry.second > list.since && entry.second <= now) || entry.second == fs::file_time_type::min();
                      });
        }
        else if (times != previous)
            changed = true;
        else
            settled = changed;
        previous = std::move(times);

        lock.lock();
        if (settled && watching.generation == list.generation)
        {
            filesChanged = true;
            watching = {};
        }
    }
}

void Runtime::StopWatcher()
{
    {
        std::lock_guard lock(watchMutex);
        watchStop = true;
    }
    watchWake.notify_all();
    if (watcher.joinable())
        watcher.join();
}

void Runtime::AddEffect(Effect&& effect)
{
    if (!effect.compiled)
    {
        // Only the first lines: a broken effect can report hundreds.
        std::string first = effect.errors.substr(0, effect.errors.find('\n'));
        Log(LogLevel::Info, "%s did not compile: %s", effect.file.c_str(), first.c_str());
    }
    const size_t index = effects.size();
    effects.push_back(std::move(effect));
    Effect& added = effects.back();
    if (!added.compiled)
        return;
    ShareTextures(added, index);
    for (size_t i = 0; i < added.module.techniques.size(); ++i)
    {
        const reshadefx::technique& declared = added.module.techniques[i];
        Technique technique;
        technique.name = declared.name;
        technique.label = AnnotationString(declared.annotations, "ui_label");
        technique.tooltip = AnnotationString(declared.annotations, "ui_tooltip");
        technique.hidden = AnnotationInt(declared.annotations, "hidden", 0) != 0;
        technique.enabledByDefault = AnnotationInt(declared.annotations, "enabled", 0) != 0;
        technique.enabledInScreenshot = AnnotationInt(declared.annotations, "enabled_in_screenshot", 1) != 0;
        technique.timeout = std::max(0, AnnotationInt(declared.annotations, "timeout", 0));
        technique.effect = index;
        technique.index = i;
        techniques.push_back(std::move(technique));
    }
    ApplyPreset(added, index);
}

// Textures of the same name are one texture in every effect that declares them alike, and pooled ones are shared
// with another effect's of the same kind, as in ReShade. Either way it is made for every use any of them has.
void Runtime::ShareTextures(Effect& effect, size_t index)
{
    for (const reshadefx::texture& texture : effect.module.textures)
    {
        if (!texture.semantic.empty())
            continue;
        const std::string source = AnnotationString(texture.annotations, "source");
        const bool pooled = AnnotationInt(texture.annotations, "pooled", 0) != 0;
        const auto alike = [&](const SharedTexture& shared) {
            const reshadefx::texture_desc& desc = shared.desc;
            return desc.width == texture.width && desc.height == texture.height && desc.depth == texture.depth && desc.levels == texture.levels &&
                   desc.format == texture.format && desc.type == texture.type && shared.source == source;
        };
        std::string key = texture.unique_name;
        auto found = sharedTextures.find(key);
        if (found != sharedTextures.end() && !alike(found->second))
        {
            // Another effect has a texture of the same name that differs, so this one gets its own.
            key += "@" + effect.file;
            found = sharedTextures.find(key);
        }
        if (found == sharedTextures.end() && pooled)
            found = std::find_if(sharedTextures.begin(), sharedTextures.end(), [&](const auto& entry) {
                const SharedTexture& shared = entry.second;
                return shared.pooled && alike(shared) && std::find(shared.users.begin(), shared.users.end(), index) == shared.users.end();
            });
        if (found == sharedTextures.end())
        {
            found = sharedTextures.emplace(key, SharedTexture{}).first;
            found->second.desc = texture;
            found->second.source = source;
            found->second.pooled = pooled;
        }
        SharedTexture& shared = found->second;
        shared.renderTarget |= texture.render_target;
        shared.storage |= texture.storage_access;
        if (std::find(shared.users.begin(), shared.users.end(), index) == shared.users.end())
            shared.users.push_back(index);
        effect.textures[texture.unique_name] = found->first;
        // Images decoded with the effect wait for the texture to be made.
        if (const auto image = effect.images.find(texture.unique_name); image != effect.images.end() && !shared.image.image &&
                                                                         shared.loaded.pixels.empty() && shared.loaded.error.empty())
            shared.loaded = std::move(image->second);
    }
    effect.images.clear();
}

void Runtime::SortTechniques()
{
    OrderTechniques(techniques, effects, sorting);
    ++effectsGeneration;
}

std::vector<std::string> Runtime::SortingKeys() const
{
    std::vector<std::string> order;
    order.reserve(techniques.size());
    for (const Technique& technique : techniques)
        order.push_back(TechniqueKey(technique, effects[technique.effect]));
    if (effectsComplete)
        return order;
    // A key names its effect after the @, or is a technique's name alone, as older presets write it.
    const auto pending = [this](const std::string& key) {
        const size_t at = key.find('@');
        if (at == std::string::npos)
            return std::none_of(techniques.begin(), techniques.end(), [&key](const Technique& technique) { return technique.name == key; });
        const std::string file = Lowercase(key.substr(at + 1));
        return std::none_of(effects.begin(), effects.end(), [&file](const Effect& effect) { return Lowercase(effect.file) == file; });
    };
    return MergeSorting(order, sorting, pending);
}

void Runtime::Enable(Technique& technique, bool enabled)
{
    technique.enabled = enabled;
    technique.timeLeft = enabled ? static_cast<float>(technique.timeout) : 0.0f;
}

void Runtime::ApplyPreset(Effect& effect, size_t effectIndex)
{
    std::string value;
    std::vector<std::string> enabled;
    if (presetIni.Get("", "Techniques", value))
        enabled = PresetIni::Split(value);
    std::vector<std::string> off;
    if (presetIni.Get("", "TechniquesOff", value))
        off = PresetIni::Split(value);
    for (Technique& technique : techniques)
        if (technique.effect == effectIndex)
        {
            const std::string key = TechniqueKey(technique, effect);
            Enable(technique, std::find(enabled.begin(), enabled.end(), key) != enabled.end() ||
                                  std::find(enabled.begin(), enabled.end(), technique.name) != enabled.end() ||
                                  (technique.hidden && technique.enabledByDefault));
            technique.kept = !technique.enabled && std::find(off.begin(), off.end(), key) != off.end();
            // The preset's shortcut, as ReShade writes it, or the one the effect suggests in older ReShade's way.
            technique.toggleKeyInPreset = presetIni.Get("", "Key" + key, value) || presetIni.Get("", "Key" + technique.name, value);
            if (technique.toggleKeyInPreset)
                technique.toggleKey = ParseKey(value);
            else
            {
                const auto& annotations = effect.module.techniques[technique.index].annotations;
                technique.toggleKey = { static_cast<unsigned>(std::max(0, AnnotationInt(annotations, "toggle", 0))),
                                        AnnotationInt(annotations, "togglectrl", 0) != 0, AnnotationInt(annotations, "toggleshift", 0) != 0,
                                        AnnotationInt(annotations, "togglealt", 0) != 0 };
            }
        }

    for (const Uniform& uniform : effect.uniforms)
    {
        // Values the host sets keep theirs, such as a key's toggle state.
        if (!uniform.source.empty())
            continue;
        ResetValue(effect, uniform);
        if (!presetIni.Get(effect.file, uniform.name, value))
            continue;
        const std::vector<std::string> items = PresetIni::Split(value);
        const size_t count = std::min(items.size(), ComponentCount(uniform));
        if (uniform.type.is_floating_point())
        {
            std::vector<float> values(count);
            for (size_t i = 0; i < count; ++i)
                values[i] = std::strtof(items[i].c_str(), nullptr);
            SetValue(effect, uniform, values.data(), count);
        }
        else
        {
            std::vector<int> values(count);
            for (size_t i = 0; i < count; ++i)
                values[i] = items[i] == "true" ? 1 : items[i] == "false" ? 0 : static_cast<int>(std::strtol(items[i].c_str(), nullptr, 10));
            SetValue(effect, uniform, values.data(), count);
        }
    }
}

bool Runtime::LoadPreset(const fs::path& path)
{
    Log(LogLevel::Info, "Loading preset: %s.", path.string().c_str());
    presetPath = path;
    dirty = false;
    presetIni = PresetIni(ReadFile(path));
    presetValues.clear();
    ++presetGeneration;
    PresetDefinitions definitions;
    std::string value;
    if (presetIni.Get("", "PreprocessorDefinitions", value))
        definitions.global = ParseDefinitions(value);
    std::vector<std::string> sortingList;
    if (presetIni.Get("", "TechniqueSorting", value))
        sortingList = PresetIni::Split(value);
    if (sortingList.empty() && presetIni.Get("", "Techniques", value))
        sortingList = PresetIni::Split(value);
    sorting = sortingList;

    for (const std::string& file : presetIni.SectionNames())
        if (presetIni.Get(file, "PreprocessorDefinitions", value))
            definitions.effects[file] = ParseDefinitions(value);

    // Effects still loading at low priority would keep the new preset waiting, so they load again with its own
    // first. Most come from the cache.
    const bool waiting = !effectsComplete && std::ranges::any_of(PresetEffectFiles(presetIni), [this](const std::string& file) {
        return std::none_of(effects.begin(), effects.end(), [&file](const Effect& effect) { return PresetIni::Same(effect.file, file); });
    });
    if (definitions != presetDefinitions || effects.empty() || waiting)
    {
        presetDefinitions = std::move(definitions);
        Reload();
        return true;
    }
    for (size_t i = 0; i < effects.size(); ++i)
        if (effects[i].compiled)
            ApplyPreset(effects[i], i);
    SortTechniques();
    return true;
}

bool Runtime::SavePreset()
{
    if (presetPath.empty())
        return false;
    // The file as it is now, so only what the effects change in it changes.
    return WritePreset(presetPath, PresetIni(ReadFile(presetPath)));
}

bool Runtime::WritePreset(const fs::path& path, PresetIni preset)
{
    const std::vector<std::string> order = SortingKeys();
    preset = ComposePreset(std::move(preset), order);
    if (!WriteFile(path, preset.Text()))
    {
        Log(LogLevel::Warning, "Could not save the preset %s.", path.string().c_str());
        return false;
    }
    sorting = order;
    presetIni = std::move(preset);
    dirty = false;
    return true;
}

void Runtime::ReloadKeepingChanges()
{
    KeepChanges();
    Reload();
}

void Runtime::KeepChanges()
{
    // The effects that arrive take their state from presetIni, so it takes the changes, while the file stays as it
    // was and the preset stays unsaved.
    std::vector<std::string> order = SortingKeys();
    presetIni = ComposePreset(presetIni, order);
    sorting = std::move(order);
}

PresetIni Runtime::ComposePreset(PresetIni preset, const std::vector<std::string>& order) const
{
    std::vector<std::string> enabled, off, loaded;
    std::set<size_t> used;
    for (const Technique& technique : techniques)
    {
        const std::string key = TechniqueKey(technique, effects[technique.effect]);
        loaded.push_back(key);
        if (technique.enabled && !(technique.hidden && technique.enabledByDefault))
        {
            enabled.push_back(key);
            used.insert(technique.effect);
        }
        else if (technique.kept)
            off.push_back(key);
        if (technique.toggleKeyInPreset)
            preset.Set("", "Key" + key, FormatKey(technique.toggleKey));
    }
    // Techniques whose effect did not load stay in the preset, so it still works where they are installed. Their
    // sections stay as well, since only loaded effects write theirs.
    std::string value;
    if (preset.Get("", "Techniques", value))
        for (const std::string& key : PresetIni::Split(value))
            if (std::find(loaded.begin(), loaded.end(), key) == loaded.end())
                enabled.push_back(key);
    preset.Set("", "Techniques", PresetIni::Join(enabled));
    // The ones turned off that stay the preset's. ReShade's presets have no such list, so it is only written once
    // there is something in it.
    if (preset.Get("", "TechniquesOff", value))
        for (const std::string& key : PresetIni::Split(value))
            if (std::find(loaded.begin(), loaded.end(), key) == loaded.end())
                off.push_back(key);
    if (off.empty())
        preset.Remove("", "TechniquesOff");
    else
        preset.Set("", "TechniquesOff", PresetIni::Join(off));
    // While effects load, the order keeps the places of the techniques still to come.
    preset.Set("", "TechniqueSorting", PresetIni::Join(order));
    for (const auto& [section, key, text] : presetValues)
        preset.Set(section, key, text);
    // Each effect's definitions, which the menu changes. The preset's own are left as they are.
    for (const std::string& section : preset.SectionNames())
        if (!presetDefinitions.effects.count(section))
            preset.Remove(section, "PreprocessorDefinitions");
    for (const auto& [file, definitions] : presetDefinitions.effects)
        preset.Set(file, "PreprocessorDefinitions", FormatDefinitions(definitions));

    for (size_t index = 0; index < effects.size(); ++index)
    {
        const Effect& effect = effects[index];
        if (!effect.compiled || (!used.count(index) && !preset.HasSection(effect.file)))
            continue;
        for (const Uniform& uniform : effect.uniforms)
        {
            if (!uniform.source.empty() || !uniform.type.is_numeric())
                continue;
            const size_t count = ComponentCount(uniform);
            std::string text;
            if (uniform.type.is_floating_point())
            {
                std::vector<float> values(count);
                GetValue(effect, uniform, values.data(), count);
                for (float v : values)
                    text += (text.empty() ? "" : ",") + FormatFloat(v);
            }
            else
            {
                std::vector<int> values(count);
                GetValue(effect, uniform, values.data(), count);
                for (int v : values)
                    text += (text.empty() ? "" : ",") + std::to_string(v);
            }
            preset.Set(effect.file, uniform.name, text);
        }
    }
    return preset;
}

bool Runtime::SavePresetAs(const fs::path& path)
{
    // The current preset with the effects as they are, so its definitions and shortcuts come along.
    if (!WritePreset(path, presetIni))
        return false;
    presetPath = path;
    return true;
}

std::string Runtime::PresetValue(const std::string& section, const std::string& key) const
{
    std::string value;
    presetIni.Get(section, key, value);
    return value;
}

void Runtime::SetPresetValue(const std::string& section, const std::string& key, const std::string& value)
{
    std::string current;
    if (presetIni.Get(section, key, current) && current == value)
        return;
    presetIni.Set(section, key, value);
    std::erase_if(presetValues, [&](const auto& entry) { return PresetIni::Same(entry[0], section) && PresetIni::Same(entry[1], key); });
    presetValues.push_back({ section, key, value });
    dirty = true;
}

std::vector<std::string> Runtime::MissingTechniques() const
{
    std::string value;
    std::vector<std::string> missing;
    if (!presetIni.Get("", "Techniques", value))
        return missing;
    for (const std::string& key : PresetIni::Split(value))
    {
        const size_t at = key.find('@');
        const std::string file = at == std::string::npos ? std::string() : Lowercase(key.substr(at + 1));
        const bool found = std::any_of(effects.begin(), effects.end(), [&](const Effect& effect) {
            return effect.compiled && (file.empty() || Lowercase(effect.file) == file);
        });
        if (!found)
            missing.push_back(key);
    }
    return missing;
}

std::string Runtime::DefinitionValue(const std::string& file, const std::string& name) const
{
    const auto value = [&name](const Definitions& definitions) -> const std::string* {
        const auto found = std::find_if(definitions.begin(), definitions.end(), [&name](const auto& definition) { return definition.first == name; });
        return found == definitions.end() ? nullptr : &found->second;
    };
    const std::string* found = nullptr;
    if (const auto effect = presetDefinitions.effects.find(file); effect != presetDefinitions.effects.end())
        found = value(effect->second);
    if (!found)
        found = value(presetDefinitions.global);
    if (!found)
        found = value(settings.definitions);
    return found ? *found : std::string();
}

void Runtime::PutDefinition(const std::string& file, const std::string& name, const std::string& value)
{
    Definitions& definitions = presetDefinitions.effects[file];
    std::erase_if(definitions, [&name](const auto& definition) { return definition.first == name; });
    if (!value.empty())
        definitions.emplace_back(name, value);
    if (definitions.empty())
        presetDefinitions.effects.erase(file);
}

void Runtime::SetDefinition(const std::string& file, const std::string& name, const std::string& value)
{
    std::optional<std::string> previous;
    if (const auto effect = presetDefinitions.effects.find(file); effect != presetDefinitions.effects.end())
        for (const auto& [defined, text] : effect->second)
            if (defined == name)
                previous = text;
    if (previous.value_or("") == value)
        return;
    PutDefinition(file, name, value);
    definitionChange = DefinitionChange{ file, name, previous };
    dirty = true;
    Reload();
}

void Runtime::SetEnabled(size_t index, bool enabled)
{
    if (index < techniques.size() && techniques[index].enabled != enabled)
    {
        Enable(techniques[index], enabled);
        techniques[index].kept = !enabled;
        dirty = true;
    }
}

void Runtime::RemoveTechnique(size_t index)
{
    if (index < techniques.size() && (techniques[index].enabled || techniques[index].kept))
    {
        Enable(techniques[index], false);
        techniques[index].kept = false;
        dirty = true;
    }
}

void Runtime::MoveTechnique(size_t from, size_t to)
{
    if (from >= techniques.size() || to >= techniques.size() || from == to)
        return;
    Technique moved = std::move(techniques[from]);
    techniques.erase(techniques.begin() + from);
    techniques.insert(techniques.begin() + to, std::move(moved));
    ++effectsGeneration;
    sorting = SortingKeys();
    dirty = true;
}

// Uniform values

void Runtime::GetValue(const Effect& effect, const Uniform& uniform, float* values, size_t count) const
{
    count = std::min(count, ComponentCount(uniform));
    for (size_t i = 0; i < count; ++i)
    {
        const size_t offset = ComponentOffset(uniform, i);
        uint32_t raw = 0;
        if (offset + 4 <= effect.uniformData.size())
            std::memcpy(&raw, effect.uniformData.data() + offset, 4);
        if (uniform.type.is_floating_point())
            std::memcpy(&values[i], &raw, 4);
        else if (uniform.type.is_signed())
            values[i] = static_cast<float>(static_cast<int32_t>(raw));
        else
            values[i] = static_cast<float>(raw);
    }
}

void Runtime::GetValue(const Effect& effect, const Uniform& uniform, int* values, size_t count) const
{
    count = std::min(count, ComponentCount(uniform));
    for (size_t i = 0; i < count; ++i)
    {
        const size_t offset = ComponentOffset(uniform, i);
        uint32_t raw = 0;
        if (offset + 4 <= effect.uniformData.size())
            std::memcpy(&raw, effect.uniformData.data() + offset, 4);
        if (uniform.type.is_floating_point())
        {
            float value;
            std::memcpy(&value, &raw, 4);
            values[i] = static_cast<int>(value);
        }
        else
            values[i] = static_cast<int32_t>(raw);
    }
}

void Runtime::SetValue(Effect& effect, const Uniform& uniform, const float* values, size_t count)
{
    count = std::min(count, ComponentCount(uniform));
    for (size_t i = 0; i < count; ++i)
    {
        const size_t offset = ComponentOffset(uniform, i);
        if (offset + 4 > effect.uniformData.size())
            break;
        uint32_t raw;
        if (uniform.type.is_floating_point())
            std::memcpy(&raw, &values[i], 4);
        else if (uniform.type.is_boolean())
            raw = values[i] != 0.0f;
        else if (uniform.type.is_signed())
            raw = static_cast<uint32_t>(static_cast<int32_t>(values[i]));
        else
            raw = static_cast<uint32_t>(std::max(values[i], 0.0f));
        std::memcpy(effect.uniformData.data() + offset, &raw, 4);
    }
}

void Runtime::SetValue(Effect& effect, const Uniform& uniform, const int* values, size_t count)
{
    count = std::min(count, ComponentCount(uniform));
    for (size_t i = 0; i < count; ++i)
    {
        const size_t offset = ComponentOffset(uniform, i);
        if (offset + 4 > effect.uniformData.size())
            break;
        uint32_t raw;
        if (uniform.type.is_floating_point())
        {
            const float value = static_cast<float>(values[i]);
            std::memcpy(&raw, &value, 4);
        }
        else if (uniform.type.is_boolean())
            raw = values[i] != 0;
        else
            raw = static_cast<uint32_t>(values[i]);
        std::memcpy(effect.uniformData.data() + offset, &raw, 4);
    }
}

void Runtime::ResetValue(Effect& effect, const Uniform& uniform)
{
    const reshadefx::uniform& declared = effect.module.uniforms[uniform.declaration];
    const size_t components = uniform.type.components();
    const size_t length = uniform.type.is_array() ? uniform.type.array_length : 1;
    std::vector<uint32_t> raw(components * length, 0);
    if (uniform.source.empty() && declared.has_initializer_value)
        for (size_t element = 0; element < length; ++element)
        {
            const reshadefx::constant& value = uniform.type.is_array()
                ? (element < declared.initializer_value.array_data.size() ? declared.initializer_value.array_data[element] : reshadefx::constant{})
                : declared.initializer_value;
            for (size_t i = 0; i < components && i < 16; ++i)
                raw[element * components + i] = value.as_uint[i];
        }
    for (size_t i = 0; i < raw.size(); ++i)
    {
        const size_t offset = ComponentOffset(uniform, i);
        if (offset + 4 <= effect.uniformData.size())
            std::memcpy(effect.uniformData.data() + offset, &raw[i], 4);
    }
}

// Technique shortcuts. As in ReShade, they wait while effects load and need the modifiers exactly. Only the
// preset's effects count: the rest can take a while at low priority, and their techniques work once they arrive.
void Runtime::HandleToggleKeys()
{
    if (PresetLoading())
        return;
    const auto down = [this](std::initializer_list<int> keys) {
        return std::any_of(keys.begin(), keys.end(), [this](int key) { return input.keysDown[key]; });
    };
    const bool ctrl = down({ 0x11, 0xA2, 0xA3 }), shift = down({ 0x10, 0xA0, 0xA1 }), alt = down({ 0x12, 0xA4, 0xA5 });
    for (Technique& technique : techniques)
    {
        const std::array<unsigned, 4>& key = technique.toggleKey;
        if (key[0] == 0 || key[0] >= input.keysPressed.size() || !input.keysPressed[key[0]] || (key[1] != 0) != ctrl || (key[2] != 0) != shift ||
            (key[3] != 0) != alt)
            continue;
        Enable(technique, !technique.enabled);
        dirty = true;
    }
}

bool Runtime::ReadsInput() const
{
    // An effect's techniques usually run one after the other, so its uniforms are looked at once for them.
    size_t checked = effects.size();
    for (const Technique& technique : techniques)
    {
        if (technique.toggleKey[0] != 0)
            return true;
        if (!technique.enabled || technique.effect == checked || technique.effect >= effects.size())
            continue;
        checked = technique.effect;
        for (const Uniform& uniform : effects[technique.effect].uniforms)
            if (uniform.sourceKind == UniformSource::Key || uniform.sourceKind == UniformSource::MouseButton)
                return true;
    }
    return false;
}

// Values the host sets every frame, named by the source annotation, as ReShade 6.8 sets them.
void Runtime::UpdateSpecialUniforms(Effect& effect)
{
    static std::mt19937 random(std::random_device{}());
    // overlay_active and overlay_hovered: 1 + the index of the effect's own variable whose control is in use or
    // under the cursor, or 0. When the menu does not say which, any control counts as the first.
    const auto control = [&effect](const Uniform* uniform, bool any) {
        for (size_t i = 0; i < effect.uniforms.size(); ++i)
            if (&effect.uniforms[i] == uniform)
                return static_cast<int>(i + 1);
        return !uniform && any ? 1 : 0;
    };
    for (const Uniform& uniform : effect.uniforms)
    {
        const SourceSettings& annotated = uniform.sourceSettings;
        switch (uniform.sourceKind)
        {
        case UniformSource::None:
        case UniformSource::Other:
            break;
        case UniformSource::FrameTime:
            SetValue(effect, uniform, &frameTime, 1);
            break;
        case UniformSource::FrameCount:
            if (uniform.type.is_floating_point())
            {
                const float value = static_cast<float>(frameCount);
                SetValue(effect, uniform, &value, 1);
            }
            else
            {
                const int value = uniform.type.is_boolean() ? frameCount % 2 == 0 : static_cast<int>(frameCount);
                SetValue(effect, uniform, &value, 1);
            }
            break;
        case UniformSource::Timer:
        {
            const float value = std::chrono::duration<float, std::milli>(lastFrame - startTime).count();
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::Date:
        {
            const time_t now = time(nullptr);
            tm local{};
#ifdef _WIN32
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            const int value[4] = { local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec };
            SetValue(effect, uniform, value, 4);
            break;
        }
        case UniformSource::Random:
        {
            const int low = annotated.randomMin, high = annotated.randomMax;
            const int value = low + static_cast<int>(Random() % static_cast<unsigned>(std::abs(high - low) + 1));
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::PingPong:
        {
            const float low = annotated.min, high = annotated.max;
            const float stepLow = annotated.step[0], stepHigh = annotated.step[1];
            const float smoothing = annotated.smoothing;
            float value[2];
            GetValue(effect, uniform, value, 2);
            float increment = stepHigh == 0 ? stepLow : stepLow + std::fmod(static_cast<float>(Random()), stepHigh - stepLow + 1);
            const float seconds = frameTime / 1000.0f;
            if (value[1] >= 0)
            {
                increment = std::max(increment - std::max(0.0f, smoothing - (high - value[0])), 0.05f) * seconds;
                if ((value[0] += increment) >= high)
                    value[0] = high, value[1] = -1;
            }
            else
            {
                increment = std::max(increment - std::max(0.0f, smoothing - (value[0] - low)), 0.05f) * seconds;
                if ((value[0] -= increment) <= low)
                    value[0] = low, value[1] = 1;
            }
            SetValue(effect, uniform, value, 2);
            break;
        }
        case UniformSource::Key:
        case UniformSource::MouseButton:
        {
            // A Windows virtual-key code, or a mouse button from 0 to 4. ReShade leaves the first codes, which are
            // the mouse's, to mousebutton.
            const bool key = uniform.sourceKind == UniformSource::Key;
            const int code = annotated.keycode;
            if (key ? code <= 7 || code >= 256 : code < 0 || code >= 5)
                continue;
            const bool isDown = key ? input.keysDown[code] : input.buttonsDown[code];
            const bool pressed = key ? input.keysPressed[code] : input.buttonsPressed[code];
            int value = isDown;
            if (annotated.toggle)
            {
                GetValue(effect, uniform, &value, 1);
                value = pressed ? !value : value != 0;
            }
            else if (annotated.press)
                value = pressed;
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::MousePoint:
        {
            const float value[2] = { mouseX, mouseY };
            SetValue(effect, uniform, value, 2);
            break;
        }
        case UniformSource::MouseDelta:
        {
            const float value[2] = { input.cursorDeltaX, input.cursorDeltaY };
            SetValue(effect, uniform, value, 2);
            break;
        }
        case UniformSource::MouseWheel:
        {
            const float low = annotated.min, high = annotated.max;
            float value[2];
            GetValue(effect, uniform, value, 2);
            value[1] = input.wheelDelta;
            value[0] += value[1] * annotated.step[0];
            if (low != high)
                value[0] = std::clamp(value[0], std::min(low, high), std::max(low, high));
            SetValue(effect, uniform, value, 2);
            break;
        }
        case UniformSource::OverlayOpen:
        {
            const int value = menuOpen;
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::OverlayActive:
        {
            const int value = menuOpen ? control(input.activeUniform, input.overlayActive) : 0;
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::OverlayHovered:
        {
            const int value = menuOpen ? control(input.hoveredUniform, input.overlayHovered) : 0;
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::Screenshot:
        {
            const int value = input.screenshot;
            SetValue(effect, uniform, &value, 1);
            break;
        }
        case UniformSource::DepthReady:
        {
            const int value = depthProvided;
            SetValue(effect, uniform, &value, 1);
            break;
        }
        }
    }
}

// GPU resources

VkSampler Runtime::Sampler(const reshadefx::sampler_desc& desc)
{
    std::vector<uint8_t> key(sizeof(desc));
    std::memcpy(key.data(), &desc, sizeof(desc));
    for (const auto& [existing, sampler] : samplers)
        if (existing == key)
            return sampler;

    const unsigned filter = static_cast<unsigned>(desc.filter);
    VkSamplerCreateInfo info{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    info.minFilter = (filter & 0x10) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.magFilter = (filter & 0x4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode = (filter & 0x1) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (desc.filter == reshadefx::filter_mode::anisotropic && gpu.anisotropy)
    {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = std::min(16.0f, gpu.properties.limits.maxSamplerAnisotropy);
    }
    info.addressModeU = AddressMode(desc.address_u);
    info.addressModeV = AddressMode(desc.address_v);
    info.addressModeW = AddressMode(desc.address_w);
    const float bias = gpu.properties.limits.maxSamplerLodBias;
    info.mipLodBias = std::clamp(desc.lod_bias, -bias, bias);
    info.minLod = std::clamp(desc.min_lod, 0.0f, 1000.0f);
    info.maxLod = std::clamp(desc.max_lod, info.minLod, 1000.0f);
    info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    VkSampler sampler = VK_NULL_HANDLE;
    if (vkCreateSampler(gpu.device, &info, nullptr, &sampler) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    samplers.emplace_back(std::move(key), sampler);
    return sampler;
}

fs::path Runtime::FindTexture(const std::string& source)
{
    if (!textureFilesScanned)
    {
        textureFiles = ScanTextures(settings.texturePaths);
        textureFilesScanned = true;
    }
    return FindTextureIn(textureFiles, source);
}

VkCommandBuffer Runtime::SetupCommands()
{
    if (!setup.commands)
        setup.commands = gpu.BeginCommands();
    return setup.commands;
}

// Submits what was recorded for new textures without waiting. Frames are submitted later on the same queue and
// start with a barrier, which orders them after it.
void Runtime::SubmitSetup()
{
    if (!setup.commands)
        return;
    VkFenceCreateInfo fenceInfo{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSubmitInfo submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO };
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &setup.commands;
    VkResult result = vkEndCommandBuffer(setup.commands);
    if (result == VK_SUCCESS)
        result = vkCreateFence(gpu.device, &fenceInfo, nullptr, &setup.fence);
    if (result == VK_SUCCESS)
        result = vkQueueSubmit(gpu.queue, 1, &submit, setup.fence);
    setups.push_back(std::move(setup));
    setup = {};
    if (result == VK_SUCCESS)
        return;
    // The new textures never got their first layout, so no effect may use them.
    if (result == VK_ERROR_DEVICE_LOST)
        gpu.ReportLost();
    else
        Report(LogLevel::Warning, "The graphics card could not prepare effects (Vulkan error %d).", result);
    DestroyAllGpu();
    for (Effect& effect : effects)
        effect.gpuFailed = effect.compiled;
}

void Runtime::ReleaseSetups(bool wait)
{
    std::erase_if(setups, [wait](Setup& done) {
        if (!wait && done.fence && vkGetFenceStatus(gpu.device, done.fence) == VK_NOT_READY)
            return false;
        if (done.fence)
            vkDestroyFence(gpu.device, done.fence, nullptr);
        vkFreeCommandBuffers(gpu.device, gpu.commandPool, 1, &done.commands);
        for (GpuBuffer& buffer : done.buffers)
            gpu.DestroyBuffer(buffer);
        return true;
    });
}

GpuImage* Runtime::Texture(const reshadefx::texture& texture, Effect& effect)
{
    if (texture.semantic == "COLOR")
        return &color;
    if (texture.semantic == "DEPTH")
        return &depth;
    if (!texture.semantic.empty())
        return &blank;

    const auto key = effect.textures.find(texture.unique_name);
    const auto found = key == effect.textures.end() ? sharedTextures.end() : sharedTextures.find(key->second);
    if (found == sharedTextures.end())
        return nullptr;
    SharedTexture& shared = found->second;
    GpuImage& image = shared.image;
    if (image.image && (!shared.renderTarget || image.target) && (!shared.storage || !image.storage.empty()))
        return &image;

    const reshadefx::texture_desc& desc = shared.desc;
    const VkFormat format = TextureFormat(desc.format);
    const VkImageType type = ImageType(desc.type);
    // Render targets are 2D in ReShade too.
    if (format == VK_FORMAT_UNDEFINED || (shared.renderTarget && type != VK_IMAGE_TYPE_2D))
    {
        Log(LogLevel::Warning, "%s: texture %s has a format or shape the host does not support.", effect.file.c_str(), texture.name.c_str());
        return nullptr;
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkFormatFeatureFlags features = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (shared.renderTarget)
    {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        features |= VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
    }
    if (shared.storage)
    {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        features |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    }
    if (!gpu.Supports(format, features))
    {
        Log(LogLevel::Warning, "%s: the graphics card cannot use texture %s's format this way.", effect.file.c_str(), texture.name.c_str());
        return nullptr;
    }

    if (image.image)
    {
        // An effect that came later uses the texture in a new way, so it is made again for every use, as ReShade
        // does. The effects that use it already make their objects again too.
        SubmitSetup();
        vkDeviceWaitIdle(gpu.device);
        ReleaseSetups(true);
        for (size_t user : shared.users)
            if (&effects[user] != &effect)
                DestroyGpu(effects[user]);
        gpu.DestroyImage(image);
    }

    const uint32_t levels = std::max<uint32_t>(1, desc.levels);
    VkCommandBuffer commands = SetupCommands();
    if (!commands || !gpu.CreateImage(image, desc.width, desc.height, levels, format, usage, type, desc.depth))
    {
        gpu.DestroyImage(image);
        Log(LogLevel::Warning, "%s: could not create texture %s.", effect.file.c_str(), texture.name.c_str());
        return nullptr;
    }
    InitLayout(commands, image);
    const VkClearColorValue zero{};
    const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
    vkCmdClearColorImage(commands, image.image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    if (shared.source.empty())
        return &image;

    // ImagesReady decodes the source before creating or replacing the texture.
    TextureImage loaded = std::move(shared.loaded);
    shared.loaded = {};
    if (loaded.pixels.empty() && loaded.error.empty())
        loaded.error = "image was not prepared";
    GpuBuffer upload;
    if (!loaded.error.empty())
        Log(LogLevel::Warning, "%s: could not load %s into texture %s: %s.", effect.file.c_str(), shared.source.c_str(), texture.name.c_str(),
            loaded.error.c_str());
    else if (gpu.CreateBuffer(upload, loaded.pixels.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
    {
        std::memcpy(upload.mapped, loaded.pixels.data(), loaded.pixels.size());
        FullBarrier(commands);
        VkBufferImageCopy copy{};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { image.width, image.height, image.depth };
        vkCmdCopyBufferToImage(commands, upload.buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        FullBarrier(commands);
        GenerateMipmaps(commands, image);
        setup.buffers.push_back(upload);
    }
    return &image;
}

void Runtime::GenerateMipmaps(VkCommandBuffer commands, const GpuImage& image)
{
    if (image.levels <= 1)
        return;
    // Formats that cannot be filtered, such as integer ones, scale by picking pixels instead. Those that cannot
    // be scaled at all keep empty mipmaps.
    VkFilter filter = VK_FILTER_LINEAR;
    if (!gpu.Supports(image.format, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
        filter = VK_FILTER_NEAREST;
    if (!gpu.Supports(image.format, VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT))
    {
        if (std::find(mipmapWarnings.begin(), mipmapWarnings.end(), image.format) == mipmapWarnings.end())
        {
            mipmapWarnings.push_back(image.format);
            Log(LogLevel::Warning, "The graphics card cannot make mipmaps of format %d, so effects see them empty.", image.format);
        }
        return;
    }
    for (uint32_t level = 1; level < image.levels; ++level)
    {
        VkImageBlit blit{};
        blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 };
        blit.srcOffsets[1] = { std::max(1, int(image.width >> (level - 1))), std::max(1, int(image.height >> (level - 1))),
                               std::max(1, int(image.depth >> (level - 1))) };
        blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
        blit.dstOffsets[1] = { std::max(1, int(image.width >> level)), std::max(1, int(image.height >> level)), std::max(1, int(image.depth >> level)) };
        vkCmdBlitImage(commands, image.image, VK_IMAGE_LAYOUT_GENERAL, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, filter);
        FullBarrier(commands);
    }
}

namespace
{
// A shader's code declares every global variable of its effect, also the ones a compute shader shares between its
// threads. Only compute shaders may have those, and Metal refuses a vertex or pixel shader that declares one, so they
// become ordinary variables there. Shaders made from the cache are changed too, since this runs on the way to the
// graphics card.
void MakeSharedVariablesPrivate(std::vector<uint32_t>& code)
{
    constexpr uint32_t kEntryPoint = 15, kTypePointer = 32, kVariable = 59, kCompute = 5, kWorkgroup = 4, kPrivate = 6;
    std::vector<size_t> classes;
    for (size_t at = 5; at < code.size();)
    {
        const uint32_t op = code[at] & 0xFFFF, words = code[at] >> 16;
        if (words == 0 || at + words > code.size())
            return;
        if (op == kEntryPoint && words > 1 && code[at + 1] == kCompute)
            return;
        if (op == kTypePointer && words > 2 && code[at + 2] == kWorkgroup)
            classes.push_back(at + 2);
        if (op == kVariable && words > 3 && code[at + 3] == kWorkgroup)
            classes.push_back(at + 3);
        at += words;
    }
    for (const size_t at : classes)
        code[at] = kPrivate;
}
} // namespace

bool Runtime::CreateGpu(Effect& effect)
{
    auto result = std::make_shared<EffectGpu>();
    EffectGpu& g = *result;
    const reshadefx::effect_module& module = effect.module;
    const auto fail = [&](const char* what, const std::string& where) {
        Report(LogLevel::Warning, "%s could not start: %s (%s).", effect.file.c_str(), what, where.c_str());
        effect.gpu = result;
        DestroyGpu(effect);
        effect.gpuFailed = true;
        return false;
    };

    if (!gpu.CreateBuffer(g.uniforms, std::max<VkDeviceSize>(16, effect.uniformData.size()), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true))
        return fail("no memory for its variables", effect.file);

    for (const auto& [name, compiled] : effect.spirv)
    {
        std::vector<uint32_t> code = compiled;
        MakeSharedVariablesPrivate(code);
        VkShaderModuleCreateInfo info{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        info.codeSize = code.size() * 4;
        info.pCode = code.data();
        VkShaderModule shader = VK_NULL_HANDLE;
        if (vkCreateShaderModule(gpu.device, &info, nullptr, &shader) != VK_SUCCESS)
            return fail("the graphics card rejected a shader", name);
        g.modules[name] = shader;
    }

    uint32_t passCount = 0, samplerCount = 0, storageCount = 0;
    for (const reshadefx::technique& technique : module.techniques)
        for (const reshadefx::pass& pass : technique.passes)
        {
            ++passCount;
            samplerCount += static_cast<uint32_t>(pass.texture_bindings.size());
            storageCount += static_cast<uint32_t>(pass.storage_bindings.size());
        }
    std::vector<VkDescriptorPoolSize> sizes = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, std::max(1u, passCount) } };
    if (samplerCount)
        sizes.push_back({ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, samplerCount });
    if (storageCount)
        sizes.push_back({ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, storageCount });
    VkDescriptorPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    poolInfo.maxSets = std::max(1u, passCount * 3);
    poolInfo.poolSizeCount = static_cast<uint32_t>(sizes.size());
    poolInfo.pPoolSizes = sizes.data();
    if (vkCreateDescriptorPool(gpu.device, &poolInfo, nullptr, &g.pool) != VK_SUCCESS)
        return fail("out of descriptors", effect.file);

    const auto findTexture = [&module](const std::string& uniqueName) -> const reshadefx::texture* {
        for (const reshadefx::texture& texture : module.textures)
            if (texture.unique_name == uniqueName)
                return &texture;
        return nullptr;
    };

    g.techniques.resize(module.techniques.size());
    for (size_t t = 0; t < module.techniques.size(); ++t)
    {
        bool stencilCleared = false;
        for (const reshadefx::pass& pass : module.techniques[t].passes)
        {
            PassGpu& p = g.techniques[t].emplace_back();
            p.compute = !pass.cs_entry_point.empty();
            p.clear = pass.clear_render_targets;
            p.mipmaps = pass.generate_mipmaps;
            p.vertices = pass.num_vertices;
            const std::string where = module.techniques[t].name + (pass.name.empty() ? "" : "/" + pass.name);

            // Render targets. A pass without any writes to the picture itself.
            std::vector<const GpuImage*> targets;
            std::vector<VkImageView> targetViews;
            std::vector<VkFormat> targetFormats;
            if (!p.compute)
            {
                for (int i = 0; i < 8; ++i)
                {
                    const std::string& name = pass.render_target_names[i];
                    const GpuImage* image = nullptr;
                    if (name.empty())
                    {
                        if (i != 0)
                            break;
                        image = &backbuffer;
                        p.toBackbuffer = true;
                    }
                    else
                    {
                        const reshadefx::texture* texture = findTexture(name);
                        if (texture && texture->semantic == "COLOR")
                        {
                            image = &backbuffer;
                            p.toBackbuffer = true;
                        }
                        else if (texture)
                            image = Texture(*texture, effect);
                        if (!image || image == &blank || image == &depth || !image->target)
                            return fail("a render target is missing", where);
                    }
                    targets.push_back(image);
                    const bool srgb = pass.srgb_write_enable && SrgbFormat(image->format) != image->format;
                    targetViews.push_back(srgb ? image->srgbTarget : image->target);
                    targetFormats.push_back(srgb ? SrgbFormat(image->format) : image->format);
                    if (image != &backbuffer)
                        p.written.push_back(image);
                }
                p.targetCount = static_cast<uint32_t>(targets.size());
                p.extent = { targets[0]->width, targets[0]->height };
            }

            // Set 0 holds the variables, set 1 the textures with their samplers and set 2 storage, as the SPIR-V
            // ReShade's compiler writes expects.
            std::vector<VkDescriptorSetLayoutBinding> bindings[3];
            bindings[0].push_back({ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr });
            for (const reshadefx::texture_binding& binding : pass.texture_bindings)
                bindings[1].push_back({ binding.entry_point_binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL, nullptr });
            for (const reshadefx::storage_binding& binding : pass.storage_bindings)
                bindings[2].push_back({ binding.entry_point_binding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_ALL, nullptr });
            for (int set = 0; set < 3; ++set)
            {
                VkDescriptorSetLayoutCreateInfo layoutInfo{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
                layoutInfo.bindingCount = static_cast<uint32_t>(bindings[set].size());
                layoutInfo.pBindings = bindings[set].data();
                if (vkCreateDescriptorSetLayout(gpu.device, &layoutInfo, nullptr, &p.setLayouts[set]) != VK_SUCCESS)
                    return fail("out of memory", where);
            }
            VkPipelineLayoutCreateInfo layoutInfo{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
            layoutInfo.setLayoutCount = 3;
            layoutInfo.pSetLayouts = p.setLayouts;
            if (vkCreatePipelineLayout(gpu.device, &layoutInfo, nullptr, &p.layout) != VK_SUCCESS)
                return fail("out of memory", where);

            VkDescriptorSetAllocateInfo allocation{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
            allocation.descriptorPool = g.pool;
            allocation.descriptorSetCount = 3;
            allocation.pSetLayouts = p.setLayouts;
            if (vkAllocateDescriptorSets(gpu.device, &allocation, p.sets) != VK_SUCCESS)
                return fail("out of descriptors", where);

            std::vector<VkDescriptorImageInfo> images;
            images.reserve(pass.texture_bindings.size() + pass.storage_bindings.size());
            std::vector<VkWriteDescriptorSet> writes;
            const VkDescriptorBufferInfo bufferInfo{ g.uniforms.buffer, 0, VK_WHOLE_SIZE };
            VkWriteDescriptorSet uniformWrite{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            uniformWrite.dstSet = p.sets[0];
            uniformWrite.descriptorCount = 1;
            uniformWrite.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            uniformWrite.pBufferInfo = &bufferInfo;
            writes.push_back(uniformWrite);

            for (size_t i = 0; i < pass.texture_bindings.size(); ++i)
            {
                const reshadefx::texture_binding& binding = pass.texture_bindings[i];
                const reshadefx::sampler& sampler = module.samplers[binding.index];
                const reshadefx::texture* texture = findTexture(sampler.texture_name);
                const GpuImage* image = texture ? Texture(*texture, effect) : nullptr;
                if (!image)
                    return fail("a texture is missing", where);
                // A texture cannot be read while this pass writes it. Direct3D reads zero then, and so does this.
                if (std::find(targets.begin(), targets.end(), image) != targets.end())
                    image = &blank;
                VkDescriptorImageInfo info{};
                info.sampler = Sampler(sampler);
                if (!info.sampler)
                    return fail("out of samplers", where);
                info.imageView = binding.srgb ? image->srgbView : image->view;
                info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                images.push_back(info);
                VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                write.dstSet = p.sets[1];
                write.dstBinding = binding.entry_point_binding;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                write.pImageInfo = &images.back();
                writes.push_back(write);
            }
            for (const reshadefx::storage_binding& binding : pass.storage_bindings)
            {
                const reshadefx::storage& storage = module.storages[binding.index];
                const reshadefx::texture* texture = findTexture(storage.texture_name);
                const GpuImage* image = texture ? Texture(*texture, effect) : nullptr;
                if (!image || storage.level >= image->storage.size())
                    return fail("a storage texture is missing", where);
                p.written.push_back(image);
                VkDescriptorImageInfo info{};
                info.imageView = image->storage[storage.level];
                info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                images.push_back(info);
                VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                write.dstSet = p.sets[2];
                write.dstBinding = binding.entry_point_binding;
                write.descriptorCount = 1;
                write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                write.pImageInfo = &images.back();
                writes.push_back(write);
            }
            vkUpdateDescriptorSets(gpu.device, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

            if (p.compute)
            {
                const auto shader = g.modules.find(pass.cs_entry_point);
                if (shader == g.modules.end())
                    return fail("its compute shader is missing", where);
                VkComputePipelineCreateInfo info{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
                info.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
                info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                info.stage.module = shader->second;
                info.stage.pName = pass.cs_entry_point.c_str();
                info.layout = p.layout;
                if (vkCreateComputePipelines(gpu.device, pipelineCache, 1, &info, nullptr, &p.pipeline) != VK_SUCCESS)
                    return fail("the graphics card rejected a compute shader", where);
                p.dispatch[0] = std::max(1u, pass.viewport_width);
                p.dispatch[1] = std::max(1u, pass.viewport_height);
                p.dispatch[2] = std::max(1u, pass.viewport_dispatch_z);
                continue;
            }

            VkFramebufferCreateInfo framebufferInfo{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
            framebufferInfo.width = p.extent.width;
            framebufferInfo.height = p.extent.height;
            framebufferInfo.layers = 1;
            for (const GpuImage* target : targets)
            {
                framebufferInfo.width = std::min(framebufferInfo.width, target->width);
                framebufferInfo.height = std::min(framebufferInfo.height, target->height);
            }
            const VkViewport viewport{ 0, 0, float(pass.viewport_width ? pass.viewport_width : framebufferInfo.width),
                                       float(pass.viewport_height ? pass.viewport_height : framebufferInfo.height), 0, 1 };

            // Passes as big as the picture use the stencil, as in ReShade, and the first of a technique clears it.
            if (pass.stencil_enable)
            {
                p.stencil = stencil.image && viewport.width == float(width) && viewport.height == float(height) &&
                            framebufferInfo.width == width && framebufferInfo.height == height;
                p.clearStencil = p.stencil && !stencilCleared;
                stencilCleared |= p.stencil;
                if (!stencil.image)
                    Log(LogLevel::Info, "%s (%s) uses stencil, which the graphics card does not have.", effect.file.c_str(), where.c_str());
            }

            std::vector<VkAttachmentDescription> attachments;
            std::vector<VkAttachmentReference> references;
            for (uint32_t i = 0; i < p.targetCount; ++i)
            {
                VkAttachmentDescription attachment{};
                attachment.format = targetFormats[i];
                attachment.samples = VK_SAMPLE_COUNT_1_BIT;
                attachment.loadOp = p.clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                attachment.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
                attachment.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
                attachments.push_back(attachment);
                references.push_back({ i, VK_IMAGE_LAYOUT_GENERAL });
            }
            const VkAttachmentReference stencilReference{ p.targetCount, VK_IMAGE_LAYOUT_GENERAL };
            if (p.stencil)
            {
                VkAttachmentDescription attachment{};
                attachment.format = stencilFormat;
                attachment.samples = VK_SAMPLE_COUNT_1_BIT;
                attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                attachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                attachment.stencilLoadOp = p.clearStencil ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
                attachment.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
                attachment.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
                attachments.push_back(attachment);
                targetViews.push_back(stencil.target);
            }
            VkSubpassDescription subpass{};
            subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpass.colorAttachmentCount = p.targetCount;
            subpass.pColorAttachments = references.data();
            subpass.pDepthStencilAttachment = p.stencil ? &stencilReference : nullptr;
            VkRenderPassCreateInfo passInfo{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
            passInfo.attachmentCount = static_cast<uint32_t>(attachments.size());
            passInfo.pAttachments = attachments.data();
            passInfo.subpassCount = 1;
            passInfo.pSubpasses = &subpass;
            if (vkCreateRenderPass(gpu.device, &passInfo, nullptr, &p.renderPass) != VK_SUCCESS)
                return fail("out of memory", where);

            framebufferInfo.renderPass = p.renderPass;
            framebufferInfo.attachmentCount = static_cast<uint32_t>(targetViews.size());
            framebufferInfo.pAttachments = targetViews.data();
            if (vkCreateFramebuffer(gpu.device, &framebufferInfo, nullptr, &p.framebuffer) != VK_SUCCESS)
                return fail("out of memory", where);

            const auto vs = g.modules.find(pass.vs_entry_point);
            const auto ps = pass.ps_entry_point.empty() ? g.modules.end() : g.modules.find(pass.ps_entry_point);
            if (vs == g.modules.end())
                return fail("its vertex shader is missing", where);
            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs->second;
            stages[0].pName = pass.vs_entry_point.c_str();
            uint32_t stageCount = 1;
            if (ps != g.modules.end())
            {
                stages[1] = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
                stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                stages[1].module = ps->second;
                stages[1].pName = pass.ps_entry_point.c_str();
                stageCount = 2;
            }

            VkPipelineVertexInputStateCreateInfo vertexInput{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
            VkPipelineInputAssemblyStateCreateInfo assembly{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
            assembly.topology = Topology(pass.topology);
            const VkRect2D scissor{ { 0, 0 }, { framebufferInfo.width, framebufferInfo.height } };
            VkPipelineViewportStateCreateInfo viewportState{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
            viewportState.viewportCount = 1;
            viewportState.pViewports = &viewport;
            viewportState.scissorCount = 1;
            viewportState.pScissors = &scissor;
            VkPipelineRasterizationStateCreateInfo raster{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = VK_CULL_MODE_NONE;
            raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
            raster.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo multisample{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState blends[8]{};
            for (uint32_t i = 0; i < p.targetCount; ++i)
            {
                const uint32_t s = gpu.independentBlend ? i : 0;
                blends[i].blendEnable = pass.blend_enable[s];
                blends[i].srcColorBlendFactor = BlendFactor(pass.source_color_blend_factor[s]);
                blends[i].dstColorBlendFactor = BlendFactor(pass.dest_color_blend_factor[s]);
                blends[i].colorBlendOp = BlendOp(pass.color_blend_op[s]);
                blends[i].srcAlphaBlendFactor = BlendFactor(pass.source_alpha_blend_factor[s]);
                blends[i].dstAlphaBlendFactor = BlendFactor(pass.dest_alpha_blend_factor[s]);
                blends[i].alphaBlendOp = BlendOp(pass.alpha_blend_op[s]);
                blends[i].colorWriteMask = pass.render_target_write_mask[s] & 0xF;
            }
            VkPipelineColorBlendStateCreateInfo blend{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
            blend.attachmentCount = p.targetCount;
            blend.pAttachments = blends;
            // Depth is never tested: only the stencil part of the attachment is used.
            VkPipelineDepthStencilStateCreateInfo depthStencil{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
            depthStencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
            depthStencil.stencilTestEnable = VK_TRUE;
            depthStencil.front = { StencilOp(pass.stencil_fail_op), StencilOp(pass.stencil_pass_op), StencilOp(pass.stencil_depth_fail_op),
                                   CompareOp(pass.stencil_comparison_func), pass.stencil_read_mask, pass.stencil_write_mask,
                                   pass.stencil_reference_value };
            depthStencil.back = depthStencil.front;

            VkGraphicsPipelineCreateInfo info{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
            info.stageCount = stageCount;
            info.pStages = stages;
            info.pVertexInputState = &vertexInput;
            info.pInputAssemblyState = &assembly;
            info.pViewportState = &viewportState;
            info.pRasterizationState = &raster;
            info.pMultisampleState = &multisample;
            info.pDepthStencilState = p.stencil ? &depthStencil : nullptr;
            info.pColorBlendState = &blend;
            info.layout = p.layout;
            info.renderPass = p.renderPass;
            if (vkCreateGraphicsPipelines(gpu.device, pipelineCache, 1, &info, nullptr, &p.pipeline) != VK_SUCCESS)
                return fail("the graphics card rejected a shader", where);
        }
    }

    effect.gpu = std::move(result);
    Log(LogLevel::Info, "%s is ready.", effect.file.c_str());
    return true;
}

// Whether the images the effect's textures load are decoded. Those of effects the preset did not use when they
// compiled are decoded on a thread of their own, and the effect waits for them.
bool Runtime::ImagesReady(Effect& effect)
{
    bool ready = true;
    for (const auto& [name, key] : effect.textures)
    {
        SharedTexture& shared = sharedTextures.at(key);
        const bool imageReady = shared.image.image && (!shared.renderTarget || shared.image.target) &&
                                (!shared.storage || !shared.image.storage.empty());
        if (shared.source.empty() || imageReady || !shared.loaded.pixels.empty() || !shared.loaded.error.empty())
            continue;
        if (!shared.decoding.valid())
        {
            const auto decoding = std::count_if(sharedTextures.begin(), sharedTextures.end(), [](const auto& entry) {
                const auto& future = entry.second.decoding;
                return future.valid() && future.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
            });
            if (decoding >= 2)
            {
                ready = false;
                continue;
            }
            try
            {
                std::packaged_task<TextureImage()> task([desc = shared.desc, file = FindTexture(shared.source)] { return DecodeTexture(desc, file); });
                auto future = task.get_future();
                std::thread(std::move(task)).detach();
                shared.decoding = std::move(future);
            }
            catch (const std::exception&)
            {
                shared.loaded.error = "could not start image decoding";
                continue;
            }
        }
        if (shared.decoding.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            try
            {
                shared.loaded = shared.decoding.get();
            }
            catch (const std::exception&)
            {
                shared.loaded.error = "could not decode image";
            }
        }
        else
            ready = false;
    }
    return ready;
}

// Prepares the effects that are on outside the frame, as far as the time allows.
void Runtime::PrepareEffects(std::chrono::steady_clock::duration budget)
{
    if (!width || !height || gpu.lost)
    {
        preparingEffects = false;
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    for (const Technique& technique : techniques)
    {
        Effect& effect = effects[technique.effect];
        if (!technique.enabled || !effect.compiled || effect.gpu || effect.gpuFailed || !ImagesReady(effect))
            continue;
        if (std::chrono::steady_clock::now() - start > budget)
            break;
        // The graphics card's driver builds each pipeline here, which can take seconds.
        watchdog::Stage("preparing an effect", effect.file);
        CreateGpu(effect);
    }
    SubmitSetup();
    preparingEffects = std::any_of(techniques.begin(), techniques.end(), [this](const Technique& technique) {
        const Effect& effect = effects[technique.effect];
        return technique.enabled && effect.compiled && !effect.gpu && !effect.gpuFailed;
    });
}

void Runtime::DestroyGpu(Effect& effect)
{
    if (!effect.gpu)
        return;
    EffectGpu& g = *effect.gpu;
    for (auto& passes : g.techniques)
        for (PassGpu& p : passes)
        {
            vkDestroyPipeline(gpu.device, p.pipeline, nullptr);
            vkDestroyFramebuffer(gpu.device, p.framebuffer, nullptr);
            vkDestroyRenderPass(gpu.device, p.renderPass, nullptr);
            vkDestroyPipelineLayout(gpu.device, p.layout, nullptr);
            for (VkDescriptorSetLayout layout : p.setLayouts)
                vkDestroyDescriptorSetLayout(gpu.device, layout, nullptr);
        }
    for (auto& [name, shader] : g.modules)
        vkDestroyShaderModule(gpu.device, shader, nullptr);
    if (g.pool)
        vkDestroyDescriptorPool(gpu.device, g.pool, nullptr);
    gpu.DestroyBuffer(g.uniforms);
    effect.gpu.reset();
}

// Keeps which effects share which texture, which the effects' own data refers to.
void Runtime::DestroyAllGpu()
{
    if (!gpu.device)
        return;
    // Commands not submitted yet only prepare the textures destroyed here, so they are dropped.
    if (setup.commands)
    {
        vkEndCommandBuffer(setup.commands);
        setups.push_back(std::move(setup));
        setup = {};
    }
    vkDeviceWaitIdle(gpu.device);
    ReleaseSetups(true);
    for (Effect& effect : effects)
    {
        DestroyGpu(effect);
        effect.gpuFailed = false;
    }
    for (auto& [name, texture] : sharedTextures)
        gpu.DestroyImage(texture.image);
}

// Rendering

namespace
{
// Images written outside Vulkan, such as dma-bufs the X server draws to, change hands with a queue family
// ownership transfer around each use.
void TransferForeign(VkCommandBuffer commands, VkImage image, bool acquire)
{
    const uint32_t outside = gpu.foreignQueue ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    VkImageMemoryBarrier barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    barrier.srcAccessMask = acquire ? 0 : VK_ACCESS_TRANSFER_READ_BIT;
    barrier.dstAccessMask = acquire ? VK_ACCESS_TRANSFER_READ_BIT : 0;
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcQueueFamilyIndex = acquire ? outside : gpu.queueFamily;
    barrier.dstQueueFamilyIndex = acquire ? gpu.queueFamily : outside;
    barrier.image = image;
    barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &barrier);
}

void CopySource(VkCommandBuffer commands, const Runtime::Source& source, VkImage target, uint32_t width, uint32_t height)
{
    if (source.foreign)
        TransferForeign(commands, source.image, true);
    VkImageCopy region{};
    region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.srcOffset = { int32_t(source.x), int32_t(source.y), 0 };
    region.dstSubresource = region.srcSubresource;
    region.extent = { width, height, 1 };
    vkCmdCopyImage(commands, source.image, VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    if (source.foreign)
        TransferForeign(commands, source.image, false);
}
} // namespace

void Runtime::CopyIn(VkCommandBuffer commands, const Source& source, bool effects)
{
    if (!width || !height)
        return;
    ReleaseSetups(false);
    FullBarrier(commands);
    // A picture of another size than the effects', below the game's resolution or waiting for effects of its own size,
    // comes in at its size and is scaled to theirs. Halving is a linear blit's 2x2 average, a box filter.
    const bool scaling = scaled.image != VK_NULL_HANDLE;
    const GpuImage& target = scaling ? scaled : backbuffer;
    const GpuBuffer& upload = scaling ? scaledStaging : staging;
    const uint32_t width = target.width, height = target.height;
    if (source.image)
        // Straight from the capture on the graphics card. Alpha is whatever the window has, as in games where
        // ReShade runs.
        CopySource(commands, source, target.image, width, height);
    else if ((source.pixels || source.memory) && upload.mapped)
    {
        if (source.pixels)
            std::memcpy(upload.mapped, source.pixels, size_t(width) * height * 4);
        else
            // From the platform's buffer in one pass, rather than copying it out first.
            for (uint32_t y = 0; y < height; ++y)
            {
                const uint32_t* row = reinterpret_cast<const uint32_t*>(source.memory + y * source.stride);
                uint32_t* out = static_cast<uint32_t*>(upload.mapped) + size_t(y) * width;
                for (uint32_t x = 0; x < width; ++x)
                    out[x] = row[x] | 0xFF000000u;
            }
        VkBufferImageCopy copy{};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { width, height, 1 };
        vkCmdCopyBufferToImage(commands, upload.buffer, target.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    }
    if (scaling)
    {
        FullBarrier(commands);
        VkImageBlit blit{};
        blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        blit.srcOffsets[1] = { int32_t(width), int32_t(height), 1 };
        blit.dstSubresource = blit.srcSubresource;
        blit.dstOffsets[1] = { int32_t(backbuffer.width), int32_t(backbuffer.height), 1 };
        vkCmdBlitImage(commands, scaled.image, VK_IMAGE_LAYOUT_GENERAL, backbuffer.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    }
    FullBarrier(commands);
    // Detection learns from the picture while effects are off too, and only the fill waits for them.
    uimask::Fill(commands, backbuffer, effects, hdr ? sdrWhite : 0);
}

void Runtime::RenderEffects(VkCommandBuffer commands, bool enabled)
{
    if (!width || !height)
        return;
    const auto now = std::chrono::steady_clock::now();
    frameTime = std::chrono::duration<float, std::milli>(now - lastFrame).count();
    lastFrame = now;
    ++frameCount;
    const uint32_t slot = frameCount % kTimedFrames;
    ReadTimestamps(slot);
    const bool timing = timestamps && timeTechniques && enabled;
    const uint32_t firstQuery = slot * kTimedTechniques * 2;
    if (timing)
        vkCmdResetQueryPool(commands, timestamps, firstQuery, kTimedTechniques * 2);
    if (!enabled)
    {
        uimask::Restore(commands, backbuffer);
        return;
    }
    HandleToggleKeys();

    const auto runs = [this](const Technique& technique) {
        const Effect& effect = effects[technique.effect];
        return technique.enabled && !(input.screenshot && !technique.enabledInScreenshot) && effect.compiled && !effect.gpuFailed;
    };
    bool colorStale = true;
    for (Technique& technique : techniques)
    {
        if (!runs(technique))
            continue;
        Effect& effect = effects[technique.effect];
        if (!effect.gpu)
            continue;
        EffectGpu& g = *effect.gpu;
        if (g.updatedFrame != frameCount)
        {
            UpdateSpecialUniforms(effect);
            std::memcpy(g.uniforms.mapped, effect.uniformData.data(), std::min<size_t>(effect.uniformData.size(), g.uniforms.size));
            g.updatedFrame = frameCount;
        }

        // Written once everything before has finished, which the barriers after every pass keep to this technique.
        std::vector<TimedTechnique>& timed = timedTechniques[slot];
        const bool measured = timing && timed.size() < kTimedTechniques;
        const uint32_t query = firstQuery + static_cast<uint32_t>(timed.size()) * 2;
        if (measured)
        {
            timed.push_back({ static_cast<size_t>(&technique - techniques.data()), technique.effect, technique.name });
            vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, query);
        }
        for (const PassGpu& p : g.techniques[technique.index])
        {
            if (colorStale)
            {
                VkImageCopy region{};
                region.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
                region.dstSubresource = region.srcSubresource;
                region.extent = { width, height, 1 };
                vkCmdCopyImage(commands, backbuffer.image, VK_IMAGE_LAYOUT_GENERAL, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
                FullBarrier(commands);
                colorStale = false;
            }

            const VkPipelineBindPoint bindPoint = p.compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
            vkCmdBindPipeline(commands, bindPoint, p.pipeline);
            vkCmdBindDescriptorSets(commands, bindPoint, p.layout, 0, 3, p.sets, 0, nullptr);
            if (p.compute)
                vkCmdDispatch(commands, p.dispatch[0], p.dispatch[1], p.dispatch[2]);
            else
            {
                // Clear values for the targets, then the stencil, which clears to zero.
                VkClearValue clears[9]{};
                VkRenderPassBeginInfo begin{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
                begin.renderPass = p.renderPass;
                begin.framebuffer = p.framebuffer;
                begin.renderArea.extent = p.extent;
                begin.clearValueCount = p.clearStencil ? p.targetCount + 1 : p.clear ? p.targetCount : 0;
                begin.pClearValues = clears;
                vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
                vkCmdDraw(commands, p.vertices, 1, 0, 0);
                vkCmdEndRenderPass(commands);
            }
            FullBarrier(commands);
            if (p.toBackbuffer)
                colorStale = true;
            if (p.mipmaps)
                for (const GpuImage* image : p.written)
                    GenerateMipmaps(commands, *image);
        }
        if (measured)
            vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, query + 1);
        // A technique with a timeout turns itself off once it has run that long.
        if (technique.timeout > 0 && (technique.timeLeft -= frameTime) <= 0)
            Enable(technique, false);
    }
    uimask::Restore(commands, backbuffer);
}

// Smooths each technique's time with what a slot measured, kTimedFrames frames ago. A technique the slot did not time
// has no time, so one turned off, or timing that stopped, shows none.
void Runtime::ReadTimestamps(uint32_t slot)
{
    std::vector<TimedTechnique>& timed = timedTechniques[slot];
    std::array<uint64_t, kTimedTechniques * 4> results{}; // each query's value, then whether it is there
    bool read = false;
    if (!timed.empty() && !gpu.lost)
    {
        const VkResult result = vkGetQueryPoolResults(gpu.device, timestamps, slot * kTimedTechniques * 2, static_cast<uint32_t>(timed.size() * 2),
                                                      sizeof(results), results.data(), sizeof(uint64_t) * 2,
                                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        read = result == VK_SUCCESS || result == VK_NOT_READY;
    }
    // Timed in the order they run, so the slot's techniques come up in order.
    size_t next = 0;
    for (size_t i = 0; i < techniques.size(); ++i)
    {
        Technique& technique = techniques[i];
        if (next >= timed.size() || timed[next].technique != i)
        {
            technique.gpuMs = 0;
            continue;
        }
        const TimedTechnique& entry = timed[next];
        const uint64_t* values = &results[next * 4];
        ++next;
        // Moved or loaded again since.
        if (entry.effect != technique.effect || entry.name != technique.name)
            technique.gpuMs = 0;
        // Not there yet keeps the time it had.
        else if (read && values[1] && values[3])
        {
            const float ms = static_cast<float>(static_cast<double>((values[2] - values[0]) & timestampMask) * tickMs);
            technique.gpuMs = technique.gpuMs > 0 ? technique.gpuMs + (ms - technique.gpuMs) * 0.1f : ms;
        }
    }
    timed.clear();
}

std::vector<uint8_t> Runtime::ReadOutput()
{
    return ReadImage(backbuffer.image, 0, 0, false);
}

std::vector<uint8_t> Runtime::ReadSource(const Source& source)
{
    if (!scaled.image)
        return source.image ? ReadImage(source.image, source.x, source.y, source.foreign) : std::vector<uint8_t>();
    // The picture CopyIn took is still in scaled, so it is scaled again into COLOR, which every frame's first pass
    // copies the output into anyway, and read from there.
    VkCommandBuffer commands = gpu.BeginCommands();
    if (!commands)
        return {};
    FullBarrier(commands);
    VkImageBlit blit{};
    blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    blit.srcOffsets[1] = { int32_t(scaled.width), int32_t(scaled.height), 1 };
    blit.dstSubresource = blit.srcSubresource;
    blit.dstOffsets[1] = { int32_t(color.width), int32_t(color.height), 1 };
    vkCmdBlitImage(commands, scaled.image, VK_IMAGE_LAYOUT_GENERAL, color.image, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
    if (!gpu.SubmitAndWait(commands))
        return {};
    return ReadImage(color.image, 0, 0, false);
}

// Copies width by height pixels at (x, y) of a BGRA image, or an scRGB one while Hdr, into memory, as RGBA. Waits for
// this copy only: the barrier before it orders it after the frames submitted before.
std::vector<uint8_t> Runtime::ReadImage(VkImage image, uint32_t x, uint32_t y, bool foreign)
{
    std::vector<uint8_t> pixels;
    if (!width || !height || !image)
        return pixels;
    const VkDeviceSize size = VkDeviceSize(width) * height * (hdr ? 8 : 4);
    if (readback.size != size)
    {
        gpu.DestroyBuffer(readback);
        if (!gpu.CreateBuffer(readback, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, true))
            return pixels;
    }
    VkCommandBuffer commands = gpu.BeginCommands();
    if (!commands)
        return pixels;
    FullBarrier(commands);
    if (foreign)
        TransferForeign(commands, image, true);
    VkBufferImageCopy copy{};
    copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    copy.imageOffset = { int32_t(x), int32_t(y), 0 };
    copy.imageExtent = { width, height, 1 };
    vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_GENERAL, readback.buffer, 1, &copy);
    if (foreign)
        TransferForeign(commands, image, false);
    VkMemoryBarrier toHost{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &toHost, 0, nullptr, 0, nullptr);
    if (!gpu.SubmitAndWait(commands))
        return pixels;
    gpu.Invalidate(readback);
    if (hdr)
    {
        // RGBA in half floats, turned into SDR as capture does: divided by SDR white, clamped and encoded as sRGB. Each
        // half float's value is looked up, which is faster than working out every pixel.
        std::vector<uint8_t> encoded(65536);
        for (uint32_t bits = 0; bits < encoded.size(); ++bits)
        {
            const uint32_t exponent = (bits >> 10) & 0x1F, mantissa = bits & 0x3FF;
            float value = std::numeric_limits<float>::infinity();
            if (exponent == 0)
                value = std::ldexp(float(mantissa), -24);
            else if (exponent < 31)
                value = std::ldexp(float(mantissa | 0x400), int(exponent) - 25);
            // Below zero, and not a number, is black.
            value = (bits & 0x8000) || (exponent == 31 && mantissa) ? 0 : std::min(value / sdrWhite, 1.0f);
            const float srgb = value <= 0.0031308f ? value * 12.92f : 1.055f * std::pow(value, 1 / 2.4f) - 0.055f;
            encoded[bits] = static_cast<uint8_t>(std::lround(srgb * 255));
        }
        const uint16_t* halves = static_cast<const uint16_t*>(readback.mapped);
        pixels.resize(size / 2);
        for (size_t i = 0; i < pixels.size(); i += 4)
        {
            for (size_t c = 0; c < 3; ++c)
                pixels[i + c] = encoded[halves[i + c]];
            pixels[i + 3] = 255;
        }
        return pixels;
    }
    pixels.resize(size);
    std::memcpy(pixels.data(), readback.mapped, size);
    for (size_t i = 0; i < size; i += 4)
    {
        std::swap(pixels[i], pixels[i + 2]);
        pixels[i + 3] = 255;
    }
    return pixels;
}
} // namespace fx
