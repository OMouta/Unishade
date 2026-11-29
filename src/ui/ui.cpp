// The launcher, in its window and over the game as the menu, which launcher_ui.cpp draws the same on every platform.
// This fills in what it shows and carries out what the user does, and draws the short messages at the bottom of the
// game.

#define IMGUI_DEFINE_MATH_OPERATORS
#include "ui/ui.h"
#ifdef _WIN32
#include "discord/discord.h"
#endif
#ifdef __APPLE__
#include "platform/macos/emoji_macos.h"
#endif
#include "app/log.h"
#include "base/image.h"
#include "effects/uimask.h"
#include "gpu/backdrop.h"
#include "net/update.h"
#include "ui/debug_view.h"
#include "ui/kit.h"
#include "ui/launcher_ui.h"
#include "ui/menu_layout.h"
#include "ui/theme.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_vulkan.h>
#include <stb_image.h>
#include <stb_image_write.h>
#ifdef _WIN32
#define strcasecmp _stricmp
#else
#include <strings.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <future>
#include <initializer_list>
#include <limits>
#include <map>
#include <mutex>
#include <memory>
#include <set>
#include <thread>
#include <tuple>
#include <utility>

// assets/Unishade.png, which the build puts into the program.
extern const unsigned char kLogoPng[];
extern const unsigned kLogoPngSize;
#ifndef __APPLE__
// The icon of the program's windows: the logo, or a beta's own icon.
extern const unsigned char* const kIconPng;
extern const unsigned kIconPngSize;
#endif
// assets/fonts, which the build puts into the program too.
extern const unsigned char kBricolageRegular[];
extern const unsigned kBricolageRegularSize;
extern const unsigned char kBricolageSemiBold[];
extern const unsigned kBricolageSemiBoldSize;
extern const unsigned char kBricolageExtraBold[];
extern const unsigned kBricolageExtraBoldSize;

namespace
{
using namespace kit;

// How long a removed game can be put back.
constexpr double kUndoSeconds = 8;
// The presets folder is read this often while the launcher shows.
constexpr double kPresetsInterval = 2;

// Reads the presets folder and Unishade.ini again for the launcher's next frame, after the user changed them.
void RefreshLauncher();

// Help is given on the Unishade Discord server.
constexpr char kHelpUrl[] = "https://discord.gg/wVbVUdENas";

// A picture drawn in a window, made at the size it is drawn. Each takes a set from Dear ImGui's descriptor pool,
// which also holds its fonts, so a window has at most kMaxPictures.
constexpr size_t kMaxPictures = 192;
constexpr uint32_t kDescriptorPoolSize = kMaxPictures + 64;
constexpr char kLogoPicture[] = "logo";
// Then an official add-on's Id: its icon as the program has it.

struct DecodedPicture
{
    image::Memory memory;
    std::vector<uint8_t> rgba;
    ImU32 tint = 0;
};

struct GpuPicture
{
    GpuImage image;
    GpuBuffer upload; // kept until this window's frame fence completes
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::future<DecodedPicture> decoding;
    bool requested = false;
    bool used = false; // drawn since ForgetPictures last looked
    ImU32 tint = 0;    // the average color of the pixels that show
};

// The logo, and folders' logos, of each window's Dear ImGui context, by folder and size in pixels: the launcher draws
// a game's icon at more than one size. A folder without a logo keeps an empty entry until it is looked for again.
struct PictureSet
{
    std::map<std::pair<std::string, int>, GpuPicture> pictures;
    VkCommandBuffer commands = VK_NULL_HANDLE;
};
std::map<ImGuiContext*, PictureSet> pictureSets;

std::map<std::pair<std::string, int>, GpuPicture>& Pictures()
{
    return pictureSets[ImGui::GetCurrentContext()].pictures;
}

launcher::Level LevelOf(LogLevel level)
{
    static_assert(static_cast<int>(LogLevel::Ok) == static_cast<int>(launcher::Level::Ok) &&
                  static_cast<int>(LogLevel::Error) == static_cast<int>(launcher::Level::Error));
    return static_cast<launcher::Level>(level);
}

// Pictures

void DestroyPicture(GpuPicture& picture)
{
    if (picture.set)
        ImGui_ImplVulkan_RemoveTexture(picture.set);
    gpu.DestroyBuffer(picture.upload);
    gpu.DestroyImage(picture.image);
    picture = {};
}

// Averages the pixels each pixel of the result covers, weighted by alpha so transparent edges stay clean.
std::vector<uint8_t> Shrink(const uint8_t* rgba, int width, int height, int size)
{
    std::vector<uint8_t> result(size_t(size) * size * 4);
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x)
        {
            const int x0 = x * width / size, x1 = std::max(x0 + 1, (x + 1) * width / size);
            const int y0 = y * height / size, y1 = std::max(y0 + 1, (y + 1) * height / size);
            uint64_t color[3] = {}, alpha = 0;
            for (int sy = y0; sy < y1; ++sy)
                for (int sx = x0; sx < x1; ++sx)
                {
                    const uint8_t* pixel = rgba + (size_t(sy) * width + sx) * 4;
                    for (int c = 0; c < 3; ++c)
                        color[c] += uint64_t(pixel[c]) * pixel[3];
                    alpha += pixel[3];
                }
            uint8_t* out = &result[(size_t(y) * size + x) * 4];
            for (int c = 0; c < 3; ++c)
                out[c] = alpha ? uint8_t(color[c] / alpha) : 0;
            out[3] = uint8_t(alpha / (uint64_t(x1 - x0) * uint64_t(y1 - y0)));
        }
    return result;
}

// The picture a key names as RGBA: the logo, an official add-on's icon, a folder's logo.png, a picture's file, or on
// Windows the icon of a program's file.
bool IsProgram(const std::string& file)
{
    return file.size() > 4 && (file.ends_with(".exe") || file.ends_with(".EXE"));
}

std::vector<uint8_t> ReadPicture(const std::string& key, int& width, int& height)
{
    const fs::path path(key);
    std::error_code error;
#ifdef _WIN32
    if (IsProgram(key))
    {
        platform::Icon icon = platform::FileIcon(key);
        width = icon.width;
        height = icon.height;
        return std::move(icon.rgba);
    }
#endif
    image::Pixels pixels;
    if (key == kLogoPicture)
        pixels = image::Decode(std::string_view(reinterpret_cast<const char*>(kLogoPng), kLogoPngSize));
    else
        pixels = image::Read(fs::is_directory(path, error) ? path / "logo.png" : path);
    if (!pixels.data)
        return {};
    width = pixels.width;
    height = pixels.height;
    const uint8_t* data = static_cast<const uint8_t*>(pixels.data.get());
    return { data, data + size_t(width) * height * 4 };
}

// The logo, or the picture a key names, at a size in the window's own units. Invalid when there is none.
ImTextureID PictureTexture(const std::string& key, float drawn)
{
    const int size = static_cast<int>(std::round(drawn * ImGui::GetIO().DisplayFramebufferScale.x));
    auto& pictures = Pictures();
    const auto entry = pictures.try_emplace({ key, size }).first;
    GpuPicture& picture = entry->second;
    picture.used = true;
    if (picture.set || size <= 0 || size > 1024)
        return (ImTextureID)picture.set;
    if (std::count_if(pictures.begin(), pictures.end(), [](const auto& other) { return other.second.set != VK_NULL_HANDLE; }) >=
        std::ptrdiff_t(kMaxPictures))
        return ImTextureID_Invalid;
    if (!picture.requested)
    {
        size_t pending = 0;
        for (const auto& [context, set] : pictureSets)
            for (const auto& [name, other] : set.pictures)
                if (other.decoding.valid() && other.decoding.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                    ++pending;
        if (pending >= 2)
            return ImTextureID_Invalid;
        picture.requested = true;
        try
        {
            picture.decoding = std::async(std::launch::async, [key, size] {
                DecodedPicture result;
                int width = 0, height = 0;
                const std::vector<uint8_t> pixels = ReadPicture(key, width, height);
                if (pixels.empty() || !result.memory.Resize(size_t(size) * size * 4))
                    return result;
                result.rgba = Shrink(pixels.data(), width, height, size);
                uint64_t sums[3] = {}, weight = 0;
                for (size_t i = 0; i < result.rgba.size(); i += 4)
                {
                    for (int c = 0; c < 3; ++c)
                        sums[c] += uint64_t(result.rgba[i + c]) * result.rgba[i + 3];
                    weight += result.rgba[i + 3];
                }
                if (weight)
                    result.tint = IM_COL32(sums[0] / weight, sums[1] / weight, sums[2] / weight, 255);
                return result;
            });
        }
        catch (const std::exception&)
        {
            return ImTextureID_Invalid;
        }
    }
    if (!picture.decoding.valid() || picture.decoding.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return ImTextureID_Invalid;
    DecodedPicture decoded;
    try
    {
        decoded = picture.decoding.get();
    }
    catch (const std::exception&)
    {
        return ImTextureID_Invalid;
    }
    const VkCommandBuffer commands = pictureSets[ImGui::GetCurrentContext()].commands;
    if (decoded.rgba.empty() || !commands)
        return ImTextureID_Invalid;
    picture.tint = decoded.tint;
    if (gpu.CreateImage(picture.image, size, size, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT) &&
        gpu.CreateBuffer(picture.upload, decoded.rgba.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true))
    {
        std::memcpy(picture.upload.mapped, decoded.rgba.data(), decoded.rgba.size());
        InitLayout(commands, picture.image);
        VkBufferImageCopy copy{};
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        copy.imageExtent = { uint32_t(size), uint32_t(size), 1 };
        vkCmdCopyBufferToImage(commands, picture.upload.buffer, picture.image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        FullBarrier(commands);
        picture.set = ImGui_ImplVulkan_AddTexture(picture.image.view, VK_IMAGE_LAYOUT_GENERAL);
    }
    else
    {
        gpu.DestroyBuffer(picture.upload);
        gpu.DestroyImage(picture.image);
    }
    return (ImTextureID)picture.set;
}

// Drops the pictures not drawn since the last call, the folder logos that are not kept, and the folders found without
// one, so a logo saved since, such as the icon of a game that just started, shows the next time it is drawn.
void ForgetPictures(const std::function<bool(const std::string& folder)>& keep)
{
    auto& pictures = Pictures();
    for (auto entry = pictures.begin(); entry != pictures.end();)
    {
        const std::string& folder = entry->first.first;
        GpuPicture& picture = entry->second;
        const bool used = std::exchange(picture.used, false);
        const bool pending = picture.decoding.valid() && picture.decoding.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
        if (picture.upload.buffer || pending || (used && picture.decoding.valid()) ||
            (used && picture.set && (folder == kLogoPicture || keep(folder))))
        {
            ++entry;
            continue;
        }
        DestroyPicture(entry->second);
        entry = pictures.erase(entry);
    }
}

// The game's picture for the interface, which the overlay's frames make with backdrop: frost behind the tray, the
// preview on the launcher's page and the last screenshot. Each is a texture in the one context that asks for it.
struct GamePicture
{
    backdrop::Target target;
    unsigned made = 0;  // goes up whenever the image is made again
    bool ready = false; // drawn into since it was made
    platform::WindowId window = 0; // the game's window it shows
    double asked = -10;
    ImGuiContext* context = nullptr;
    VkDescriptorSet set = VK_NULL_HANDLE;
    unsigned setMade = 0;
};
GamePicture frost;
GamePicture preview;
GamePicture shot;
backdrop::Target frostScratch; // the blur's way between its two passes
double nextPreview = 0;
// The launcher refreshes its preview this often, at most.
constexpr double kPreviewInterval = 1.0 / 30;
// The preview at most this wide, and a screenshot's thumbnail half the picture's size.
constexpr uint32_t kPreviewWidth = 1280;
// CSS's backdrop-filter of the design's tray: blur(30px) saturate(1.7).
constexpr float kFrostBlur = 30;
constexpr float kFrostSaturation = 1.7f;

ImTextureID GameTexture(GamePicture& picture, ImVec2* size)
{
    picture.asked = glfwGetTime();
    ImGuiContext* context = ImGui::GetCurrentContext();
    if (!picture.ready || !app.active || app.active->id != picture.window || (picture.context && picture.context != context))
        return ImTextureID_Invalid;
    // The old set was last drawn by this context's previous frame, which is done.
    if (picture.set && picture.setMade != picture.made)
    {
        ImGui_ImplVulkan_RemoveTexture(picture.set);
        picture.set = VK_NULL_HANDLE;
    }
    if (!picture.set)
    {
        picture.set = ImGui_ImplVulkan_AddTexture(picture.target.image.view, VK_IMAGE_LAYOUT_GENERAL);
        picture.context = context;
        picture.setMade = picture.made;
    }
    if (size)
        *size = ImVec2(static_cast<float>(picture.target.image.width), static_cast<float>(picture.target.image.height));
    return (ImTextureID)picture.set;
}

// Gives a picture's image the size, making it again when it has another. shared is for one that another window's
// frame may still be reading.
bool Fit(VkCommandBuffer commands, GamePicture& picture, uint32_t width, uint32_t height, bool shared)
{
    width = std::max(width, 1u);
    height = std::max(height, 1u);
    if (picture.target.framebuffer && picture.target.image.width == width && picture.target.image.height == height)
        return true;
    if (shared && picture.target.framebuffer)
        vkDeviceWaitIdle(gpu.device);
    picture.ready = false;
    ++picture.made;
    return backdrop::Make(commands, picture.target, width, height);
}


// Settings lists the shortcuts in the order of kShortcuts.
constexpr const char* kShortcutDescriptions[] = {
    "Press it again, or Escape, to go back to the game.",
    "Shows the game without effects and stops capturing it.",
    "Shows the game without effects for as long as you hold it.",
    "Saves what you see, without the menu.",
    "Saves the same moment with and without effects.",
    "Switches to the next preset in the game's list.",
    "Switches to the preset before it.",
    "Frame rates and frame times over the game.",
};
static_assert(std::size(kShortcutDescriptions) == std::size(kShortcuts));

// A short message at the bottom of the game, with a key before it when it has one.
void DrawToast(App& app)
{
    const double left = app.toastUntil - glfwGetTime();
    if (app.toast.empty() || left <= 0)
        return;
    // The first message can come before the launcher has drawn, which is what sets the theme otherwise.
    spectrum::SetDark(app.settings.darkMenu);
    // When this message came up, which the host does not keep.
    static double since = 0, until = 0;
    static std::string shownText;
    if (until != app.toastUntil || shownText != app.toast)
    {
        since = glfwGetTime();
        until = app.toastUntil;
        shownText = app.toast;
    }
    // A dark pill that springs up over half a second and sinks away over the last 0.3, as the design's toast. It
    // stands at the top while the menu is open, whose tray opens at the bottom.
    const float in = Ease(Curve::Spring, std::clamp(static_cast<float>((glfwGetTime() - since) / 0.5), 0.0f, 1.0f));
    const float out = 1 - std::clamp(static_cast<float>(left / 0.3), 0.0f, 1.0f);
    const ImGuiIO& io = ImGui::GetIO();
    const bool top = app.menuOpen;
    const float height = S(44.8f), pad = S(20.8f), gap = S(9.6f);
    const float keyWidth = app.toastKey.empty() ? 0 : std::max(Measure(app.toastKey, spectrum::kTextSmall, true).x + S(19.2f), S(30.4f));
    const float room = std::max(io.DisplaySize.x * 0.8f - pad * 2 - (keyWidth > 0 ? keyWidth + gap : 0), S(120));
    const float textWidth = std::min(Measure(app.toast, spectrum::kTextBody, true).x, room);
    const ImVec2 size(pad * 2 + (keyWidth > 0 ? keyWidth + gap - S(8) : 0) + textWidth, height);
    const ImVec2 min(std::round((io.DisplaySize.x - size.x) / 2), top ? S(48) : io.DisplaySize.y - S(48) - height);
    const float middle = min.y + height / 2;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    const int start = draw->VtxBuffer.Size;
    draw->AddRectFilled(min + ImVec2(0, S(6.4f)), min + size + ImVec2(0, S(6.4f)), IM_COL32(0, 0, 0, 40), height / 2);
    draw->AddRectFilled(min, min + size, spectrum::kToast, height / 2);
    draw->AddRect(min + ImVec2(0.5f, 0.5f), min + size - ImVec2(0.5f, 0.5f), spectrum::kToastEdge, height / 2);
    float x = min.x + pad;
    if (keyWidth > 0)
    {
        x -= S(8);
        const float keyHeight = S(28.8f);
        draw->AddRectFilled(ImVec2(x, middle - keyHeight / 2), ImVec2(x + keyWidth, middle + keyHeight / 2), spectrum::Alpha(spectrum::kOnToast, 0.18f), S(9.6f));
        Line(draw, x, x + keyWidth, middle, app.toastKey, spectrum::kOnToast, spectrum::kTextSmall, true, true);
        x += keyWidth + gap;
    }
    Line(draw, x, x + textWidth + 1, middle, app.toast, spectrum::kOnToast, spectrum::kTextBody, true);
    const float away = S(24) * (1 - in) + S(9.6f) * out;
    Transform(draw, start, min + size * 0.5f, 0.8f + 0.2f * in, 0, ImVec2(0, top ? -away : away), std::min(in, 1.0f) * (1 - out));
}

// The interface mask tinted over the game, under the menu, while the setting beside the debug card asks for it.
VkDescriptorSet maskSet = VK_NULL_HANDLE;
uint32_t maskSetMade = 0;

void DrawUiMask(App& app)
{
    uint32_t made = 0;
    const GpuImage* view = app.showUiMask && app.active ? uimask::View(made) : nullptr;
    // The old set was last drawn by the overlay's previous frame, which is done.
    if (maskSet && (!view || made != maskSetMade))
    {
        ImGui_ImplVulkan_RemoveTexture(maskSet);
        maskSet = VK_NULL_HANDLE;
    }
    if (!view)
        return;
    if (!maskSet)
    {
        maskSet = ImGui_ImplVulkan_AddTexture(view->view, VK_IMAGE_LAYOUT_GENERAL);
        maskSetMade = made;
    }
    ImGui::GetBackgroundDrawList()->AddImage((ImTextureID)maskSet, ImVec2(0, 0), ImGui::GetIO().DisplaySize);
}

// What add-ons draw over the game, under the menu, while effects show. UnishadeDraw first, so the draw an add-on
// passes back leads to the list it draws into. Add-ons measure in pixels of the game's picture, which fills the
// overlay, so everything is multiplied by how large one of them is here.
struct AddonDraw
{
    UnishadeDraw draw;
    ImDrawList* list;
    float pixel;
};

const AddonDraw& DrawOf(const UnishadeDraw* draw)
{
    return *reinterpret_cast<const AddonDraw*>(draw);
}

ImU32 AddonColor(uint32_t color)
{
    return IM_COL32(color >> 24, (color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
}

// Whether every number is one a shape can be drawn with.
bool Finite(std::initializer_list<float> values)
{
    return std::all_of(values.begin(), values.end(), [](float value) { return std::isfinite(value); });
}

void AddonLine(const UnishadeDraw* draw, float x1, float y1, float x2, float y2, uint32_t color, float thickness)
{
    const AddonDraw& to = DrawOf(draw);
    if (Finite({ x1, y1, x2, y2, thickness }))
        to.list->AddLine(ImVec2(x1, y1) * to.pixel, ImVec2(x2, y2) * to.pixel, AddonColor(color), std::max(thickness, 1.0f) * to.pixel);
}

void AddonRect(const UnishadeDraw* draw, float x, float y, float width, float height, uint32_t color, float rounding, float thickness)
{
    const AddonDraw& to = DrawOf(draw);
    if (!Finite({ x, y, width, height, rounding, thickness }) || width <= 0 || height <= 0)
        return;
    const ImVec2 min = ImVec2(x, y) * to.pixel, max = ImVec2(x + width, y + height) * to.pixel;
    const float round = std::clamp(rounding, 0.0f, std::min(width, height) / 2) * to.pixel;
    if (thickness > 0)
        to.list->AddRect(min, max, AddonColor(color), round, 0, thickness * to.pixel);
    else
        to.list->AddRectFilled(min, max, AddonColor(color), round);
}

void AddonCircle(const UnishadeDraw* draw, float x, float y, float radius, uint32_t color, float thickness)
{
    const AddonDraw& to = DrawOf(draw);
    if (!Finite({ x, y, radius, thickness }) || radius <= 0)
        return;
    if (thickness > 0)
        to.list->AddCircle(ImVec2(x, y) * to.pixel, radius * to.pixel, AddonColor(color), 0, thickness * to.pixel);
    else
        to.list->AddCircleFilled(ImVec2(x, y) * to.pixel, radius * to.pixel, AddonColor(color));
}

// Text from a pixel of the game's to a quarter of its picture high.
float AddonTextSize(const AddonDraw& to, float height)
{
    return std::isfinite(height) ? std::clamp(height, 1.0f, std::max(to.draw.height / 4, 1.0f)) * to.pixel : 0;
}

void AddonText(const UnishadeDraw* draw, float x, float y, float height, uint32_t color, const char* text)
{
    const AddonDraw& to = DrawOf(draw);
    const float size = AddonTextSize(to, height);
    if (text && size > 0 && Finite({ x, y }))
        to.list->AddText(ImGui::GetFont(), size, ImVec2(x, y) * to.pixel, AddonColor(color), text);
}

float AddonTextWidth(const UnishadeDraw* draw, float height, const char* text)
{
    const AddonDraw& to = DrawOf(draw);
    const float size = AddonTextSize(to, height);
    return text && size > 0 ? ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0, text).x / to.pixel : 0;
}

void DrawAddons(App& app, float menuScale)
{
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float width = static_cast<float>(app.runtime.Width()), height = static_cast<float>(app.runtime.Height());
    // As add-ons' frames: not while effects are off, so comparing shows the game's own picture.
    if (!app.active || !app.effectsEnabled || app.comparing || app.compareButton || width <= 0 || height <= 0 || display.x <= 0)
        return;
    AddonDraw to{};
    to.list = ImGui::GetBackgroundDrawList();
    to.pixel = display.x / width;
    UnishadeDraw& draw = to.draw;
    draw.size = sizeof(draw);
    draw.width = width;
    draw.height = height;
    draw.scale = menuScale > 0 ? menuScale / to.pixel : 1;
    draw.cursorX = app.runtime.mouseX;
    draw.cursorY = app.runtime.mouseY;
    draw.line = AddonLine;
    draw.rect = AddonRect;
    draw.circle = AddonCircle;
    draw.text = AddonText;
    draw.textWidth = AddonTextWidth;
    app.addons.Draw(draw);
}

// What the user does with the debug view while the menu is open.
class DebugHost final : public debug_view::Host
{
public:
    explicit DebugHost(App& app) : app(app) {}

    void Place(float x, float y) override
    {
        app.settings.debugInfoX = x;
        app.settings.debugInfoY = y;
        SaveSettings(app.settings);
    }

    void SetSize(int percent) override
    {
        app.settings.debugInfoSize = percent;
        SaveSettings(app.settings);
    }

    void SetLines(const std::string& lines) override
    {
        app.settings.debugInfoLines = lines;
        SaveSettings(app.settings);
    }

    void Copy(const std::string& text) override
    {
        ImGui::SetClipboardText(text.c_str());
        app.ShowToast("Debug info copied");
    }

    void SaveFrames() override
    {
        app.SaveFrames();
    }

private:
    App& app;
};

// Frame rates and frame times as lines of text over the game, while the setting asks for them. scale is the menu's
// without the menu size of Settings, since the view has a size of its own.
void DrawDebugInfo(App& app, float scale)
{
    if (!app.settings.debugInfo || !app.active)
        return;
    const FrameStats& stats = app.frameStats;
    debug_view::Model model;
    model.lines = app.settings.debugInfoLines;
    model.x = app.settings.debugInfoX;
    model.y = app.settings.debugInfoY;
    model.size = app.settings.debugInfoSize;
    // On its way out the menu has given the mouse back to the game.
    model.editing = app.menuOpen;
    model.about = "Unishade " UNISHADE_VERSION;
    char text[64];
    // Each has an id, which Unishade.ini lists the lines by.
    const auto line = [&](const char* id, const char* name, const char* value, bool caution = false) {
        model.metrics.push_back({ id, name, value, caution });
    };
    // Nothing is counted until the first second is over.
    const auto counted = [&](const char* id, const char* name, bool caution = false) { line(id, name, stats.ready ? text : "-", stats.ready && caution); };
    snprintf(text, sizeof(text), "%.0f fps", stats.shownFps);
    counted("shown", "Shown");
    snprintf(text, sizeof(text), "%.0f fps", stats.gameFps);
    counted("captured", "Captured");
    snprintf(text, sizeof(text), "%.1f ms, %.1f at most", stats.averageMs, stats.worstMs);
    counted("frame_time", "Frame time");
    // From when capture got the game's picture to when it was handed to the display, over new pictures only, so none
    // while the game draws nothing.
    if (stats.latencyMs > 0)
        snprintf(text, sizeof(text), "%.1f ms", stats.latencyMs);
    else
        snprintf(text, sizeof(text), "-");
    counted("latency", "Latency");
    const double skipped = stats.SkippedPercent();
    snprintf(text, sizeof(text), "%.0f%% of frames", skipped);
    counted("skipped", "Skipped", skipped >= 10);
    snprintf(text, sizeof(text), "%u x %u", app.runtime.Width(), app.runtime.Height());
    // The effects' size is already the smaller one where effects run below the game's size.
    if (app.effectResolution != 100)
        snprintf(text, sizeof(text), "%u x %u at %d%%", app.runtime.Width(), app.runtime.Height(), app.effectResolution);
    line("picture", "Picture", text);
    const auto& techniques = app.runtime.Techniques();
    snprintf(text, sizeof(text), "%d on", static_cast<int>(std::count_if(techniques.begin(), techniques.end(), [](const auto& technique) { return technique.enabled; })));
    line("effects", "Effects", text);
    // How long the graphics card works on the effects, which the runtime measures while this shows, and on each of
    // them, as a row each.
    debug_view::Metric each{ "effect_times", "Effect times", "-", false, false };
    float gpuMs = 0;
    for (const fx::Technique& technique : techniques)
        if (technique.gpuMs > 0)
        {
            gpuMs += technique.gpuMs;
            snprintf(text, sizeof(text), "%.2f ms", technique.gpuMs);
            each.rows.push_back({ technique.label.empty() ? technique.name : technique.label, text });
        }
    if (gpuMs > 0)
        snprintf(text, sizeof(text), "%.2f ms", gpuMs);
    else
        snprintf(text, sizeof(text), "-");
    line("gpu_time", "GPU time", text);
    model.metrics.push_back(std::move(each));
    line("gpu", "GPU", gpu.properties.deviceName);
    // The rest are hidden until the user shows them.
    const auto hidden = [&](const char* id, const char* name, const char* value) { model.metrics.push_back({ id, name, value, false, false }); };
    const App::OverlayFacts facts = app.DescribeOverlay();
    if (facts.frameRateLimit)
        snprintf(text, sizeof(text), "%d fps", facts.frameRateLimit);
    else
        snprintf(text, sizeof(text), "Off");
    hidden("frame_limit", "Frame limit", text);
    snprintf(text, sizeof(text), "%d Hz", facts.refreshRate);
    hidden("display", "Display", text);
    hidden("upscaling", "Upscaling", app.effectResolution == 100 ? "Off" : facts.upscaled ? "FSR 1" : "Bilinear");
    hidden("capture", "Capture", facts.hdr ? "On the graphics card, in HDR" : facts.onGpu ? "On the graphics card" : "Through memory");
    // A bar for each of the last 60 seconds, as high as the frames shown: plain while nearly every frame of the game is
    // shown, yellow while some are left out and red while most are. The line over them is the rate capture gets.
    debug_view::Graph rates{ .width = 3, .room = FrameStats::kSeconds, .least = 30, .lined = true };
    for (size_t i = 0; i < stats.Seconds(); ++i)
    {
        const FrameStats::Second second = stats.SecondAt(i);
        const float share = second.game > 0 ? second.shown / second.game : 1;
        rates.bars.push_back({ second.shown, second.game, share >= 0.95f ? 0 : share >= 0.6f ? 1 : 2 });
    }
    model.metrics.push_back({ "frame_rates", "Frame rates", "", false, false, {}, std::move(rates) });
    // The last frames' times. The red ones took longer than the game takes to draw its next frame, so Unishade cannot
    // show every frame.
    debug_view::Graph times{ .width = 2, .room = 90, .least = 4 };
    const float budget = stats.ready && stats.gameFps > 0 ? static_cast<float>(1000 / stats.gameFps) : FLT_MAX;
    for (size_t i = 0; i < stats.Frames(); ++i)
        times.bars.push_back({ stats.FrameAt(i), 0, stats.FrameAt(i) > budget ? 2 : 0 });
    model.metrics.push_back({ "frame_times", "Frame times", "", false, false, {}, std::move(times) });
    DebugHost host(app);
    debug_view::Draw(model, host, scale);
}

// Launcher

// An official add-on installing on a thread of its own, which starts once the add-on let go of its files.
struct AddonInstall
{
    Addons::Official official;
    std::string folder; // in the Addons folder
    std::thread thread;
    std::atomic<bool> cancel = false;
    std::atomic<bool> done = false;
    std::atomic<float> progress = 0;
    std::string error; // written by the thread before done

    ~AddonInstall()
    {
        cancel = true;
        if (thread.joinable())
            thread.join();
    }
};

// What the launcher keeps between frames. The model is described again every frame.
struct LauncherState
{
    // The open windows the picker lists, to add a game or use a window until Detect automatically.
    bool picking = false;
    bool pickToAdd = true;
    std::map<platform::WindowId, std::string> details; // the executable of each window listed
    // A removed game, which can be put back for a few seconds.
    std::optional<AutoGame> removed;
    size_t removedIndex = 0;
    double removedAt = 0;
    std::string renameProblem;
    std::string presetProblem;
    // The model is being drawn over the game rather than in the launcher's window.
    bool overGame = false;
    // The effects the preset uses that are not installed, and what they were looked for with.
    std::vector<std::string> missing;
    std::tuple<fs::path, size_t, bool, bool> missingChecked;
    // The effects as last listed, each with its technique's index, made again when the techniques change, and the
    // effect files that did not compile. DescribeLauncher lends them to the model.
    std::vector<launcher::Effect> effects;
    std::vector<size_t> effectTechniques;
    unsigned effectsRevision = 0;
    std::vector<launcher::BrokenEffect> broken;
    size_t brokenFrom = SIZE_MAX; // the number of effect files they were found among
    // The settings described last, for the effect at settingsEffect, with the variable behind each.
    launcher::EffectSettings settings;
    size_t settingsEffect = SIZE_MAX;
    std::vector<const fx::Uniform*> settingUniforms;
    int recording = -1; // the shortcut waiting for its keys
    std::string shortcutError;
    // Screen recording was asked for, so a restart can make it count.
    bool permissionRequested = false;
    // Whether the picked window is still open, asked now and then.
    bool selectedOpen = true;
    double selectedChecked = -10;
    double picturesChecked = 0;
    // What the launcher shows of the saved games comes from the presets folder and Unishade.ini, too slow to read on
    // every frame. They are read again every kPresetsInterval and right after the user changes them. Each folder's
    // presets by path, and each game's folder by name.
    std::map<std::string, std::vector<fs::path>> presets;
    std::map<std::string, fs::path> folders;
    double presetsRead = -10;
    // The games as last shown, made again when what they were made from changes: the saved games, the game being
    // played and its preset, or what was read from disk. DrawLauncher lends them to the model.
    std::vector<launcher::Game> games;
    launcher::Performance defaults; // read with the games
    std::string gamesPlaying;
    fs::path gamesInUse;
    bool gamesStale = true;
    // What the cards' buttons and the links do.
    std::vector<std::vector<std::function<void()>>> cards;
    std::vector<std::function<void()>> links;
    // The folder of each add-on the model lists, the installs under way, why the last install of each official add-on
    // failed, by its Id, and whether each has all its files, which is read with the presets.
    std::vector<std::string> addonFolders;
    // The Ids of the official add-ons the model lists, which come first, and the look they are from.
    std::vector<std::string> officialIds;
    unsigned officialGeneration = 0;
    std::vector<std::unique_ptr<AddonInstall>> installs;
    std::map<std::string, std::string> installErrors;
    std::map<std::string, bool> addonsWhole;
    std::string addonsFolder; // its add-ons' files as last seen, with their sizes and times
    // The controls each add-on the model lists drew last, which the tray shows until Draw returns.
    std::vector<std::vector<launcher::EffectSetting>> addonControls;
#ifdef _WIN32
    bool startsWithWindows = false; // read with the presets, since Task Manager can turn it off meanwhile
#endif
};
LauncherState launcherState;

// The games found installed that are not added yet, while the picker that adds a game lists them.
std::vector<FoundGame> installedGames;

// The answer of the dialog that asks for a game's program, from the thread it ran on.
std::mutex programLock;
std::optional<std::optional<std::string>> programChosen;
std::atomic<bool> choosingProgram = false;

// A saved game's presets folder. Names on Linux differ by case, and a folder named in another case is still the game's.
fs::path GameFolder(const std::string& folder)
{
    const fs::path root = PresetsDirectory();
    std::error_code error;
    for (const auto& entry : fs::directory_iterator(root, error))
        if (entry.is_directory(error) && !strcasecmp(entry.path().filename().string().c_str(), folder.c_str()))
            return entry.path();
    return root / folder;
}

// GameFolder, read once until the launcher reads the disk again.
const fs::path& CachedGameFolder(const std::string& folder)
{
    auto [entry, added] = launcherState.folders.try_emplace(folder);
    if (added)
        entry->second = GameFolder(folder);
    return entry->second;
}

void RefreshLauncher()
{
    launcherState.presets.clear();
    launcherState.folders.clear();
    launcherState.addonsWhole.clear();
    launcherState.gamesStale = true;
#ifdef _WIN32
    launcherState.startsWithWindows = platform::StartsWithWindows();
#endif
}

const std::vector<fs::path>& PresetsOf(const fs::path& folder)
{
    auto [entry, added] = launcherState.presets.try_emplace(folder.string());
    if (added)
        entry->second = PresetsIn(folder);
    return entry->second;
}

void StopShortcut(App& app)
{
    if (launcherState.recording >= 0)
        app.SuspendHotkeys(false);
    launcherState.recording = -1;
}

// While a shortcut waits for its keys, the next key pressed in the window with any modifiers becomes it.
void TakeShortcut(App& app, GLFWwindow* window)
{
    if (launcherState.recording < 0)
        return;
    // Space would otherwise also press the control the keyboard is on.
    ImGui::SetNavCursorVisible(false);
    // Modifiers straight from GLFW: Dear ImGui swaps Cmd and Ctrl on macOS.
    const auto down = [window](int a, int b) { return glfwGetKey(window, a) == GLFW_PRESS || glfwGetKey(window, b) == GLFW_PRESS; };
    for (int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END; ++key)
    {
        if (!IsShortcutKey(static_cast<ImGuiKey>(key)) || !ImGui::IsKeyPressed(static_cast<ImGuiKey>(key), false))
            continue;
        Hotkey hotkey;
        hotkey.key = static_cast<ImGuiKey>(key);
        hotkey.modifiers = (down(GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL) ? kCtrl : 0u) | (down(GLFW_KEY_LEFT_ALT, GLFW_KEY_RIGHT_ALT) ? kAlt : 0u) |
                           (down(GLFW_KEY_LEFT_SHIFT, GLFW_KEY_RIGHT_SHIFT) ? kShift : 0u) |
                           (down(GLFW_KEY_LEFT_SUPER, GLFW_KEY_RIGHT_SUPER) ? kSuper : 0u);
        InputHotkeys changed = app.settings.hotkeys;
        changed.*kShortcuts[launcherState.recording].member = hotkey;
        StopShortcut(app);
        // Escape alone stops waiting.
        launcherState.shortcutError.clear();
        if (hotkey.key != ImGuiKey_Escape || hotkey.modifiers)
            app.ChangeHotkeys(changed, launcherState.shortcutError);
        break;
    }
}

// Renames a saved game, with its presets folder and its remembered preset. Returns why it could not, or nothing.
std::string RenameGame(App& app, size_t index, std::string name)
{
    if (index >= app.autoGames.size())
        return {};
    // Spaces around it would not survive as a folder name or an ini key.
    name.erase(0, name.find_first_not_of(' '));
    name.erase(name.find_last_not_of(' ') + 1);
    AutoGame& game = app.autoGames[index];
    if (game.name == name)
        return {};
    switch (CheckName(name, true))
    {
    case NameIssue::None: break;
    case NameIssue::Empty: return "Type a name.";
    case NameIssue::Control: return "A name can't contain control characters.";
    case NameIssue::Character: return "A name can't contain \\ / : * ? \" < > | = ; [ or ].";
    case NameIssue::End: return "A name can't end with a dot or a space.";
    case NameIssue::Device: return std::string(DeviceName(name)) + " is kept for devices on Windows, where presets can go too.";
    }
    for (size_t i = 0; i < app.autoGames.size(); ++i)
        if (i != index && !strcasecmp(FolderName(app.autoGames[i].name).c_str(), name.c_str()))
            return "Another game has this name.";

    const std::string key = FolderName(game.name);
    const fs::path from = GameFolder(key);
    const fs::path to = PresetsDirectory() / name;
    const bool playing = !app.game.empty() && !strcasecmp(app.game.c_str(), key.c_str());
    const fs::path current = app.runtime.PresetPath();
    const bool currentMoves = !current.empty() && current.parent_path() == from;
    std::error_code error;
    const bool moveFolder = strcasecmp(key.c_str(), name.c_str()) && fs::is_directory(from, error) && !fs::exists(to, error);
    if (moveFolder)
    {
        // Saved changes go with the folder. Unsaved ones would be written back to where it was.
        if (currentMoves && app.runtime.Dirty() && app.settings.autoSavePresets)
            app.runtime.SavePreset();
        fs::rename(from, to, error);
        if (error)
            return "Could not rename its presets folder.";
    }
    const fs::path preset = GamePreset(key);
    game.name = name;
    app.SaveGames();
    if (!preset.empty())
    {
        SetGamePreset(name, moveFolder && preset.parent_path() == from ? to / preset.filename() : preset);
        SetGamePreset(key, fs::path());
    }
    RenamePerformance(key, FolderName(name));
    if (playing)
    {
        app.game = FolderName(name);
        // The remembered interface moved with the folder.
        app.UpdateUiMask();
    }
    // The preset still loaded after the game closed moves too, or a save would make the old folder again.
    if (moveFolder && currentMoves)
    {
        if (app.runtime.Dirty())
        {
            const std::string dropped = "Unsaved changes to " + current.stem().string() + " were dropped, since its game was renamed";
            // The launcher is in front when the game is not running.
            if (playing)
                app.ShowToast(dropped);
            else
                Report(LogLevel::Warning, "%s.", dropped.c_str());
        }
        app.SwitchPreset(to / current.filename(), false, true);
    }
    RefreshLauncher();
    Log(LogLevel::Info, "Renamed %s to %s.", key.c_str(), name.c_str());
    return {};
}

// Once a removed game can no longer be put back, its own performance settings go, unless a game with its name was
// added since.
void ForgetRemoved(App& app)
{
    if (!launcherState.removed)
        return;
    const std::string key = FolderName(launcherState.removed->name);
    if (std::none_of(app.autoGames.begin(), app.autoGames.end(),
                     [&](const AutoGame& game) { return !strcasecmp(FolderName(game.name).c_str(), key.c_str()); }))
        RemovePerformance(key);
    launcherState.removed.reset();
}

// The launcher lists a window picked for now after the saved games, when it is not one of them.
bool Picked(App& app, size_t game)
{
    return game == app.autoGames.size() && app.active && app.game.empty();
}

bool Listed(App& app, size_t game)
{
    return game < app.autoGames.size() || Picked(app, game);
}

// Whether the game at an index of the launcher's list is the one being played.
bool Playing(App& app, size_t game)
{
    return Picked(app, game) ||
           (game < app.autoGames.size() && !app.game.empty() && !strcasecmp(FolderName(app.autoGames[game].name).c_str(), app.game.c_str()));
}

// The folder of a game's own presets, or the presets folder itself for a window picked for now.
fs::path FolderOf(App& app, size_t game)
{
    return game < app.autoGames.size() ? GameFolder(FolderName(app.autoGames[game].name)) : PresetsDirectory();
}

// The game is played with the preset from now on: at once for the game being played, and otherwise when it starts.
void UseGamePreset(App& app, size_t game, const fs::path& path)
{
    RefreshLauncher();
    if (!Playing(app, game))
        SetGamePreset(FolderName(app.autoGames[game].name), path);
    else if (!app.SwitchPreset(path, app.settings.autoSavePresets, false))
        Report(LogLevel::Warning, "Save or discard the changes to %s to switch to %s.", app.runtime.PresetPath().stem().string().c_str(),
               path.stem().string().c_str());
}

// Points the games that use a preset at where it went, or at nothing once it is gone.
void FollowPreset(App& app, const fs::path& from, const fs::path& to)
{
    for (const AutoGame& saved : app.autoGames)
        if (const std::string folder = FolderName(saved.name); !folder.empty() && GamePreset(folder) == from)
            SetGamePreset(folder, to);
    RefreshLauncher();
}

// Where a preset of that name goes in the game's own folder, which is made, or empty when there is one already.
fs::path NewGamePreset(App& app, size_t game, const std::string& name)
{
    const fs::path folder = FolderOf(app, game);
    const fs::path path = folder / (name + ".ini");
    std::error_code error;
    if (fs::exists(path, error))
    {
        launcherState.presetProblem = "A preset with that name already exists.";
        return {};
    }
    fs::create_directories(folder, error);
    return path;
}

// A preset name as typed, without spaces around it, or why it cannot be used.
bool PresetName(std::string_view typed, std::string& name, std::string& problem)
{
    name = std::string(typed);
    name.erase(0, name.find_first_not_of(' '));
    name.erase(name.find_last_not_of(' ') + 1);
    problem = PresetNameProblem(name);
    return problem.empty();
}

// Downloads effects and presets, over what is installed. Effects load again once it finishes, which goes back to how
// the preset was saved, so unsaved changes have to be saved or discarded first.
void DownloadEffects(App& app)
{
    if (app.runtime.Dirty() && !app.settings.autoSavePresets)
        Report(LogLevel::Warning, "Save or discard the changes to %s in the menu before downloading effects.", app.runtime.PresetPath().stem().string().c_str());
    else
        app.setup.Start();
}

void UseWindow(App& app, bool add, const platform::Window& window)
{
    if (add)
    {
        if (!AddAutoGame(app.autoGames, window))
        {
            Report(LogLevel::Warning, "%s has closed.", window.title.c_str());
            return;
        }
        // Detection follows the game in front, which is the one just added.
        app.Select(std::nullopt);
        app.SaveGames();
        RefreshLauncher();
    }
    else
        app.Select(window);
    platform::Activate(window);
}

// A game's icon goes where its logo is kept, so it shows before the game was ever played.
void KeepGameIcon(const std::string& name, const std::string& picture)
{
    const std::string folder = FolderName(name);
    int width = 0, height = 0;
    const std::vector<uint8_t> icon = picture.empty() || folder.empty() ? std::vector<uint8_t>() : ReadPicture(picture, width, height);
    const fs::path logo = GameFolder(folder) / "logo.png";
    std::error_code error;
    if (!icon.empty() && !fs::exists(logo, error))
    {
        fs::create_directories(logo.parent_path(), error);
        stbi_write_png(logo.string().c_str(), width, height, 4, icon.data(), width * 4);
    }
}

// Adds the program BrowseForGame's dialog was answered with, once it was.
void AddChosenProgram(App& app)
{
    std::optional<std::optional<std::string>> chosen;
    {
        const std::lock_guard lock(programLock);
        chosen.swap(programChosen);
    }
    if (!chosen)
        return;
    choosingProgram = false;
    if (!*chosen)
        Report(LogLevel::Warning, "There is no file dialog to browse with. Install zenity or kdialog.");
    if (!*chosen || (*chosen)->empty())
        return;
    const std::string name = AddAutoGame(app.autoGames, **chosen);
    if (IsProgram(**chosen))
        KeepGameIcon(name, **chosen);
    launcherState.picking = false;
    app.SaveGames();
    RefreshLauncher();
}

// The effects of the game being played. The list is made again only when the techniques change, which is checked on
// every frame without allocating.
launcher::Effects DescribeEffects(App& app)
{
    const std::vector<fx::Technique>& techniques = app.runtime.Techniques();
    const std::vector<fx::Effect>& effects = app.runtime.Effects();
    std::vector<launcher::Effect>& list = launcherState.effects;
    std::vector<size_t>& indices = launcherState.effectTechniques;
    const auto name = [](const fx::Technique& technique) -> const std::string& { return technique.label.empty() ? technique.name : technique.label; };
    size_t listed = 0;
    bool same = true;
    for (size_t i = 0; i < techniques.size() && same; ++i)
    {
        const fx::Technique& technique = techniques[i];
        if (technique.hidden)
            continue;
        const fx::Effect& effect = effects[technique.effect];
        same = listed < list.size() && indices[listed] == i && list[listed].name == name(technique) && list[listed].file == effect.file &&
               list[listed].failed == effect.gpuFailed;
        ++listed;
    }
    if (!same || listed != list.size())
    {
        list.clear();
        indices.clear();
        for (size_t i = 0; i < techniques.size(); ++i)
        {
            const fx::Technique& technique = techniques[i];
            if (technique.hidden)
                continue;
            const fx::Effect& effect = effects[technique.effect];
            list.push_back({ fx::TechniqueKey(technique, effect), name(technique), effect.file, false, effect.gpuFailed });
            list.back().description = technique.tooltip.substr(0, technique.tooltip.find_first_of("\r\n"));
            // Packages install into a folder each, beside the effects that came with Unishade.
            const std::string folder = effect.path.parent_path().filename().string();
            list.back().pack = folder == "Shaders" ? std::string() : folder;
            indices.push_back(i);
        }
        ++launcherState.effectsRevision;
        launcherState.settingsEffect = SIZE_MAX;
    }
    for (size_t i = 0; i < list.size(); ++i)
    {
        list[i].on = techniques[indices[i]].enabled;
        list[i].kept = techniques[indices[i]].kept;
        list[i].gpuMs = techniques[indices[i]].gpuMs;
    }
    if (launcherState.brokenFrom != effects.size())
    {
        launcherState.brokenFrom = effects.size();
        launcherState.broken.clear();
        for (const fx::Effect& effect : effects)
            if (!effect.compiled)
                launcherState.broken.push_back({ effect.file, effect.errors });
    }

    // Lent to the model, and given back once it is drawn.
    launcher::Effects described{ .list = std::move(list), .revision = launcherState.effectsRevision, .on = app.effectsEnabled, .loading = app.runtime.Loading() };
    std::tie(described.loaded, described.total) = app.runtime.LoadingProgress();
    described.broken = std::move(launcherState.broken);
    return described;
}

// One effect's settings with their values, as the launcher shows them. Each setting keeps the variable behind it.
const launcher::EffectSettings* SettingsOf(App& app, size_t index)
{
    if (index >= launcherState.effectTechniques.size())
        return nullptr;
    const fx::Technique& technique = app.runtime.Techniques()[launcherState.effectTechniques[index]];
    const fx::Effect& effect = app.runtime.Effects()[technique.effect];
    launcher::EffectSettings& settings = launcherState.settings;
    launcherState.settingsEffect = index;
    launcherState.settingUniforms.clear();
    settings = { .tooltip = technique.tooltip };
    using Control = launcher::EffectSetting::Control;
    for (const fx::Uniform& uniform : effect.uniforms)
    {
        const int components = static_cast<int>(uniform.type.components());
        if (uniform.hidden || uniform.type.is_array() || uniform.type.is_matrix() || components > 4)
            continue;
        const bool floating = uniform.type.is_floating_point();
        launcher::EffectSetting setting{ .floating = floating,
                                         .count = components,
                                         .label = uniform.label,
                                         .tooltip = uniform.tooltip,
                                         .category = uniform.category,
                                         .text = uniform.text,
                                         .items = uniform.items,
                                         .units = uniform.units,
                                         .spacing = uniform.spacing,
                                         .categoryClosed = uniform.categoryClosed,
                                         .resettable = !uniform.noReset,
                                         .range = uniform.min > std::numeric_limits<float>::lowest() && uniform.max < std::numeric_limits<float>::max(),
                                         .min = uniform.min,
                                         .max = uniform.max,
                                         .step = std::max(uniform.step, floating ? 0.0001f : 0.2f) };
        if (uniform.type.is_boolean())
            setting.control = Control::Check;
        else if (!uniform.items.empty() && !floating && components == 1)
            setting.control = Control::List;
        else if (uniform.uiType == "color" && floating && components >= 3)
            setting.control = Control::Color;
        else if (uniform.uiType == "slider" && setting.range)
            setting.control = Control::Slider;
        else if (uniform.uiType == "input")
            setting.control = Control::Input;
        if (floating)
            app.runtime.GetValue(effect, uniform, setting.floats, components);
        else
            app.runtime.GetValue(effect, uniform, setting.ints, components);
        settings.settings.push_back(std::move(setting));
        launcherState.settingUniforms.push_back(&uniform);
    }
    for (const auto& [name, compiled] : effect.definitions)
        settings.definitions.push_back({ name, app.runtime.DefinitionValue(effect.file, name), compiled });
    return &settings;
}

// A control an add-on draws, as the launcher shows the settings of effects.
launcher::EffectSetting ControlOf(const Addons::Control& control)
{
    using Kind = Addons::Control::Kind;
    using Control = launcher::EffectSetting::Control;
    launcher::EffectSetting shown;
    shown.label = control.label;
    shown.tooltip = control.tooltip;
    shown.resettable = false;
    shown.range = true;
    shown.min = control.min;
    shown.max = control.max;
    shown.count = static_cast<int>(control.count);
    shown.floating = control.kind == Kind::Slider || control.kind == Kind::Color || control.kind == Kind::Progress;
    for (size_t i = 0; i < 4; ++i)
    {
        shown.floats[i] = control.value[i];
        shown.ints[i] = static_cast<int>(std::lround(control.value[i]));
    }
    switch (control.kind)
    {
    case Kind::Heading: shown.control = Control::Heading; break;
    case Kind::Text: shown.control = Control::Text; break;
    case Kind::Progress: shown.control = Control::Progress; break;
    case Kind::Button: shown.control = Control::Button; break;
    case Kind::Toggle: shown.control = Control::Check; break;
    case Kind::Slider:
    case Kind::Integer: shown.control = Control::Slider; break;
    case Kind::Choice:
        shown.control = Control::List;
        for (const std::string& choice : control.choices)
            shown.items += choice + '\0';
        break;
    case Kind::Color:
        shown.control = Control::Color;
        shown.min = 0;
        shown.max = 1;
        break;
    }
    return shown;
}

class Host final : public launcher::Host
{
public:
    explicit Host(App& app) : app(app) {}

    void SetSwitch(launcher::Switch which, bool on) override
    {
        if (which == launcher::Switch::EffectsShown && app.captureEnabled != on)
            app.ToggleOverlay();
        else if (which == launcher::Switch::AutoSavePresets)
        {
            app.settings.autoSavePresets = on;
            // From here on every change saves as it happens, so changes that were waiting are saved too.
            if (on && app.runtime.Dirty())
                app.runtime.SavePreset();
            SaveSettings(app.settings);
        }
        else if (which == launcher::Switch::KeepEffectsVisible)
        {
            app.settings.keepEffectsVisible = on;
            SaveSettings(app.settings);
            Log(LogLevel::Info, "Settings: keep_effects_visible=%d.", on);
        }
        else if (which == launcher::Switch::Effects)
            app.effectsEnabled = on;
        else if (which == launcher::Switch::DebugInfo)
        {
            app.settings.debugInfo = on;
            SaveSettings(app.settings);
        }
        else if (which == launcher::Switch::UiMaskShown)
        {
            app.showUiMask = on;
            uimask::Show(on);
        }
        else if (which == launcher::Switch::SmallTiles)
        {
            app.settings.smallTiles = on;
            SaveSettings(app.settings);
        }
        else if (which == launcher::Switch::ShotEffects || which == launcher::Switch::ShotOriginal || which == launcher::Switch::ShotTwoFiles)
        {
            (which == launcher::Switch::ShotEffects ? app.settings.shotEffects : which == launcher::Switch::ShotOriginal ? app.settings.shotOriginal : app.settings.shotTwoFiles) = on;
            SaveSettings(app.settings);
        }
        else if (which == launcher::Switch::DarkMenu)
        {
            app.settings.darkMenu = on;
            SaveSettings(app.settings);
        }
        else if (which == launcher::Switch::MenuHints)
        {
            app.settings.menuHints = on;
            SaveSettings(app.settings);
        }
        else if (which == launcher::Switch::SkipTitleBar)
        {
            app.settings.skipTitleBar = on;
            platform::SetSkipTitleBar(on);
            SaveSettings(app.settings);
            Log(LogLevel::Info, "Settings: skip_title_bar=%d.", on);
        }
        else if (which == launcher::Switch::DiscordPresence)
        {
            app.settings.discordPresence = on;
            SaveSettings(app.settings);
            Log(LogLevel::Info, "Settings: discord_presence=%d.", on);
        }
        else if (which == launcher::Switch::UpdateChecks)
        {
            app.settings.updateChecks = on;
            SaveSettings(app.settings);
            Log(LogLevel::Info, "Settings: update_checks=%d.", on);
        }
#ifdef _WIN32
        else if (which == launcher::Switch::StartWithWindows)
        {
            platform::SetStartWithWindows(on);
            RefreshLauncher();
        }
#endif
    }

    void PressCard(size_t card, size_t button) override
    {
        if (card < launcherState.cards.size() && button < launcherState.cards[card].size())
            launcherState.cards[card][button]();
    }

    void OpenLink(size_t link) override
    {
        if (link < launcherState.links.size())
            launcherState.links[link]();
    }

    void OpenUrl(std::string_view url) override
    {
        platform::Open(std::string(url));
    }

    void DismissNotices() override
    {
        ClearNotices();
    }

    void OpenPicker(bool add) override
    {
        launcherState.picking = true;
        launcherState.pickToAdd = add;
        launcherState.details.clear();
        installedGames = add ? FindInstalledGames() : std::vector<FoundGame>();
        std::erase_if(installedGames, [&](const FoundGame& found) {
            return std::any_of(app.autoGames.begin(), app.autoGames.end(), [&](const AutoGame& game) {
                return !strcasecmp(game.executable.c_str(), found.game.executable.c_str()) || !strcasecmp(game.name.c_str(), found.game.name.c_str());
            });
        });
    }

    void ChooseWindow(size_t window) override
    {
        const std::vector<platform::Window>& windows = app.Windows();
        if (!launcherState.picking || window >= windows.size())
            return;
        launcherState.picking = false;
        UseWindow(app, launcherState.pickToAdd, platform::Window(windows[window]));
    }

    void ClosePicker() override
    {
        launcherState.picking = false;
    }

    void DetectAutomatically() override
    {
        app.Select(std::nullopt);
    }

    void AddInstalledGame(size_t game) override
    {
        if (game >= installedGames.size())
            return;
        app.autoGames.push_back(installedGames[game].game);
        KeepGameIcon(installedGames[game].game.name, installedGames[game].picture);
        installedGames.erase(installedGames.begin() + static_cast<std::ptrdiff_t>(game));
        app.SaveGames();
        RefreshLauncher();
    }

    void BrowseForGame() override
    {
        if (choosingProgram.exchange(true))
            return;
        platform::ChooseProgram([](std::optional<std::string> program) {
            {
                const std::lock_guard lock(programLock);
                programChosen = std::move(program);
            }
            glfwPostEmptyEvent();
        });
    }

    void AddFoundGames(const std::vector<size_t>& games) override
    {
        for (const size_t game : games)
        {
            if (game >= app.foundGames.size())
                continue;
            const FoundGame& found = app.foundGames[game];
            app.autoGames.push_back(found.game);
            KeepGameIcon(found.game.name, found.picture);
        }
        app.foundGames.clear();
        // Saved even when empty, so the list is not offered again.
        app.SaveGames();
        launcherState.gamesStale = true;
    }

    void SetGameEnabled(size_t game, bool enabled) override
    {
        if (game >= app.autoGames.size())
            return;
        app.autoGames[game].enabled = enabled;
        app.SaveGames();
    }

    bool RenameGame(size_t game, std::string_view name) override
    {
        launcherState.renameProblem = ::RenameGame(app, game, std::string(name));
        return launcherState.renameProblem.empty();
    }

    void RemoveGame(size_t game) override
    {
        if (game >= app.autoGames.size())
            return;
        ForgetRemoved(app);
        launcherState.removed = app.autoGames[game];
        launcherState.removedIndex = game;
        launcherState.removedAt = glfwGetTime();
        app.autoGames.erase(app.autoGames.begin() + static_cast<std::ptrdiff_t>(game));
        app.SaveGames();
        RefreshLauncher();
    }

    void UndoRemove() override
    {
        if (!launcherState.removed)
            return;
        const AutoGame removed = *std::exchange(launcherState.removed, std::nullopt);
        // Unless it was added again meanwhile.
        if (std::any_of(app.autoGames.begin(), app.autoGames.end(),
                        [&](const AutoGame& game) { return !strcasecmp(game.executable.c_str(), removed.executable.c_str()); }))
            return;
        app.autoGames.insert(app.autoGames.begin() + static_cast<std::ptrdiff_t>(std::min(launcherState.removedIndex, app.autoGames.size())), removed);
        app.SaveGames();
        RefreshLauncher();
    }

    void UsePreset(size_t game, std::string_view preset) override
    {
        if (Listed(app, game))
            UseGamePreset(app, game, fs::path(std::string(preset)));
    }

    bool NewPreset(size_t game, std::string_view typed) override
    {
        std::string name;
        if (!Listed(app, game) || !PresetName(typed, name, launcherState.presetProblem))
            return false;
        RefreshLauncher();
        if (Playing(app, game))
            return app.NewPreset(name, false, launcherState.presetProblem);
        const fs::path path = NewGamePreset(app, game, name);
        if (path.empty())
            return false;
        if (!WriteFile(path, "Techniques=\n"))
        {
            launcherState.presetProblem = "Could not write the preset.";
            return false;
        }
        UseGamePreset(app, game, path);
        return true;
    }

    // Copies go to the game's own folder, and the game uses them.
    bool CopyPreset(size_t game, std::string_view preset, std::string_view typed) override
    {
        std::string name;
        if (!Listed(app, game) || !PresetName(typed, name, launcherState.presetProblem))
            return false;
        RefreshLauncher();
        const fs::path source{ std::string(preset) };
        // The preset on screen is copied as it is, unsaved changes included.
        if (Playing(app, game) && source == app.runtime.PresetPath())
            return app.NewPreset(name, true, launcherState.presetProblem);
        const fs::path path = NewGamePreset(app, game, name);
        if (path.empty())
            return false;
        std::error_code error;
        if (!fs::copy_file(source, path, error))
        {
            launcherState.presetProblem = "Could not write the preset.";
            return false;
        }
        UseGamePreset(app, game, path);
        return true;
    }

    bool RenamePreset(std::string_view preset, std::string_view typed) override
    {
        std::string name;
        if (!PresetName(typed, name, launcherState.presetProblem))
            return false;
        const fs::path source{ std::string(preset) };
        const fs::path path = source.parent_path() / (name + ".ini");
        std::error_code error;
        if (path == source)
            return true;
        // A name that only changes case is the same file on Windows and macOS.
        if (fs::exists(path, error) && strcasecmp(path.filename().string().c_str(), source.filename().string().c_str()))
        {
            launcherState.presetProblem = "A preset with that name already exists.";
            return false;
        }
        fs::rename(source, path, error);
        if (error)
        {
            launcherState.presetProblem = "Could not rename the preset.";
            return false;
        }
        FollowPreset(app, source, path);
        return true;
    }

    void MovePreset(std::string_view preset, std::string_view folder) override
    {
        const fs::path source{ std::string(preset) };
        std::string error;
        if (!app.MovePreset(source, fs::path(std::string(folder)), error))
            Report(LogLevel::Warning, "%s", error.c_str());
        else
            FollowPreset(app, source, fs::path(std::string(folder)) / source.filename());
    }

    void DeletePreset(std::string_view preset) override
    {
        const fs::path path{ std::string(preset) };
        if (!platform::MoveToTrash(path.string()))
            Report(LogLevel::Warning, "Could not delete %s.", path.stem().string().c_str());
        else
            FollowPreset(app, path, fs::path());
    }

    void SetEffect(size_t effect, bool on) override
    {
        if (effect < launcherState.effectTechniques.size())
            app.runtime.SetEnabled(launcherState.effectTechniques[effect], on);
    }

    void RemoveEffect(size_t effect) override
    {
        if (effect < launcherState.effectTechniques.size())
            app.runtime.RemoveTechnique(launcherState.effectTechniques[effect]);
    }

    void MoveEffect(size_t from, size_t to) override
    {
        if (from < launcherState.effectTechniques.size() && to < launcherState.effectTechniques.size())
            app.runtime.MoveTechnique(launcherState.effectTechniques[from], launcherState.effectTechniques[to]);
    }

    const launcher::EffectSettings* DescribeSettings(size_t effect) override
    {
        return SettingsOf(app, effect);
    }

    void SetSetting(size_t effect, size_t setting, const launcher::EffectSetting& value) override
    {
        if (const auto [target, uniform] = Setting(effect, setting); uniform)
        {
            if (value.floating)
                app.runtime.SetValue(*target, *uniform, value.floats, static_cast<size_t>(value.count));
            else
                app.runtime.SetValue(*target, *uniform, value.ints, static_cast<size_t>(value.count));
            app.runtime.SetDirty();
        }
    }

    void ResetSettings(size_t effect, std::optional<size_t> setting) override
    {
        if (setting)
        {
            if (const auto [target, uniform] = Setting(effect, *setting); uniform)
                app.runtime.ResetValue(*target, *uniform);
        }
        else if (fx::Effect* target = EffectOf(effect))
            for (const fx::Uniform& uniform : target->uniforms)
                if (uniform.source.empty() && !uniform.noReset)
                    app.runtime.ResetValue(*target, uniform);
        app.runtime.SetDirty();
    }

    void SetDefinition(size_t effect, size_t definition, std::string_view value) override
    {
        if (const fx::Effect* target = EffectOf(effect); target && effect == launcherState.settingsEffect &&
                                                         definition < launcherState.settings.definitions.size())
            app.runtime.SetDefinition(target->file, launcherState.settings.definitions[definition].name, std::string(value));
    }

    void PointAtSettings(size_t effect, std::optional<size_t> active, std::optional<size_t> hovered) override
    {
        // Effects only read them while the menu is open.
        if (!launcherState.overGame)
            return;
        app.menuActiveUniform = active ? Setting(effect, *active).second : nullptr;
        app.menuHoveredUniform = hovered ? Setting(effect, *hovered).second : nullptr;
    }

    void Compare(bool holding) override
    {
        app.compareButton = holding;
    }

    void TakeScreenshot(bool copy) override
    {
        // The thumbnail waits for the frame that takes it, and stays away when none does.
        shot.ready = false;
        const auto& settings = app.settings;
        // The clipboard holds one picture, so both go there side by side.
        const ScreenshotKind both = settings.shotTwoFiles && !copy ? ScreenshotKind::TwoFiles : ScreenshotKind::SideBySide;
        app.RequestScreenshot(!settings.shotOriginal ? ScreenshotKind::Effects : settings.shotEffects ? both : ScreenshotKind::Original, copy);
    }

    void OpenScreenshots() override
    {
        const fs::path folder = ScreenshotDirectory();
        std::error_code error;
        fs::create_directories(folder, error);
        platform::Open(folder.string());
    }

    void CloseMenu() override
    {
        app.CloseMenu();
    }

    void Quit(bool save) override
    {
        if (save)
            app.runtime.SavePreset();
        app.quitAsked = false;
        glfwSetWindowShouldClose(app.launcher.window, GLFW_TRUE);
    }

    void KeepRunning() override
    {
        app.quitAsked = false;
    }

    void SaveChanges() override
    {
        app.runtime.SavePreset();
    }

    void DiscardChanges() override
    {
        app.SwitchPreset(app.runtime.PresetPath(), false, true);
    }

    void OpenPresetsFolder(size_t game) override
    {
        if (!Listed(app, game))
            return;
        const fs::path folder = FolderOf(app, game);
        std::error_code error;
        fs::create_directories(folder, error);
        platform::Open(folder.string());
        RefreshLauncher();
    }

    // A window picked for now uses and changes the settings for every game, as does Settings.
    void SetPerformance(std::optional<size_t> game, launcher::PerformanceSetting setting, int value) override
    {
        if (game && !Listed(app, *game))
            return;
        const std::string folder = game && *game < app.autoGames.size() ? FolderName(app.autoGames[*game].name) : std::string();
        if (setting == launcher::PerformanceSetting::FrameRate)
        {
            SetFrameRateLimit(folder, value);
            app.UpdateFrameRateLimit();
        }
        else if (setting == launcher::PerformanceSetting::DetectUi)
        {
            SetDetectUi(folder, value != 0);
            app.UpdateUiMask();
        }
        else if (setting == launcher::PerformanceSetting::EffectResolution)
        {
            SetEffectResolution(folder, value);
            app.UpdateEffectResolution();
        }
#ifdef _WIN32
        else if (setting == launcher::PerformanceSetting::HdrOutput)
        {
            SetHdrOutput(folder, value != 0);
            app.UpdateHdrOutput();
        }
#endif
        else
            return;
        RefreshLauncher();
    }
    void SetUiMask(size_t game, const std::vector<std::array<float, 5>>& areas) override
    {
        if (!Listed(app, game))
            return;
        ::SetUiMask(game < app.autoGames.size() ? FolderName(app.autoGames[game].name) : std::string(), areas);
        app.UpdateUiMask();
        RefreshLauncher();
    }

    void StepMenuSize(int step) override
    {
        app.settings.menuScale = std::clamp(app.settings.menuScale + 0.25f * static_cast<float>(step), kSmallestMenuScale, kLargestMenuScale);
        SaveSettings(app.settings);
    }

    void SetMenuSize(int percent) override
    {
        app.settings.menuScale = std::clamp(static_cast<float>(percent) / 100, kSmallestMenuScale, kLargestMenuScale);
        SaveSettings(app.settings);
    }

    void PlaceMenu(float x, float y) override
    {
        app.settings.menuX = std::clamp(x, 0.0f, 1.0f);
        app.settings.menuY = std::clamp(y, 0.0f, 1.0f);
        SaveSettings(app.settings);
    }

    void SetMenuButtons(launcher::MenuButtons side) override
    {
        app.settings.menuButtons = static_cast<int>(side);
        SaveSettings(app.settings);
    }

    void SetMenuOpacity(float opacity) override
    {
        app.settings.menuOpacity = std::clamp(opacity, 0.2f, 1.0f);
        SaveSettings(app.settings);
    }

    void RecordShortcut(int shortcut) override
    {
        StopShortcut(app);
        if (shortcut >= 0 && static_cast<size_t>(shortcut) < std::size(kShortcuts))
        {
            launcherState.recording = shortcut;
            launcherState.shortcutError.clear();
            app.SuspendHotkeys(true);
        }
    }

    void ClearShortcut(size_t shortcut) override
    {
        StopShortcut(app);
        if (shortcut >= std::size(kShortcuts) || kShortcuts[shortcut].member == &InputHotkeys::input)
            return;
        InputHotkeys hotkeys = app.settings.hotkeys;
        hotkeys.*kShortcuts[shortcut].member = {};
        launcherState.shortcutError.clear();
        app.ChangeHotkeys(hotkeys, launcherState.shortcutError);
    }

    void ResetShortcuts() override
    {
        InputHotkeys hotkeys;
        for (const Shortcut& shortcut : kShortcuts)
            ParseHotkey(shortcut.fallback, hotkeys.*shortcut.member);
        launcherState.shortcutError.clear();
        app.ChangeHotkeys(hotkeys, launcherState.shortcutError);
    }

    void DownloadEffects() override
    {
        ::DownloadEffects(app);
    }

    void ReloadEffects() override
    {
        app.runtime.Reload();
    }

    void InstallAddon(size_t addon) override
    {
        const Addons::Official* official = OfficialOf(addon);
        if (!official || std::any_of(launcherState.installs.begin(), launcherState.installs.end(),
                                     [&](const auto& install) { return install->official.manifest.id == official->manifest.id; }))
            return;
        Log(LogLevel::Info, "Installing the add-on %s.", official->manifest.id.c_str());
        launcherState.installs.push_back(std::make_unique<AddonInstall>());
        launcherState.installs.back()->official = *official;
        launcherState.installs.back()->folder = app.addons.FolderOf(*official);
        launcherState.installErrors.erase(official->manifest.id);
        // Windows does not let a library that is loaded be replaced.
        app.addons.Pause(launcherState.installs.back()->folder);
    }

    void CancelInstall(size_t addon) override
    {
        if (const Addons::Official* official = OfficialOf(addon))
            for (const auto& install : launcherState.installs)
                if (install->official.manifest.id == official->manifest.id)
                    install->cancel = true;
    }

    void LoadAddon(size_t addon, bool load) override
    {
        if (addon < launcherState.addonFolders.size())
            app.addons.Approve(launcherState.addonFolders[addon], load);
    }

    void SetAddon(size_t addon, bool on) override
    {
        if (addon < launcherState.addonFolders.size())
            app.addons.SetEnabled(launcherState.addonFolders[addon], on);
    }

    void BypassAddon(size_t addon, bool bypassed) override
    {
        if (addon < launcherState.addonFolders.size())
            app.addons.SetBypassed(launcherState.addonFolders[addon], bypassed);
    }

    void SetAddonSetting(size_t addon, size_t setting, const launcher::EffectSetting& value) override
    {
        float values[4];
        for (int i = 0; i < 4; ++i)
            values[i] = value.floating ? value.floats[i] : static_cast<float>(value.ints[i]);
        if (addon < launcherState.addonFolders.size())
            app.addons.SetSetting(launcherState.addonFolders[addon], setting, values);
    }

    const std::vector<launcher::EffectSetting>* DescribeAddonControls(size_t addon) override
    {
        if (addon >= launcherState.addonFolders.size())
            return nullptr;
        launcherState.addonControls.resize(launcherState.addonFolders.size());
        std::vector<launcher::EffectSetting>& shown = launcherState.addonControls[addon];
        shown.clear();
        for (const Addons::Control& control : app.addons.Controls(launcherState.addonFolders[addon]))
            shown.push_back(ControlOf(control));
        return &shown;
    }

    void UseAddonControl(size_t addon, size_t control, const launcher::EffectSetting& value) override
    {
        float values[4];
        for (int i = 0; i < 4; ++i)
            values[i] = value.floating ? value.floats[i] : static_cast<float>(value.ints[i]);
        if (addon < launcherState.addonFolders.size())
            app.addons.UseControl(launcherState.addonFolders[addon], control, values);
    }

    void ShowingAddons() override
    {
        app.addons.LookForOfficial([] { glfwPostEmptyEvent(); });
    }

    void OpenAddonsFolder() override
    {
        const fs::path folder = DataDirectory() / "Addons";
        std::error_code error;
        fs::create_directories(folder, error);
        platform::Open(folder.string());
    }

private:
    // The model lists the official add-ons first. The official list can have changed since, so the one the model
    // showed there is looked up by its Id.
    const Addons::Official* OfficialOf(size_t addon) const
    {
        if (addon < launcherState.officialIds.size())
            for (const Addons::Official& official : app.addons.OfficialList())
                if (official.manifest.id == launcherState.officialIds[addon])
                    return &official;
        return nullptr;
    }

    fx::Effect* EffectOf(size_t effect)
    {
        if (effect >= launcherState.effectTechniques.size())
            return nullptr;
        return &app.runtime.Effects()[app.runtime.Techniques()[launcherState.effectTechniques[effect]].effect];
    }

    // A setting the last description listed, with its effect.
    std::pair<fx::Effect*, const fx::Uniform*> Setting(size_t effect, size_t setting)
    {
        if (effect != launcherState.settingsEffect || setting >= launcherState.settingUniforms.size())
            return {};
        return { EffectOf(effect), launcherState.settingUniforms[setting] };
    }

    App& app;
};

launcher::Status DescribeStatus(App& app)
{
    launcher::Status status;
    const std::optional<platform::Window>& game = app.active ? app.active : app.selected;
    status.game = game ? game->title : std::string();
    status.picture = app.active && !app.game.empty() ? CachedGameFolder(app.game).string() : std::string();
    status.warning = app.lastCaptureError;
    status.effectsShown = app.captureEnabled;
    bool windowClosed = false;
    if (!app.captureEnabled)
    {
        status.tone = launcher::Tone::Off;
        status.title = "Effects off";
        const std::string key = app.HotkeyText(kOverlayToggleHotkey);
        status.detail = key.empty() ? "Turn them back on below." : "Turn them back on below, or press " + key + ".";
    }
    else if (app.active)
    {
        status.tone = launcher::Tone::Running;
        status.title = "Running on " + app.active->title;
        status.detail = "Press " + app.HotkeyText(kEditModeHotkey) + " in the game to open the menu.";
    }
    else if (app.selected)
    {
        // Each check asks the system, so only a few times a second.
        if (glfwGetTime() - launcherState.selectedChecked > 0.5)
        {
            launcherState.selectedOpen = platform::WindowExists(*app.selected);
            launcherState.selectedChecked = glfwGetTime();
        }
        windowClosed = !launcherState.selectedOpen;
        status.title = "Waiting for " + app.selected->title;
        status.detail = windowClosed ? "Its window closed. Pick its new window." : "Return to the game to see the effects.";
    }
    else
    {
        status.title = "Waiting for a game";
        status.detail = std::any_of(app.autoGames.begin(), app.autoGames.end(), [](const AutoGame& saved) { return saved.enabled; })
                            ? "Open one of your games."
                            : "Open a game and choose Add game.";
    }
    status.canPick = !app.selected || windowClosed;
    status.canDetect = app.selected.has_value();
    // A new installation outside Windows has no effects, and without them nothing shows in a game. Messages has the
    // same download as a card, which few would look for there first.
    if (!app.setup.Read().running && !app.EffectsInstalled())
    {
        status.canDownload = true;
        if (!app.active && !app.selected && app.captureEnabled)
        {
            status.title = "Effects are not installed yet";
            status.detail = "Unishade runs ReShade's effects. Download them and the presets made for Unishade.";
        }
    }
    return status;
}

// Cards for what Windows' Setup does elsewhere: screen recording on macOS, compiling effects and installing them.
void DescribeCards(App& app, launcher::Model& model)
{
    launcherState.cards.clear();
    const auto card = [&](launcher::Card shown, std::vector<std::function<void()>> actions = {}) {
        model.cards.push_back(std::move(shown));
        launcherState.cards.push_back(std::move(actions));
    };
    if (Update update = AvailableUpdate(); !update.version.empty())
    {
        model.update = update.version;
        const auto page = [url = update.url] { platform::Open(url); };
        const UpdateInstall install = InstallingUpdate();
        // A build that is not signed cannot tell whose Setup it downloads, and macOS and Linux have no Setup, so the
        // user gets it from the release's page.
#ifdef _WIN32
        const char* how = "Download the new Setup and run it. Your presets and settings stay.";
#else
        const char* how = "Download it and put it in place of this Unishade. Your presets and settings stay.";
#endif
        if (!update.installable)
            card({ .title = "Unishade " + update.version + " is available",
                   .text = how,
                   .attention = true,
                   .buttons = { "Download" } },
                 { page });
        else if (install.stage == UpdateStage::Downloading)
            card({ .title = "Updating to Unishade " + update.version,
                   .text = "Downloading Setup",
                   .progress = install.fraction,
                   .buttons = { "Cancel" } },
                 { CancelUpdate });
        else if (install.stage == UpdateStage::Installing)
            card({ .title = "Updating to Unishade " + update.version,
                   .text = "Setup is installing it. Unishade closes and starts again when it is done." });
        else if (install.stage == UpdateStage::Failed)
            card({ .title = "Unishade " + update.version + " was not installed",
                   .text = install.error,
                   .attention = true,
                   .buttons = { "Try again", "Release page" } },
                 { InstallUpdate, page });
        else
            card({ .title = "Unishade " + update.version + " is available",
                   .text = "Unishade downloads its Setup, installs it and starts again. Your presets and settings stay.",
                   .attention = true,
                   .buttons = { "Update", "What's new" } },
                 { InstallUpdate, page });
    }
    if (!platform::HasCapturePermission())
    {
        const auto request = [] {
            platform::RequestCapturePermission();
            launcherState.permissionRequested = true;
        };
        // macOS counts the permission only once Unishade starts again.
        const auto restart = [&app] {
            if (platform::Relaunch())
                glfwSetWindowShouldClose(app.launcher.window, GLFW_TRUE);
            else
                Report(LogLevel::Warning, "Could not start Unishade again. Quit it and open it again.");
        };
        launcher::Card permission{ .title = "Unishade needs to record the screen",
                                   .text = "macOS asks before a program can copy another program's window. Allow Unishade under Privacy & Security, "
                                           "Screen & System Audio Recording, then restart Unishade.",
                                   .attention = true,
                                   .buttons = { "Allow screen recording" } };
        if (launcherState.permissionRequested)
        {
            permission.buttons = { "Restart Unishade", "Allow screen recording" };
            card(std::move(permission), { restart, request });
        }
        else
            card(std::move(permission), { request });
    }
    if (app.runtime.Loading())
    {
        const auto [loaded, total] = app.runtime.LoadingProgress();
        card({ .title = "Compiling effects",
               .text = std::to_string(loaded) + " of " + std::to_string(total),
               .progress = total ? float(loaded) / float(total) : 0.0f });
    }
    const EffectSetup::State setup = app.setup.Read();
    model.settings.downloadEffects = !setup.running;
    if (setup.running)
        card({ .title = "Installing effects",
               .text = setup.status + (setup.detail.empty() ? "" : "\n" + setup.detail),
               .progress = setup.fraction,
               .buttons = { "Cancel" } },
             { [&app] { app.setup.Cancel(); } });
    else if (setup.finished)
    {
        std::string text = setup.error.empty() ? setup.status : setup.error;
        for (const std::string& note : setup.notes)
            text += "\nSkipped " + note;
        launcher::Card finished{ .title = setup.error.empty() ? "Effects are installed" : "Installing effects failed", .text = text };
        // Packages that were skipped, such as ones that timed out, can be downloaded again.
        if (!setup.error.empty() || !setup.notes.empty())
            finished.buttons = { "Try again" };
        card(std::move(finished), { [&app] { DownloadEffects(app); } });
    }
    else if (!app.EffectsInstalled())
        card({ .title = "Effects are not installed yet",
               .text = "Unishade runs ReShade's effects. Download every package from ReShade's official list and the presets made for Unishade into "
                       "the data folder.",
               .attention = true,
               .buttons = { "Download effects and presets" } },
             { [&app] { DownloadEffects(app); } });
}

// A saved game's performance settings by its folder's name, or the defaults for every game with an empty one.
launcher::Performance PerformanceOf(const std::string& folder)
{
    launcher::Performance performance{ .frameRate = FrameRateLimit(folder), .effectResolution = EffectResolution(folder) };
#ifdef _WIN32
    performance.hdrOutput = HdrOutput(folder);
#endif
    return performance;
}

// Starts each install once its add-on let go of its files, and finishes the ones that are done.
void FollowInstalls(App& app)
{
    std::vector<std::unique_ptr<AddonInstall>>& installs = launcherState.installs;
    for (auto it = installs.begin(); it != installs.end();)
    {
        AddonInstall& install = **it;
        if (!install.thread.joinable() && !install.done && install.cancel)
            install.done = true;
        else if (!install.thread.joinable() && !install.done && !app.addons.Loaded(install.folder))
            install.thread = std::thread([&install] {
                try
                {
                    // The add-on's own library is small next to the files it needs, so the bar follows those.
                    const size_t needed = install.official.files.size() - 1;
                    Addons::Install(install.official, install.folder, install.cancel, [&](size_t index, uint64_t received, uint64_t total) {
                        const float part = total ? static_cast<float>(received) / static_cast<float>(total) : 0.0f;
                        install.progress = !needed ? part : index ? (static_cast<float>(index - 1) + part) / static_cast<float>(needed) : 0.0f;
                    });
                }
                catch (const std::exception& e)
                {
                    install.error = e.what();
                }
                // Cancelled.
                catch (...)
                {
                }
                install.done = true;
                glfwPostEmptyEvent();
            });
        if (!install.done)
        {
            ++it;
            continue;
        }
        if (install.thread.joinable())
            install.thread.join();
        const std::string& name = install.official.manifest.name;
        app.addons.Resume(install.folder);
        if (install.cancel)
            Log(LogLevel::Info, "Installing the add-on %s was cancelled.", name.c_str());
        else if (!install.error.empty())
        {
            Log(LogLevel::Warning, "Could not install the add-on %s: %s", name.c_str(), install.error.c_str());
            launcherState.installErrors[install.official.manifest.id] = install.error;
        }
        else
        {
            Log(LogLevel::Info, "Installed the add-on %s.", name.c_str());
            app.addons.SetEnabled(install.folder, true);
        }
        it = installs.erase(it);
        RefreshLauncher();
    }
}

launcher::AddonState StateOf(Addons::State state)
{
    switch (state)
    {
    case Addons::State::Pending: return launcher::AddonState::Pending;
    case Addons::State::Enabled: return launcher::AddonState::On;
    case Addons::State::Disabled: return launcher::AddonState::Off;
    case Addons::State::Failed: return launcher::AddonState::Failed;
    }
    return launcher::AddonState::Off;
}

// An add-on's setting as the launcher shows the settings of effects.
launcher::EffectSetting SettingOf(const Addons::Setting& setting)
{
    using Control = launcher::EffectSetting::Control;
    launcher::EffectSetting shown;
    shown.label = setting.label;
    shown.tooltip = setting.tooltip;
    shown.category = setting.group;
    shown.units = setting.units;
    shown.resettable = false;
    shown.range = true;
    shown.min = setting.min;
    shown.max = setting.max;
    shown.floating = setting.type == UNISHADE_SETTING_SLIDER || setting.count > 1;
    shown.count = static_cast<int>(setting.count);
    for (size_t i = 0; i < setting.count; ++i)
    {
        shown.floats[i] = setting.value[i];
        shown.ints[i] = static_cast<int>(std::lround(setting.value[i]));
    }
    switch (setting.type)
    {
    case UNISHADE_SETTING_COLOR_RGB:
    case UNISHADE_SETTING_COLOR_RGBA:
        shown.control = Control::Color;
        shown.min = 0;
        shown.max = 1;
        break;
    case UNISHADE_SETTING_BUTTON: shown.control = Control::Button; break;
    case UNISHADE_SETTING_TOGGLE: shown.control = Control::Check; break;
    case UNISHADE_SETTING_CHOICE:
        shown.control = Control::List;
        for (const std::string& choice : setting.choices)
            shown.items += choice + '\0';
        break;
    case UNISHADE_SETTING_SLIDER:
    case UNISHADE_SETTING_INTEGER: shown.control = Control::Slider; break;
    }
    return shown;
}

// Reads the Addons folder again when its add-ons' files changed, so one put there shows without a restart. Installs
// write there, and read it again once they are done.
void LookForAddons(App& app)
{
    if (!launcherState.installs.empty())
        return;
    std::string files;
    std::error_code error;
    for (fs::directory_iterator folder(DataDirectory() / "Addons", error), end; !error && folder != end; folder.increment(error))
    {
        if (!folder->is_directory(error))
            continue;
        std::error_code inside;
        for (fs::directory_iterator it(folder->path(), inside); !inside && it != end; it.increment(inside))
            if (it->is_regular_file(inside))
                // libc++ counts file times in a 128-bit integer, which std::to_string does not take.
                files += folder->path().filename().string() + '/' + it->path().filename().string() + ' ' + std::to_string(it->file_size(inside)) + ' ' +
                         std::to_string(static_cast<long long>(it->last_write_time(inside).time_since_epoch().count())) + '\n';
    }
    if (files != launcherState.addonsFolder)
    {
        launcherState.addonsFolder = std::move(files);
        app.addons.Scan();
    }
}

// Whether an official add-on's addon.ini and every file of it is in its folder, read once until the launcher reads the
// disk again.
bool Whole(const Addons::Official& official, const std::string& folder)
{
    auto [entry, added] = launcherState.addonsWhole.try_emplace(official.manifest.id);
    if (added)
    {
        const fs::path path = DataDirectory() / "Addons" / fs::path(folder);
        std::error_code error;
        entry->second = fs::is_regular_file(path / addon::kManifestFile, error) &&
                        std::all_of(official.files.begin(), official.files.end(), [&](const addon::Download& file) {
                            std::error_code missing;
                            return fs::is_regular_file(path / fs::path(file.path), missing);
                        });
    }
    return entry->second;
}

// What the launcher shows of an add-on in the Addons folder.
void DescribeInstalled(App& app, const Addons::Addon& installed, launcher::Addon& addon)
{
    addon.name = installed.manifest.name;
    addon.description = installed.manifest.description;
    addon.version = installed.manifest.version;
    addon.author = installed.manifest.author;
    addon.folder = installed.folder;
    if (!installed.icon.empty())
        addon.icon = installed.icon;
    addon.official = installed.official;
    addon.update = installed.replaceable;
    addon.state = StateOf(installed.state);
    addon.error = installed.error;
    addon.changesPicture = addon.state == launcher::AddonState::On && app.addons.ChangesPicture(installed);
    addon.bypassed = installed.bypassed;
    if (addon.state == launcher::AddonState::On)
        for (const Addons::Setting& setting : installed.settings)
            addon.settings.push_back(SettingOf(setting));
    addon.controls = addon.state == launcher::AddonState::On && app.addons.HasControls(installed);
}

// The official add-ons, installed or not, then every other add-on in the Addons folder.
void DescribeAddons(App& app, launcher::Model& model)
{
    FollowInstalls(app);
    // A look for the official add-ons ended, which can change what is installed whole and what has an update.
    if (launcherState.officialGeneration != app.addons.OfficialGeneration())
    {
        launcherState.officialGeneration = app.addons.OfficialGeneration();
        RefreshLauncher();
    }
    std::vector<launcher::Addon>& list = model.addons.emplace();
    std::vector<std::string>& folders = launcherState.addonFolders;
    folders.clear();
    launcherState.officialIds.clear();
    // Without a list from an earlier look, Unishade's own add-ons show once GitHub has answered.
    if (app.addons.OfficialList().empty() && app.addons.LookingForOfficial())
        model.addonsNote = "Looking for Unishade's own add-ons.";
    else if (app.addons.OfficialList().empty() && app.addons.OfficialLookFailed())
        model.addonsNote = "Unishade's own add-ons aren't listed, since GitHub couldn't be reached. Check your connection. Unishade asks again in a minute "
                           "while this page is open.";
    const std::vector<Addons::Addon>& found = app.addons.List();
    std::vector<bool> listed(found.size());
    const auto installing = [](const std::string& folder) {
        return std::find_if(launcherState.installs.begin(), launcherState.installs.end(), [&](const auto& install) { return install->folder == folder; });
    };
    for (const Addons::Official& official : app.addons.OfficialList())
    {
        const std::string folder = app.addons.FolderOf(official);
        // Until it is installed, the launcher shows what its release says of it, with the release's icon.
        launcher::Addon addon{ .id = official.manifest.id,
                               .name = official.manifest.name,
                               .description = official.manifest.description,
                               .version = official.manifest.version,
                               .author = official.manifest.author,
                               .icon = official.picture,
                               .folder = folder,
                               .official = true };
        const auto installed =
            std::find_if(found.begin(), found.end(), [&](const Addons::Addon& candidate) { return candidate.manifest.id == official.manifest.id; });
        if (installed != found.end())
            listed[installed - found.begin()] = true;
        if (const auto install = installing(folder); install != launcherState.installs.end())
        {
            addon.state = launcher::AddonState::Installing;
            addon.progress = (*install)->progress;
        }
        // One with files missing fails to start for that reason, which installing it fixes. Another version of it than
        // the list's has files of its own, and says itself when one is missing.
        else if (installed == found.end() || (installed->official && !Whole(official, folder)))
        {
            addon.state = launcher::AddonState::Available;
            if (const auto error = launcherState.installErrors.find(official.manifest.id); error != launcherState.installErrors.end())
                addon.error = error->second;
        }
        else
            DescribeInstalled(app, *installed, addon);
        folders.push_back(folder);
        launcherState.officialIds.push_back(official.manifest.id);
        list.push_back(std::move(addon));
    }
    for (size_t i = 0; i < found.size(); ++i)
    {
        // One that is being installed over goes once it is.
        if (listed[i] || installing(found[i].folder) != launcherState.installs.end())
            continue;
        folders.push_back(found[i].folder);
        DescribeInstalled(app, found[i], list.emplace_back(launcher::Addon{ .id = "folder:" + found[i].folder }));
    }
}

// The effect files the preset uses that are not installed, once every effect has loaded. Looked for again when the
// preset, its changes or the effects change, since that compares every effect's name.
std::vector<std::string> MissingEffects(App& app)
{
    std::vector<std::string>& files = launcherState.missing;
    // Effects load with the game's first picture. Until then none has arrived, which says nothing about the preset's.
    const bool loading = app.runtime.Loading() || !app.runtime.EffectsComplete();
    const std::tuple<fs::path, size_t, bool, bool> now{ app.runtime.PresetPath(), app.runtime.Effects().size(), loading, app.runtime.Dirty() };
    if (now == launcherState.missingChecked)
        return files;
    launcherState.missingChecked = now;
    files.clear();
    if (loading)
        return files;
    for (const std::string& key : app.runtime.MissingTechniques())
    {
        const size_t at = key.find('@');
        std::string file = at == std::string::npos ? key : key.substr(at + 1);
        if (std::find(files.begin(), files.end(), file) == files.end())
            files.push_back(std::move(file));
    }
    // An add-on the preset has on is part of its look as an effect is.
    for (const std::string& name : app.addons.Missing())
        files.push_back("the " + name + " add-on");
    return files;
}

launcher::Model DescribeLauncher(App& app)
{
    launcher::Model model;
    model.version = UNISHADE_VERSION;
#ifdef UNISHADE_BETA
    model.beta = true;
#endif
    model.status = DescribeStatus(app);
    DescribeCards(app, model);

    if (glfwGetTime() - launcherState.presetsRead > kPresetsInterval)
    {
        RefreshLauncher();
        LookForAddons(app);
        launcherState.presetsRead = glfwGetTime();
    }
    const auto running = [&app](const AutoGame& saved) {
        return saved.enabled && app.active && MatchesProcess(saved, app.activeExecutable, app.activeCommand);
    };
    std::vector<launcher::Game>& games = launcherState.games;
    bool same = !launcherState.gamesStale && games.size() == app.autoGames.size() && launcherState.gamesPlaying == app.game &&
                launcherState.gamesInUse == app.runtime.PresetPath();
    for (size_t i = 0; same && i < games.size(); ++i)
    {
        const AutoGame& saved = app.autoGames[i];
        same = games[i].id == saved.executable && games[i].name == saved.name && games[i].enabled == saved.enabled && games[i].running == running(saved);
    }
    if (!same)
    {
        games.clear();
        launcherState.gamesStale = false;
        launcherState.gamesPlaying = app.game;
        launcherState.gamesInUse = app.runtime.PresetPath();
        launcherState.defaults = PerformanceOf({});
        const fs::path root = PresetsDirectory();
        for (const AutoGame& saved : app.autoGames)
        {
            const std::string folder = FolderName(saved.name);
            const fs::path path = folder.empty() ? fs::path() : CachedGameFolder(folder);
            launcher::Game game{ .id = saved.executable,
                                 .name = saved.name,
                                 .executable = saved.executable,
                                 .picture = path.string(),
                                 .enabled = saved.enabled,
                                 .running = running(saved),
                                 .performance = PerformanceOf(folder),
                                 .uiMask = UiMask(folder),
                                 .detectUi = DetectUi(folder) };
            const bool playing = !folder.empty() && !strcasecmp(app.game.c_str(), folder.c_str());
            const fs::path inUse = playing ? app.runtime.PresetPath() : folder.empty() ? fs::path() : GamePreset(folder);
            const auto add = [&](const fs::path& preset, const std::string& from) {
                game.presets.push_back({ preset.string(), preset.stem().string(), from, preset == app.runtime.PresetPath() });
                if (preset == inUse)
                    game.preset = preset.string();
            };
            if (!folder.empty())
                for (const fs::path& preset : PresetsOf(path))
                    add(preset, "");
            for (const fs::path& preset : PresetsOf(root))
                add(preset, "All games");
            if (game.preset.empty() && !inUse.empty())
                add(inUse, inUse.parent_path().filename().string());
            games.push_back(std::move(game));
        }
    }
    // Lent to the model, and given back once it is drawn.
    model.games = std::move(games);
    if (Picked(app, app.autoGames.size()))
    {
        // Its own presets are the ones for all games.
        launcher::Game picked{ .id = "picked",
                               .name = app.active->title,
                               .executable = fs::path(app.activeExecutable).filename().string(),
                               .running = true,
                               .picked = true,
                               .performance = launcherState.defaults,
                               .uiMask = UiMask({}),
                               .detectUi = DetectUi({}) };
        const fs::path& inUse = app.runtime.PresetPath();
        for (const fs::path& preset : PresetsOf(PresetsDirectory()))
            picked.presets.push_back({ preset.string(), preset.stem().string(), "All games", preset == inUse });
        if (inUse.parent_path() != PresetsDirectory())
            picked.presets.push_back({ inUse.string(), inUse.stem().string(), inUse.parent_path().filename().string(), true });
        picked.preset = inUse.string();
        model.games.push_back(std::move(picked));
    }
    for (size_t i = 0; i < model.games.size(); ++i)
    {
        const bool playing = Playing(app, i);
        model.games[i].changed = playing && app.runtime.Dirty() && !app.settings.autoSavePresets;
        model.games[i].missing = playing ? MissingEffects(app) : std::vector<std::string>();
    }
    model.editPresets = true;
    model.folders.push_back({ PresetsDirectory().string(), "All games" });
    for (const AutoGame& saved : app.autoGames)
        if (const std::string folder = FolderName(saved.name); !folder.empty())
            model.folders.push_back({ CachedGameFolder(folder).string(), saved.name });
    model.presetProblem = launcherState.presetProblem;
    if (app.active)
        model.effects = DescribeEffects(app);
    DescribeAddons(app, model);
    if (launcherState.removed && glfwGetTime() - launcherState.removedAt > kUndoSeconds)
        ForgetRemoved(app);
    if (launcherState.removed)
        model.removed = launcher::Removed{ launcherState.removedIndex, launcherState.removed->name };

    for (const Notice& notice : Notices())
        model.notices.push_back({ LevelOf(notice.level), notice.text });

    launcherState.links.clear();
    const auto link = [&](const char* label, std::function<void()> open) {
        model.links.push_back(label);
        launcherState.links.push_back(std::move(open));
    };
    link("Open log", [] { platform::Open(LogPath().string()); });
    link("Get help on Discord", [] { platform::Open(kHelpUrl); });
    link("Data folder", [] { platform::Open(DataDirectory().string()); });
    link("Screenshots", [] {
        const fs::path folder = ScreenshotDirectory();
        std::error_code error;
        fs::create_directories(folder, error);
        platform::Open(folder.string());
    });
    link("Docs", [] { platform::Open("https://unishade.me/docs/"); });

#ifdef _WIN32
    launcher::Discord discord{ .on = app.settings.discordPresence };
    if (!app.active)
        discord.status = "Shows up once Unishade is running on a game.";
    else
        switch (const DiscordStatus status = CurrentDiscordStatus(); status.state)
        {
        case DiscordState::Idle:
        case DiscordState::Connecting: discord.status = "Connecting to Discord..."; break;
        case DiscordState::Closed: discord.status = "Waiting for Discord to open."; break;
        case DiscordState::Showing:
            discord.status = "Showing " + app.active->title + " on Discord.";
            discord.level = launcher::Level::Ok;
            break;
        case DiscordState::Refused:
            discord.status = "Discord refused it: " + status.error;
            discord.level = launcher::Level::Warning;
            break;
        }
    model.discord = std::move(discord);
#endif

#ifdef _WIN32
    model.settings.startWithWindows = launcherState.startsWithWindows;
#endif
    model.settings.updateChecks = app.settings.updateChecks;
    model.settings.autoSavePresets = app.settings.autoSavePresets;
    model.settings.debugInfo = app.settings.debugInfo;
    model.settings.uiMaskShown = app.showUiMask;
    if (platform::OverlayCanStayBehind())
        model.settings.keepEffectsVisible = app.settings.keepEffectsVisible;
    model.settings.menuSize = static_cast<int>(std::lround(app.settings.menuScale * 100));
    model.settings.canShrinkMenu = app.settings.menuScale > kSmallestMenuScale + 0.01f;
    model.settings.canGrowMenu = app.settings.menuScale < kLargestMenuScale - 0.01f;
    model.settings.menuX = app.settings.menuX;
    model.settings.menuY = app.settings.menuY;
    model.settings.menuButtons = static_cast<launcher::MenuButtons>(app.settings.menuButtons);
    model.settings.menuOpacity = app.settings.menuOpacity;
    model.settings.smallTiles = app.settings.smallTiles;
    model.settings.shotEffects = app.settings.shotEffects;
    model.settings.shotOriginal = app.settings.shotOriginal;
    model.settings.shotTwoFiles = app.settings.shotTwoFiles;
    model.settings.copyScreenshots = platform::CanCopyImages();
    model.settings.menuHints = app.settings.menuHints;
    for (const FoundGame& found : app.foundGames)
        model.found.push_back({ found.game.name, found.store, found.picture });
    model.settings.darkMenu = app.settings.darkMenu;
    model.settings.reloadEffects = true;
    model.settings.performance = launcherState.defaults;
#ifdef __APPLE__
    model.settings.skipTitleBar = app.settings.skipTitleBar;
#endif
    for (size_t i = 0; i < std::size(kShortcuts); ++i)
        model.settings.shortcuts.push_back({ kShortcuts[i].label, kShortcutDescriptions[i], FormatHotkey(app.settings.hotkeys.*kShortcuts[i].member),
                                             kShortcuts[i].member == &InputHotkeys::input });
    model.settings.recording = launcherState.recording;
    model.settings.shortcutError = launcherState.shortcutError;

    AddChosenProgram(app);
    if (launcherState.picking)
    {
        // Over the game the picker only takes the game's window: a file dialog would come up over it.
        launcher::Picker picker{ .add = launcherState.pickToAdd, .browse = launcherState.pickToAdd && !launcherState.overGame };
        if (picker.browse)
            for (const FoundGame& found : installedGames)
                picker.installed.push_back({ found.game.name, found.store, found.picture });
        for (const platform::Window& window : app.Windows())
        {
            auto detail = launcherState.details.find(window.id);
            if (detail == launcherState.details.end())
                detail = launcherState.details.emplace(window.id, platform::ProcessExecutable(window.pid)).first;
            // The program's icon, which Windows keeps in its file.
            picker.windows.push_back({ window.title, fs::path(detail->second).filename().string(), IsProgram(detail->second) ? detail->second : "" });
        }
        model.picker = std::move(picker);
    }
    model.renameProblem = launcherState.renameProblem;
    if (app.quitAsked && app.runtime.Dirty())
        model.quitting = app.runtime.PresetPath().stem().string();
    return model;
}
// The menu's scale over the game, which follows the size of the game's window, as on Windows, counted in the monitor's
// own units. display is the overlay's size in Dear ImGui's units.
float MenuScale(const App& app, ImVec2 display)
{
    return menu_layout::Scale(display.x / app.overlay.scale, display.y / app.overlay.scale, app.settings.menuScale) * app.overlay.scale;
}

// The interface's scale for the window's monitor. On X11 it is the same on every monitor.
float WindowScale([[maybe_unused]] GLFWwindow* window)
{
#ifdef __APPLE__
    // macOS reports the Retina factor as the content scale, which Dear ImGui applies through the framebuffer scale.
    return 1.0f;
#else
    float scaleX = 1, scaleY = 1;
    glfwGetWindowContentScale(window, &scaleX, &scaleY);
    return std::max(1.0f, scaleX);
#endif
}
} // namespace

namespace kit
{
ImTextureID Picture(const std::string& key, float size)
{
    return PictureTexture(key, size);
}

ImU32 PictureTint(const std::string& key)
{
    const auto& pictures = Pictures();
    const auto found = pictures.lower_bound({ key, 0 });
    return found != pictures.end() && found->first.first == key ? found->second.tint : 0;
}

ImTextureID GameImage(GameView view, ImVec2* size)
{
    switch (view)
    {
    case GameView::Frost: return GameTexture(frost, size);
    case GameView::Preview:
        // Hidden while the game is played, when nobody looks at the launcher. It is still asked for, so a picture
        // from the last second is there when the launcher comes to the front.
        if (app.inFront)
        {
            preview.asked = glfwGetTime();
            return ImTextureID_Invalid;
        }
        return GameTexture(preview, size);
    case GameView::Shot: return GameTexture(shot, size);
    }
    return ImTextureID_Invalid;
}
} // namespace kit

bool InitUi(UiWindow& ui, std::string& error)
{
    ui.context = ImGui::CreateContext();
    ImGui::SetCurrentContext(ui.context);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    // Tab and the arrows move through the controls, and Escape closes popups, as in the menu on Windows.
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
#ifdef NDEBUG
    // Dear ImGui outlines controls that share an ID in red, with a message for programmers, which users took for a
    // border Unishade draws. Debug builds keep it.
    io.ConfigDebugHighlightIdConflicts = false;
#endif

    ui.scale = WindowScale(ui.window);
    // A monitor with another scale, or a new scale in the system's settings. BeginUi applies it.
    glfwSetWindowUserPointer(ui.window, &ui);
    glfwSetWindowContentScaleCallback(ui.window, [](GLFWwindow* window, float, float) {
        static_cast<UiWindow*>(glfwGetWindowUserPointer(window))->rescale = true;
    });
    // A shortcut waiting for its keys in the launcher lets go of every shortcut, so it stops waiting once the user
    // goes elsewhere, such as to the game. The launcher may not be drawn again before then, as when it is minimized.
    // Set before Dear ImGui's, which calls it.
    glfwSetWindowFocusCallback(ui.window, [](GLFWwindow* window, int focused) {
        if (!focused && window == app.launcher.window)
            StopShortcut(app);
    });

    // Bricolage Grotesque, then the system's own font and the fonts for what that lacks, such as Cyrillic, Chinese or
    // emoji. Headings fall back to the regular font.
    const auto fallbacks = [](bool bold) {
        std::vector<kit::FontFile> fonts;
        if (std::string system = platform::UiFont(bold); !system.empty())
            fonts.push_back({ std::move(system) });
        for (auto& [path, index] : platform::UiFallbackFonts(bold))
            fonts.push_back({ std::move(path), index });
#ifdef __APPLE__
        // macOS has its emoji as pictures, which Core Text draws.
        fonts.push_back({ .loader = EmojiLoader() });
#endif
        return fonts;
    };
    kit::LoadFonts({ .data = { kBricolageRegular, kBricolageRegularSize } }, fallbacks(false),
                   { .data = { kBricolageSemiBold, kBricolageSemiBoldSize } }, fallbacks(true),
                   { .data = { kBricolageExtraBold, kBricolageExtraBoldSize } });

    if (!ImGui_ImplGlfw_InitForVulkan(ui.window, true))
    {
        error = "Could not start the window's input.";
        return false;
    }
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = gpu.apiVersion;
    info.Instance = gpu.instance;
    info.PhysicalDevice = gpu.physicalDevice;
    info.Device = gpu.device;
    info.QueueFamily = gpu.queueFamily;
    info.Queue = gpu.queue;
    info.DescriptorPoolSize = kDescriptorPoolSize;
    info.MinImageCount = ui.surface.minImageCount;
    info.ImageCount = std::max(ui.surface.imageCount, ui.surface.minImageCount);
    info.PipelineInfoMain.RenderPass = ui.surface.renderPass;
    if (!ImGui_ImplVulkan_Init(&info))
    {
        error = "Could not start drawing the interface.";
        return false;
    }
    ui.surface.recreated = false;
    return true;
}

void ShutdownUi(UiWindow& ui)
{
    // Installs started there stop with the launcher.
    if (&ui == &app.launcher)
        launcherState.installs.clear();
    if (!ui.context)
        return;
    ImGui::SetCurrentContext(ui.context);
    vkDeviceWaitIdle(gpu.device);
    for (auto& [key, picture] : pictureSets[ui.context].pictures)
        DestroyPicture(picture);
    pictureSets.erase(ui.context);
    // Their sets go with the context's descriptor pool.
    for (GamePicture* picture : { &frost, &preview, &shot })
        if (picture->context == ui.context)
        {
            picture->context = nullptr;
            picture->set = VK_NULL_HANDLE;
        }
    kit::ForgetContext(ui.context);
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext(ui.context);
    ui.context = nullptr;
}

void SetWindowIcon([[maybe_unused]] GLFWwindow* window)
{
#ifndef __APPLE__
    int width = 0, height = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(kIconPng, static_cast<int>(kIconPngSize), &width, &height, &channels, 4);
    if (!pixels)
        return;
    // A few sizes, for the title bar, the taskbar and the window switcher.
    std::vector<std::vector<uint8_t>> sizes;
    std::vector<GLFWimage> images;
    for (int size : { 32, 64, 256 })
    {
        sizes.push_back(Shrink(pixels, width, height, size));
        images.push_back({ size, size, sizes.back().data() });
    }
    stbi_image_free(pixels);
    glfwSetWindowIcon(window, static_cast<int>(images.size()), images.data());
#endif
}

void BeginUi(UiWindow& ui)
{
    ImGui::SetCurrentContext(ui.context);
    PictureSet& pictures = pictureSets[ui.context];
    pictures.commands = ui.surface.commands;
    // BeginFrame completed this window's previous submission before its upload buffers are released.
    for (auto& [key, picture] : pictures.pictures)
        gpu.DestroyBuffer(picture.upload);
    // Every frame sizes its text and its layout by the scale, so a new one needs nothing else.
    if (std::exchange(ui.rescale, false))
        ui.scale = WindowScale(ui.window);
    if (ui.surface.recreated)
    {
        ImGui_ImplVulkan_SetMinImageCount(ui.surface.minImageCount);
        ui.surface.recreated = false;
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
}

void EndUi(UiWindow& ui)
{
    ImGui::Render();
    ui.surface.BeginRenderPass();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), ui.surface.commands);
    // Dear ImGui's colors are sRGB, which an scRGB swapchain would take as linear and show dim, so it drew into the
    // surface's menu, which goes over the picture at the display's SDR white.
    if (ui.surface.hdr)
    {
        ui.surface.BeginComposite();
        backdrop::DrawMenu(ui.surface.commands, ui.surface.menu, ui.surface.sdrWhite);
    }
    ui.surface.EndFrame();
    pictureSets[ui.context].commands = VK_NULL_HANDLE;
}

// What the model was lent, once it is drawn.
void GiveBack(launcher::Model& model)
{
    if (!model.games.empty() && model.games.back().picked)
        model.games.pop_back();
    launcherState.games = std::move(model.games);
    if (model.effects)
    {
        launcherState.effects = std::move(model.effects->list);
        launcherState.broken = std::move(model.effects->broken);
    }
}

void DrawLauncher(App& app)
{
    // Logos saved since, such as the icon of a game that just started, show now.
    if (glfwGetTime() - launcherState.picturesChecked > 2)
    {
        launcherState.picturesChecked = glfwGetTime();
        ForgetPictures([](const std::string&) { return true; });
    }
    TakeShortcut(app, app.launcher.window);
    Host host(app);
    launcher::Model model = DescribeLauncher(app);
    launcher::Draw(model, host, app.launcher.scale);
    app.launcherAnimating = kit::Animating();
    GiveBack(model);
}

void ResetMenu(App& app)
{
    StopShortcut(app);
    app.compareButton = false;
}

void ForgetMenu(App& app)
{
    app.menuClosing = false;
    launcher::Reset(launcher::Place::Game);
}

void DrawGamePictures(App& app, VkCommandBuffer commands, const GpuImage& output, bool screenshot)
{
    const double now = glfwGetTime();
    const bool frosted = app.menuOpen || app.menuClosing;
    const bool previewing = now - preview.asked < 1 && now >= nextPreview;
    if ((!frosted && !previewing && !screenshot) || !app.active || !output.image)
        return;
    backdrop::Begin(commands);
    const platform::WindowId window = app.active->id;
    const float white = app.runtime.SdrWhite();
    if (frosted)
    {
        int width = 1, height = 1;
        glfwGetWindowSize(app.overlay.window, &width, &height);
        const ImVec2 display(static_cast<float>(std::max(width, 1)), static_cast<float>(std::max(height, 1)));
        // The design's pixels at the menu's scale, in the picture's pixels, then in those of its quarter.
        const float radius = kFrostBlur * MenuScale(app, display) * static_cast<float>(output.width) / display.x / 4;
        const uint32_t width4 = output.width / 4, height4 = output.height / 4;
        frost.ready = Fit(commands, frost, width4, height4, false) && backdrop::Make(commands, frostScratch, width4, height4) &&
                      backdrop::Shrink(commands, output, frost.target, white) &&
                      backdrop::Blur(commands, frost.target, frostScratch, radius, kFrostSaturation);
        frost.window = window;
    }
    if (previewing)
    {
        // Once a second while the game is played, so it costs the game next to nothing.
        nextPreview = now + (app.inFront ? 1.0 : kPreviewInterval);
        const uint32_t divisor = std::max(2u, (output.width + kPreviewWidth - 1) / kPreviewWidth);
        preview.ready =
            Fit(commands, preview, output.width / divisor, output.height / divisor, true) && backdrop::Shrink(commands, output, preview.target, white);
        preview.window = window;
    }
    if (screenshot)
    {
        shot.ready = Fit(commands, shot, output.width / 2, output.height / 2, false) && backdrop::Shrink(commands, output, shot.target, white);
        shot.window = window;
    }
}

void ReleaseGamePictures()
{
    for (GamePicture* picture : { &frost, &preview, &shot })
    {
        backdrop::Destroy(picture->target);
        *picture = GamePicture{};
    }
    backdrop::Destroy(frostScratch);
    backdrop::Release();
}

void DrawOverlay(App& app)
{
    app.menuActiveUniform = nullptr;
    app.menuHoveredUniform = nullptr;
    // The start hint, the only message with a key, has done its job once the menu opens.
    if (app.menuOpen && !app.toastKey.empty())
        app.toastUntil = 0;
    const float menuScale = MenuScale(app, ImGui::GetIO().DisplaySize);
    DrawAddons(app, menuScale);
    if (menuScale <= 0)
    {
        if (app.menuClosing)
            ForgetMenu(app);
        return;
    }
    if (app.menuOpen || app.menuClosing)
    {
        if (app.menuOpen)
            TakeShortcut(app, app.overlay.window);
        Host host(app);
        launcher::Model model = DescribeLauncher(app);
        model.menuKey = app.HotkeyText(kEditModeHotkey);
        model.closing = app.menuClosing;
        // How to open the menu says nothing in it.
        if (app.active)
            model.status.detail.clear();
        launcherState.overGame = true;
        const bool shown = launcher::Draw(model, host, menuScale, launcher::Place::Game);
        launcherState.overGame = false;
        GiveBack(model);
        if (!shown)
            ForgetMenu(app);
    }
    scale = menuScale;
    ApplyStyle(ImGui::GetStyle());
    PushSize(14.5f);
    DrawUiMask(app);
    DrawToast(app);
    DrawDebugInfo(app, menuScale / app.settings.menuScale);
    ImGui::PopFont();
}
